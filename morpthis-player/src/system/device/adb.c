#include "adb.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include "src/gui/shell/gui.h"
#include "src/system/core/config.h"
#include "src/system/core/debug.h"
#include "src/system/device/system.h"
#include "src/system/device/usb.h"

// The two init scripts, and the file whose presence decides between them --
// exactly the test /etc/init.d/T90adb makes.
#define ADB_SCRIPT_ANDROID_USB "/etc/init.d/adb/S310adb"
#define ADB_SCRIPT_CONFIGFS "/etc/init.d/adb/S440adb"
#define ANDROID_USB_FUNCTIONS "/sys/class/android_usb/android0/functions"

static const char *adb_script(void) {
	return (access(ANDROID_USB_FUNCTIONS, F_OK) == 0) ? ADB_SCRIPT_ANDROID_USB : ADB_SCRIPT_CONFIGFS;
}

// True when a pid names a process that has already exited and is only waiting
// to be collected.
//
// A dead child keeps its entry in /proc, name and all, until somebody waits
// for it, so matching on the name alone answers "running" for a process that
// is gone. That is not a corner case here: adbd is started from this file and
// the switch is read back from adb_is_running(), so a leftover entry turns the
// switch back on the moment it is turned off, and leaves usb.c believing ADB
// owns the controller.
//
// The state is the field after the command in /proc/<pid>/stat, and the
// command is in parentheses and may contain one itself -- hence the last
// bracket rather than the first.
static bool process_is_zombie(const char *pid) {
	char path[320];
	snprintf(path, sizeof(path), "/proc/%.32s/stat", pid);

	FILE *f = fopen(path, "r");
	if (!f) {
		return false;
	}

	char line[512];
	bool zombie = false;
	if (fgets(line, sizeof(line), f)) {
		const char *close = strrchr(line, ')');
		if (close && close[1] == ' ') {
			zombie = (close[2] == 'Z');
		}
	}
	fclose(f);
	return zombie;
}

// True if any process is running under this name. Reads /proc rather than
// shelling out to pidof, which would mean another fork.
static bool process_running(const char *name) {
	DIR *proc = opendir("/proc");
	if (!proc) {
		return false;
	}

	bool found = false;
	struct dirent *de;

	while (!found && (de = readdir(proc)) != NULL) {
		if (de->d_name[0] < '0' || de->d_name[0] > '9') {
			continue; // not a pid
		}

		char path[320];
		snprintf(path, sizeof(path), "/proc/%s/comm", de->d_name);

		FILE *f = fopen(path, "r");
		if (!f) {
			continue;
		}

		char comm[64] = "";
		if (fgets(comm, sizeof(comm), f)) {
			comm[strcspn(comm, "\r\n")] = '\0';
			found = (strcmp(comm, name) == 0);
		}
		fclose(f);

		// The second read costs one open, and only for the entry that matched.
		if (found && process_is_zombie(de->d_name)) {
			found = false;
		}
	}

	closedir(proc);
	return found;
}

bool adb_is_running(void) { return process_running("adbd"); }

// Runs "<script> start|stop" in a child. fork+exec rather than system(): it
// keeps the shell out of it and, more to the point, the child is reaped here
// instead of becoming a zombie for the rest of the session.
static bool run_script(const char *script, const char *action) {
	if (access(script, F_OK) != 0) {
		fprintf(stderr, "adb: %s is not on this firmware\n", script);
		return false;
	}

	pid_t pid = fork();
	if (pid < 0) {
		perror("adb: fork");
		return false;
	}

	if (pid == 0) {
		execl("/bin/sh", "sh", script, action, (char *)NULL);
		_exit(127); // exec failed; nothing here is worth reporting up
	}

	// The scripts background the daemon themselves, so this returns quickly.
	int status = 0;
	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR) {
			break;
		}
	}

	printf("adb: %s %s -> exit %d\n", script, action, WIFEXITED(status) ? WEXITSTATUS(status) : -1);
	return true;
}

// ---------------------------------------------------------------------------
// Starting ADB without the firmware script
//
// /etc/init.d/adb/S440adb refuses outright when the USB configfs is already
// there:
//
//     if [ -d /sys/kernel/config/usb_gadget ]; then
//         echo "Usage: usb configfs already mounted"
//         exit 1
//     fi
//
// That guard assumes nothing else builds a gadget. This player builds one at
// startup for the card reader (usb.c, which mounts the configfs to do it), so
// the configfs is always "already mounted" from the script's point of view:
// the switch goes on and adbd never appears.
//
// The gadget is therefore built here instead, step for step as the script
// builds it, minus that guard. Every step is idempotent, so a second attempt
// after a half-finished one costs nothing.
// ---------------------------------------------------------------------------

#define ADB_GADGET "/sys/kernel/config/usb_gadget/adb_demo"
#define ADB_FFS_DIR "/dev/usb-ffs/adb"
#define ADB_UDC_ATTR ADB_GADGET "/UDC"
#define ADB_UDC_DIR "/sys/class/udc"

// How a bind is asked for, and how long it is kept asking.
//
// The first write after the card reader's gadget was handed over races the
// driver letting go of the controller: for a few tens of milliseconds it is
// answered -ENODEV, which is the kernel's own
//
//     configfs-gadget 13500000.otg_new: failed to start adb_demo: -19
//
// and, from a shell, "write error: No such device". On a TempoTec V1 the very
// same write succeeded 67 ms later, with the host connecting six seconds after
// that -- so a single attempt left ADB off with the switch on, and the only
// trace was a line from the shell in the middle of the player's own.
//
// Ten tries a hundred and fifty milliseconds apart is a second and a half:
// long enough to outlast the hand-over, short enough that a controller that is
// really not coming up is reported rather than waited on.
#define ADB_BIND_ATTEMPTS 10
#define ADB_BIND_WAIT_MS 150

// Reads a one-line sysfs attribute without its trailing newline. False when the
// file is not there yet, which is the gadget having not been built.
static bool read_sysfs_line(const char *path, char *out, size_t size) {
	if (size == 0) {
		return false;
	}
	out[0] = '\0';
	FILE *f = fopen(path, "re");
	if (!f) {
		return false;
	}
	bool got = fgets(out, (int)size, f) != NULL;
	fclose(f);
	if (got) {
		out[strcspn(out, " \t\r\n")] = '\0';
	}
	return got;
}

// The name of the first USB device controller, which is the only one this
// family of SoCs carries.
static bool udc_controller_name(char *out, size_t size) {
	DIR *dir = opendir(ADB_UDC_DIR);
	if (!dir) {
		return false;
	}
	bool found = false;
	struct dirent *entry;
	while ((entry = readdir(dir)) != NULL) {
		if (entry->d_name[0] == '.') {
			continue;
		}
		snprintf(out, size, "%s", entry->d_name);
		found = true;
		break;
	}
	closedir(dir);
	return found;
}

// Whether the controller is carrying a gadget, whichever one it is. The UDC
// attribute holds the controller's name once it is bound and is empty when it
// is not, so the attribute itself is the only answer worth believing: a write
// that returned no error is not proof that anything started.
static bool udc_is_bound(void) {
	char bound[128];
	return read_sysfs_line(ADB_UDC_ATTR, bound, sizeof(bound)) && bound[0] != '\0';
}

// Puts the gadget on the controller, and says whether it got there.
static bool adb_bind_udc(void) {
	char udc[128];
	if (!udc_controller_name(udc, sizeof(udc)) || udc[0] == '\0') {
		fprintf(stderr, "adb: no controller under %s, nothing to bind\n", ADB_UDC_DIR);
		return false;
	}

	for (int attempt = 1; attempt <= ADB_BIND_ATTEMPTS; attempt++) {
		if (udc_is_bound()) {
			return true; // bound already: by whom is not this function's business
		}

		int fd = open(ADB_UDC_ATTR, O_WRONLY);
		if (fd < 0) {
			fprintf(stderr, "adb: cannot open %s: %s\n", ADB_UDC_ATTR, strerror(errno));
			return false;
		}
		ssize_t wrote = write(fd, udc, strlen(udc));
		int err = wrote < 0 ? errno : 0;
		close(fd);

		if (wrote < 0) {
			fprintf(stderr, "adb: binding to %s refused (%s), attempt %d of %d\n", udc, strerror(err), attempt,
					ADB_BIND_ATTEMPTS);
		} else if (udc_is_bound()) {
			printf("adb: bound to %s\n", udc);
			return true;
		}
		usleep(ADB_BIND_WAIT_MS * 1000);
	}

	fprintf(stderr, "adb: %s is not carrying the gadget after %d attempts in %d ms\n", udc, ADB_BIND_ATTEMPTS,
			ADB_BIND_ATTEMPTS * ADB_BIND_WAIT_MS);
	return false;
}

// True once the player owns the USB configfs, which is as soon as the card
// reader's gadget exists, and is exactly when the firmware's script gives up.
static bool configfs_is_ours(void) { return access("/sys/kernel/config/usb_gadget", F_OK) == 0; }

// Builds the configfs gadget and mounts the functionfs adbd writes its
// descriptors into. No daemon and no controller: what is left to do with them
// is the callers' business (see adb_gadget_start()).
static void adb_gadget_build(void) {
	char cmd[2048];

	// The same descriptors the firmware's own script writes.
	snprintf(cmd, sizeof(cmd),
			 "[ -d /sys/kernel/config/usb_gadget ] || mount -t configfs none /sys/kernel/config; "
			 "if [ ! -d %s ]; then "
			 "mkdir %s && cd %s && "
			 "echo 0x18d1 > idVendor; "
			 "echo 0xd002 > idProduct; "
			 "echo 0x200 > bcdUSB; "
			 "echo 0x100 > bcdDevice; "
			 "mkdir strings/0x409; "
			 "echo ingenic > strings/0x409/manufacturer; "
			 "echo composite-adb > strings/0x409/product; "
			 "echo dev > strings/0x409/serialnumber; "
			 "mkdir configs/c.1; "
			 "echo 120 > configs/c.1/MaxPower; "
			 "mkdir configs/c.1/strings/0x409; "
			 "echo adb > configs/c.1/strings/0x409/configuration; "
			 "fi; "
			 "cd %s && "
			 "[ -d functions/ffs.adb ] || mkdir functions/ffs.adb; "
			 "[ -e configs/c.1/ffs.adb ] || ln -s functions/ffs.adb configs/c.1; "
			 "mkdir -p %s; "
			 "grep -q ' %s ' /proc/mounts || mount -t functionfs adb %s",
			 ADB_GADGET, ADB_GADGET, ADB_GADGET, ADB_GADGET, ADB_FFS_DIR, ADB_FFS_DIR, ADB_FFS_DIR);

	int rc = system(cmd);
	printf("adb: gadget setup -> %d\n", rc);
}

// Waits for adbd to be gone. True when it is.
static bool wait_until_adbd_gone(int ms) {
	for (int waited = 0; waited < ms; waited += 100) {
		if (!adb_is_running()) {
			return true;
		}
		usleep(100 * 1000);
	}
	return !adb_is_running();
}

// Runs adbd, and waits for what it is told to wait for.
//
// The daemon writes the functionfs descriptors itself, and the gadget can only
// be bound to the controller once they exist: start adbd, wait for it, then
// bind. The firmware leaves that bind to adbserver.sh, so nothing does it when
// the daemon is started directly.
//
// Forked twice, and the middle one is waited for right here. adbd must not be a
// child of the player: nothing here collects it, so the entry a killed adbd
// leaves behind still carries the name process_running() reads. The second fork
// hands adbd to init, which does collect it, and there is nothing left to
// mistake for a running daemon.
//
// setsid() goes in the middle child, so adbd ends up in a session it does not
// lead: it outlives the player and takes none of its signals, and cannot pick
// up a controlling terminal either.
//
#define ADB_TCP_PROPERTY "service.adb.tcp.port"
#define ADB_TCP_PORT_DEFAULT 5555
// How long a daemon that should be listening is given to be. adbd binds the
// socket late in its startup, after the property, the key and the functionfs.
#define ADB_TCP_WAIT_MS 2000

// `tcp_port` travels in the child's environment as well as in the property, in
// both spellings this firmware's adbd could be reading, so whichever of the
// three it consults finds the same answer. `port_args` asks for the port on the
// command line instead -- the retry in adb_tcp_start_locked() -- for an adbd
// that reads neither.
static void adb_spawn_daemon(int tcp_port, bool port_args) {
	char value[16];
	snprintf(value, sizeof(value), "%d", tcp_port);

	pid_t pid = fork();
	if (pid < 0) {
		perror("adb: fork");
		return;
	}
	if (pid == 0) {
		setsid();
		if (fork() == 0) {
			if (tcp_port > 0) {
				setenv(ADB_TCP_PROPERTY, value, 1);
				setenv("ADB_TCP_PORT", value, 1);
				setenv("SERVICE_ADB_TCP_PORT", value, 1);
			}
			if (port_args && tcp_port > 0) {
				execl("/usr/bin/adbd", "adbd", "-a", "-p", value, (char *)NULL);
				execlp("adbd", "adbd", "-a", "-p", value, (char *)NULL);
			} else {
				execl("/usr/bin/adbd", "adbd", (char *)NULL);
				execlp("adbd", "adbd", (char *)NULL);
			}
			_exit(127);
		}
		_exit(0);
	}
	while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
	}
}

// The twenty hundred-millisecond steps the USB path has always given adbd to
// appear. True when it did.
static bool adb_wait_daemon(void) {
	for (int i = 0; i < 20 && !adb_is_running(); i++) {
		usleep(100 * 1000);
	}
	return adb_is_running();
}

// Ask adbd to go, and insist if it does not. Split out for the paths that
// restart it -- a daemon started for USB alone never reads the TCP property --
// and that must not take the gadget apart under it.
static void adb_stop_daemon(void) {
	int rc = system("killall adbserver.sh 2>/dev/null; killall adbd 2>/dev/null");
	(void)rc;
	if (!wait_until_adbd_gone(2000)) {
		fprintf(stderr, "adb: adbd did not exit on its own, killing it\n");
		rc = system("killall -9 adbd 2>/dev/null");
		(void)rc;
		wait_until_adbd_gone(2000);
	}
}

// The gadget off the one USB controller, nothing more.
static void adb_udc_unbind(void) {
	int rc = system("[ -d " ADB_GADGET " ] && echo '' > " ADB_GADGET "/UDC 2>/dev/null");
	(void)rc;
}

// The descriptors, once nobody holds them. The lazy unmount is the fallback for
// a kernel thread that has not finished letting go: without it a stuck mount
// point would keep the next start from ever working.
static void adb_gadget_teardown(void) {
	int rc = system("umount " ADB_FFS_DIR " 2>/dev/null || umount -l " ADB_FFS_DIR " 2>/dev/null; "
					"if [ -d " ADB_GADGET " ]; then "
					"rm -f " ADB_GADGET "/configs/c.1/ffs.adb; "
					"rmdir " ADB_GADGET "/functions/ffs.adb 2>/dev/null; fi");
	(void)rc;
}

// ---------------------------------------------------------------------------
// ADB over TCP
//
// The same daemon, told to listen on a socket as well as (or instead of) the
// USB functionfs. It decides that at startup from the Android property
// service.adb.tcp.port, so the property has to be in place before adbd is
// forked; a daemon already running has to be replaced, not talked to.
//
// The truth about whether it is listening is a connect to 127.0.0.1: one
// nonblocking socket, no /proc, and it answers the question the other machine
// is about to ask.
// ---------------------------------------------------------------------------

// Whether something accepts on that port. Nonblocking, and then a short select:
// on loopback a live port accepts at once and a dead one refuses at once, so
// the wait almost never happens -- and when it does, this can be the interface
// thread's poll.
static bool adb_port_listening(int port) {
	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons((uint16_t)port);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		return false;
	}

	int flags = fcntl(fd, F_GETFL, 0);
	if (flags >= 0) {
		fcntl(fd, F_SETFL, flags | O_NONBLOCK);
	}

	bool open = connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0;
	if (!open && (errno == EINPROGRESS || errno == EALREADY)) {
		fd_set writable;
		FD_ZERO(&writable);
		FD_SET(fd, &writable);
		struct timeval wait = {0, 100 * 1000};
		open = select(fd + 1, NULL, &writable, NULL, &wait) > 0;
		if (open) {
			int err = 0;
			socklen_t len = sizeof(err);
			open = getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0;
		}
	}
	close(fd);
	return open;
}

// Gives the daemon up to `ms` to start accepting.
static bool adb_wait_port(int port, int ms) {
	for (int waited = 0; waited < ms; waited += 100) {
		if (adb_port_listening(port)) {
			return true;
		}
		usleep(100 * 1000);
	}
	return adb_port_listening(port);
}

// The property adbd reads at startup, written with the firmware's own setprop
// when there is one: the property service is where adbd looks, and an
// environment variable is only a guess at what this adbd understands. Port 0
// writes the empty value, which is how the property is cleared again.
static void adb_set_tcp_property(int port) {
	static const char *const tools[] = {"/system/bin/setprop", "/usr/bin/setprop"};
	char value[16] = "";
	if (port > 0) {
		snprintf(value, sizeof(value), "%d", port);
	}

	const char *tool = NULL;
	for (size_t i = 0; i < sizeof(tools) / sizeof(tools[0]) && !tool; i++) {
		if (access(tools[i], X_OK) == 0) {
			tool = tools[i];
		}
	}
	if (!tool) {
		fprintf(stderr, "adb: no setprop on this firmware; %s only reaches adbd through its environment\n",
				ADB_TCP_PROPERTY);
		return;
	}

	pid_t pid = fork();
	if (pid < 0) {
		perror("adb: fork");
		return;
	}
	if (pid == 0) {
		execl(tool, "setprop", ADB_TCP_PROPERTY, value, (char *)NULL);
		_exit(127);
	}
	while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
	}
}

static void adb_clear_tcp_property(void) { adb_set_tcp_property(0); }

int adb_tcp_port(void) {
	// This adbd is Android 4.2 without property support. With no USB endpoint it
	// falls back to DEFAULT_ADB_LOCAL_TRANSPORT_PORT, which is 5555; there is no
	// way to ask it for another port from this side.
	return ADB_TCP_PORT_DEFAULT;
}

// The same number, written into the file. A developer option that lives in the
// config is one that can be changed from the device with a text editor, and a
// file that only ever holds the defaults it was born with is not that. Called
// from the threads that own the config, never from the apply thread.
static int adb_tcp_port_remember(void) {
	int port = adb_tcp_port();
	config_set_int("system", "adb_tcp_port", port);
	config_save();
	return port;
}

bool adb_tcp_listening(void) { return adb_port_listening(adb_tcp_port()); }

// Starts adbd for the modes asked for and, with `bind_udc`, puts its gadget on
// the controller. That last part is the whole difference between the two
// switches: USB ADB needs the controller, a wireless-only daemon must not have
// it -- the card reader keeps it (see usb.h).
//
// The gadget and its functionfs are built either way: adbd writes its
// descriptors into them and wants somewhere to write.
static bool adb_gadget_start(int tcp_port, bool bind_udc) {
	adb_gadget_build();

	bool serving = tcp_port > 0 && adb_is_running() && adb_port_listening(tcp_port);
	if (tcp_port > 0 && !serving) {
		// A daemon started for USB alone never noticed the property, so it is
		// replaced rather than talked to.
		adb_set_tcp_property(tcp_port);
		adb_stop_daemon();
		adb_spawn_daemon(tcp_port, !bind_udc);
		adb_wait_daemon();
	} else if (tcp_port == 0) {
		adb_spawn_daemon(0, false);
		adb_wait_daemon();
	}

	if (!bind_udc) {
		// Wireless only. adbd on some firmware binds its own gadget the moment
		// its endpoints open (the R1 runs /sbin/usb_adb_enable.sh); that is the
		// card reader's controller and it is not ours to keep.
		adb_udc_unbind();
		return adb_is_running();
	}

	// Not `adb_is_running()` alone, which is what this used to answer: the
	// daemon can be up while the gadget never reached the controller, and then
	// the switch reads on, the card reader stays off and the host sees nothing.
	bool bound = adb_bind_udc();
	printf("adb: gadget %s, adbd %s\n", bound ? "bound" : "NOT bound", adb_is_running() ? "running" : "not running");

	return bound && adb_is_running();
}

// Taking ADB down, in the order the pieces will actually let go.
//
// The order is the whole of this function, and getting it wrong leaves the
// device with neither ADB nor the card reader until it restarts. Unmounting the
// functionfs in the same breath as asking adbd to stop fails as busy -- adbd
// still holds the descriptors -- and leaves adbd wedged on a functionfs pulled
// apart underneath it: never dying, so the switch keeps reading "running", and
// never letting go of the USB controller, so the card reader has nothing to
// bind to.
//
// So: unbind the controller first, which stops the traffic; then ask adbd to
// go, and wait for it, and insist if it does not; and only once it is really
// gone take the descriptors apart.
static void adb_gadget_stop(void) {
	// 1. Off the controller. Nothing is being carried over USB after this.
	adb_udc_unbind();

	// 2. Ask, then insist.
	adb_stop_daemon();

	// 3. Now nobody holds the descriptors.
	adb_gadget_teardown();

	printf("adb: off, adbd %s\n", adb_is_running() ? "STILL ALIVE" : "gone");

	// The configfs itself stays mounted on purpose: the card reader's gadget
	// lives in it, and the firmware's stop script tearing the whole thing down
	// is why usb.c has to be able to rebuild from nothing in the first place.
}

// One request at a time. Each tap gets a thread of its own and a request takes
// a second or two, so without this two quick taps would have one thread
// building the gadget while the other tears it down, on a single USB
// controller. Serialised, the second tap lands after the first.
static pthread_mutex_t apply_lock = PTHREAD_MUTEX_INITIALIZER;

// What the two switches ask for, as last set: read by usb.c's watcher thread,
// which must not go through the config (it is not made for two threads).
static volatile bool wanted;	  // USB ADB
static volatile bool tcp_wanted;  // ADB over TCP

bool adb_switched_on(void) { return wanted; }

bool adb_tcp_get_enabled(void) { return tcp_wanted; }

// What a start that never came up owes the user: a line saying so, and the
// switch put back the way it was. On the interface thread, because the config
// is not made for two threads and this is reached from the apply one.
static void adb_tcp_record(bool enabled);

static void adb_tcp_failed_cb(void *unused) {
	(void)unused;
	adb_tcp_record(false);
	gui_notify_popup("devoptions_adb_wireless_failed");
}

// Remembers the wireless choice. Read back by the row, so a failed start has to
// come through here rather than leave the switch on for nothing. Interface
// thread (or the main thread at startup) only: two threads in the config is
// what usb.c's watcher avoids by reading flags instead.
static void adb_tcp_record(bool enabled) {
	tcp_wanted = enabled;
	config_set_bool("system", "adb_tcp", enabled);
	config_save();
}

// The whole stop, in the order the pieces let go: the daemon and the gadget,
// then the controller back to the card reader and the card back to the player.
static bool adb_stop_locked(void) {
	bool ok;
	if (access(ADB_GADGET, F_OK) == 0) {
		adb_gadget_stop();
		ok = !adb_is_running();
	} else {
		ok = run_script(adb_script(), "stop");
		// The firmware's own script returns before adbd is actually gone.
		wait_until_adbd_gone(2000);
	}
	usb_gadget_reclaim_from_adb();

	// Switching ADB off rearranges the USB gadget, and while a mass-storage
	// export was riding on ADB's gadget that can leave the card unmounted with
	// nobody left to put it back. Ask the storage layer to look.
	storage_recheck_card();

	return ok;
}

// Wireless ADB on, under apply_lock.
//
// This firmware's adbd is Android 4.2, built without the property service:
// service.adb.tcp.port and persist.adb.tcp.port are not read by it, and neither
// are command-line arguments. What it does do is look for a USB endpoint at
// startup; if it finds none, it calls local_init(DEFAULT_ADB_LOCAL_TRANSPORT_PORT)
// and listens on 5555. So wireless mode has to be TCP-first: tear the ADB gadget
// and its functionfs node down, start adbd with nothing USB to open, and leave
// the controller to the card reader.
//
// It cannot serve USB and TCP at the same time on this build. The USB switch is
// therefore subordinate while the wireless switch is on; turning wireless off
// brings USB ADB back if that switch is still set.
static bool adb_tcp_start_locked(int port) {
	(void)port; // 5555, fixed by the adbd fallback; see adb_tcp_port()

	// This is not a property the daemon reads, but setting it costs nothing and
	// is what a newer adbd on the same image would use.
	adb_set_tcp_property(ADB_TCP_PORT_DEFAULT);

	// One daemon, one node. The full stop also unbinds the ADB UDC, waits for
	// adbd, unmounts functionfs and removes ffs.adb -- exactly what has to be
	// gone before adbd will choose TCP.
	adb_gadget_stop();

	// adb_gadget_stop() unmounts /dev/usb-ffs/adb but leaves the directory. adbd
	// tests for ep0 with access(), not for the mount, so the directory itself is
	// harmless; ep0 is what has to be gone. Remove the empty mount point anyway.
	int rc = system("rmdir /dev/usb-ffs/adb 2>/dev/null");
	(void)rc;

	// adbd decides by access(), not by intent. If the endpoint node survived a
	// busy unmount it will choose USB and never open 5555, so do not start it and
	// call the result a listener that is not there.
	if (access("/dev/usb-ffs/adb/ep0", F_OK) == 0) {
		fprintf(stderr, "adb: functionfs ep0 is still present; adbd would not choose TCP\n");
		return false;
	}

	// The controller is the card reader's while the daemon is TCP-only.
	usb_gadget_reclaim_from_adb();
	storage_recheck_card();

	adb_spawn_daemon(0, false);
	bool started = adb_wait_daemon();
	bool listening = started && adb_wait_port(ADB_TCP_PORT_DEFAULT, ADB_TCP_WAIT_MS);

	if (listening) {
		printf("adb: listening on %d (TCP-only; no USB endpoint)\n", ADB_TCP_PORT_DEFAULT);
	} else {
		fprintf(stderr, "adb: adbd is %s, but not listening on %d\n", started ? "running" : "not running",
				ADB_TCP_PORT_DEFAULT);
	}
	return listening;
}

// Wireless ADB off, under apply_lock. The property goes first, so an adbd that
// outlives this does not come back listening.
static bool adb_tcp_stop_locked(void) {
	adb_clear_tcp_property();

	if (!wanted) {
		// Nobody wants a daemon at all: the whole stop, controller handed back.
		return adb_stop_locked();
	}

	// USB ADB stays on. The daemon is replaced without the port and its gadget
	// goes back on the controller -- the start the USB switch does, minus the
	// port.
	adb_stop_daemon();
	usb_gadget_yield_to_adb();
	return configfs_is_ours() ? adb_gadget_start(0, true) : run_script(adb_script(), "start");
}

// A wireless start that never came up: the saved flag goes back off, because a
// switch left on for a listener that is not there is a lie, and whatever the
// USB switch asks for is put back -- a failed start here is not a failed start
// there. Under apply_lock.
static void adb_tcp_start_failed_locked(void) {
	// The property outlives the attempt that set it, and any adbd started later
	// -- the USB one included -- would read it and come up listening on a port
	// this switch says is off.
	adb_clear_tcp_property();
	// The flag first, and here: the row reads it on a 700 ms poll and must stop
	// showing a listener that is not there before the interface thread gets
	// round to the file.
	tcp_wanted = false;

	if (wanted) {
		adb_stop_daemon();
		bool ok = configfs_is_ours() ? adb_gadget_start(0, true) : run_script(adb_script(), "start");
		fprintf(stderr, "adb: wireless ADB failed; USB ADB %s\n", ok ? "restarted" : "did NOT come back");
	} else {
		adb_stop_locked();
	}

	gui_post(adb_tcp_failed_cb, NULL);
}

// One request at a time, on a thread of its own: a start is a daemon restart and
// a probe. False when the listener is not up afterwards.
static bool adb_tcp_apply(bool enabled) {
	pthread_mutex_lock(&apply_lock);

	// Two quick taps get two threads in either order. The one that no longer
	// says what the switch says is dropped here, or the last to run would win
	// over the state the user last asked for.
	bool current = (enabled == tcp_wanted);
	bool ok = enabled;
	if (current) {
		ok = enabled ? adb_tcp_start_locked(adb_tcp_port()) : adb_tcp_stop_locked();
		if (!ok && enabled) {
			adb_tcp_start_failed_locked();
		}
	}

	pthread_mutex_unlock(&apply_lock);
	return ok;
}

// Off the interface thread for the same reason the USB one is: restarting adbd
// and waiting for it is a second or two of forks and sysfs writes.
static void *adb_tcp_apply_thread(void *arg) {
	adb_tcp_apply(arg != NULL);
	return NULL;
}

static bool adb_apply(bool enabled) {
	pthread_mutex_lock(&apply_lock);

	// One USB controller, one gadget at a time: hand it over before adbd
	// starts, take it back once adbd is gone (see usb.h).
	if (enabled) {
		// Wireless is a different daemon mode on this firmware: TCP needs the
		// USB endpoint to be absent, so it cannot also be the USB daemon. Keep
		// the TCP listener as the one that is up, and leave the controller to
		// the card reader.
		if (tcp_wanted) {
			bool ok = adb_tcp_start_locked(adb_tcp_port());
			if (!ok) {
				adb_tcp_start_failed_locked();
			}
			pthread_mutex_unlock(&apply_lock);
			return ok;
		}

		usb_gadget_yield_to_adb();

		// The wireless switch decides whether the daemon this starts is the one
		// that serves TCP as well, or whether it has to be replaced for it.
		int port = 0;
		bool started = configfs_is_ours() ? adb_gadget_start(port, true) // the firmware's script would refuse; see above
										  : run_script(adb_script(), "start");
		pthread_mutex_unlock(&apply_lock);
		return started;
	}

	if (tcp_wanted) {
		// USB off, wireless on: the daemon keeps serving. Only the controller
		// changes hands -- its gadget comes off it and the reader may have it.
		// If adbd went with the endpoints, it is brought back for TCP alone.
		if (!adb_is_running() || !adb_port_listening(adb_tcp_port())) {
			fprintf(stderr, "adb: adbd did not outlive the controller; restarting it for TCP\n");
			adb_stop_daemon();
			adb_spawn_daemon(adb_tcp_port(), false);
			adb_wait_daemon();
		}
		// After any restart: adbd may have bound the gadget on its own.
		adb_udc_unbind();
		usb_gadget_reclaim_from_adb();
		storage_recheck_card();

		pthread_mutex_unlock(&apply_lock);
		return adb_is_running();
	}

	bool ok = adb_stop_locked();
	pthread_mutex_unlock(&apply_lock);
	return ok;
}

// Off the interface thread: bringing ADB up waits for adbd to appear and then
// binds the controller, a second or two of forks and sysfs writes. Inline, that
// froze the interface for the duration, and on this device a stalled interface
// means a watchdog reboot.
static void *adb_apply_thread(void *arg) {
	adb_apply(arg != NULL);
	return NULL;
}

bool adb_set_enabled(bool enabled) {
	wanted = enabled;
	config_set_bool("system", "adb", enabled);
	config_save();
	debug_refresh();

	pthread_t thread;
	if (pthread_create(&thread, NULL, adb_apply_thread, enabled ? (void *)1 : NULL) != 0) {
		return adb_apply(enabled); // no thread to be had: do it here rather than not at all
	}
	pthread_detach(thread);
	return true;
}

// An adbd to run and an interface to be reached over. A firmware with neither
// of the two gets a row that says so rather than a switch that never comes up.
bool adb_tcp_available(void) {
	static const char *const daemons[] = {"/usr/bin/adbd", "/system/bin/adbd", "/sbin/adbd"};
	bool daemon = false;
	for (size_t i = 0; i < sizeof(daemons) / sizeof(daemons[0]) && !daemon; i++) {
		daemon = access(daemons[i], X_OK) == 0;
	}
	return daemon && access("/sys/class/net/wlan0", F_OK) == 0;
}

void adb_tcp_set_enabled(bool enabled) {
	if (enabled && !adb_tcp_available()) {
		fprintf(stderr, "adb: no adbd or no wlan0 here; wireless ADB stays off\n");
		return;
	}

	adb_tcp_port_remember();
	adb_tcp_record(enabled);

	pthread_t thread;
	if (pthread_create(&thread, NULL, adb_tcp_apply_thread, enabled ? (void *)1 : NULL) != 0) {
		adb_tcp_apply(enabled); // no thread to be had: do it here rather than not at all
		return;
	}
	pthread_detach(thread);
}

void adb_apply_saved_state(void) {
	if (!config_get_bool("system", "adb", false)) {
		return;
	}
	wanted = true;

	if (adb_is_running()) {
		printf("adb: already running\n");
		return;
	}

	printf("adb: enabled in the settings, starting it\n");
	usb_gadget_yield_to_adb(); // no-op this early (the gadget comes up later)
	if (configfs_is_ours()) {
		adb_gadget_start(tcp_wanted ? adb_tcp_port() : 0, true);
	} else {
		run_script(adb_script(), "start");
	}
}

// After adb_apply_saved_state(): USB adbd first, because a daemon that has to
// serve both is restarted here with the port in place rather than started twice.
// Blocking, like the USB one -- a developer option left on costs the boot a
// couple of seconds, which is what USB ADB has always cost.
void adb_tcp_apply_saved_state(void) {
	bool saved = config_get_bool("system", "adb_tcp", false);
	tcp_wanted = saved;
	if (!saved) {
		return;
	}

	if (!adb_tcp_available()) {
		fprintf(stderr, "adb: wireless ADB is saved on, but this firmware has no adbd/wlan0\n");
		adb_tcp_record(false);
		return;
	}

	// No Wi-Fi address is needed for this: the listener comes up on 0.0.0.0
	// whatever wlan0 is doing, and the row says so when there is nothing to
	// connect to yet.
	adb_tcp_port_remember();
	printf("adb: wireless ADB enabled in the settings, starting it\n");
	pthread_mutex_lock(&apply_lock);
	if (!adb_tcp_start_locked(adb_tcp_port())) {
		adb_tcp_start_failed_locked();
	}
	pthread_mutex_unlock(&apply_lock);
}
