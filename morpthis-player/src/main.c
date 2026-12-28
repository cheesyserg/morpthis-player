#include "lvgl/lvgl.h"
// Read-only diagnostics: the pressed object's focus flag and the release throw
// vector. Both are what LVGL itself acts on; neither is changed here.
#include "lvgl/src/indev/lv_indev_private.h"
// lv_timer_t is opaque from LVGL 9.2; the refresh pacing reads last_run.
#include "lvgl/src/misc/lv_timer_private.h"

#include <dirent.h>
#include <errno.h>
#include <malloc.h>
#include <poll.h>
#include <sys/mman.h>
#include <pthread.h>
#include <linux/input.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ucontext.h>
#include <sys/stat.h>
#include <unistd.h>

#include "src/gui/nowplaying/cover.h"
#include "src/system/audio/waveform.h"
#include "src/gui/board_profile.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/shell/gui.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/settings/powersettings.h"
#include "src/gui/settings/settings.h"
#include "src/system/device/adb.h"
#include "src/system/audio/alsa-controls.h"
#include "src/system/playback/sleeptimer.h"
#include "src/system/audio/usbaudio.h"
#include "src/system/audio/audio.h"
#include "src/system/library/audiobookdb.h"
#include "src/system/bluetooth/bluetooth.h"
#include "src/system/bluetooth/btlog.h"
#include "src/system/bluetooth/btplayer.h"
#include "src/system/device/clock.h"
#include "src/system/device/factoryreset.h"
#include "src/system/core/config.h"
#include "src/system/core/debug.h"
#include "src/system/core/lang.h"
#include "src/system/device/led.h"
#include "src/system/audio/eq.h"
#include "src/system/audio/headset.h"
#include "src/system/input/keymap.h"
#include "src/system/remote/dlna.h"
#include "src/system/remote/sonixlink.h"
#include "src/system/core/panel.h"
#include "src/system/core/streamkeys.h"
#include "src/system/lastfm/lastfm.h"
#include "src/system/library/library.h"
#include "src/system/core/logging.h"
#include "src/system/playback/playlist.h"
#include "src/system/library/playlists.h"
#include "src/system/device/power.h"
#include "src/system/device/screenshot.h"
#include "src/system/device/sysinfo.h"
#include "src/system/net/tls.h"
#include "src/system/device/system.h"
#include "src/system/device/touchcal.h"
#include "src/system/device/usb.h"
#include "src/system/core/utils.h"
#include "src/system/net/wifi.h"


static volatile sig_atomic_t running = 1;

// Page flips the panel actually took. Read by the drag diagnostic, written by
// the presenter thread; a relaxed counter is all this needs to be.
static volatile uint32_t presented_frames;

#ifdef HOST_BUILD
// Screenshot trigger on the simulator. The device uses volume-up plus power,
// physical keys that do not exist here, so creating /tmp/morpthis/shot takes their
// place and runs the same screenshot path (copy, flash, PNG writer).
static void host_shot_poll_cb(lv_timer_t *timer) {
	(void)timer;
	if (access("/tmp/morpthis/shot", F_OK) == 0) {
		remove("/tmp/morpthis/shot");
		screenshot_request();
	}
}
#endif

// "Remember track", deferred: restoring the remembered track kicks off a cover
// decode and an audio open, which must not run while the very first frame is
// still being put together. It is scheduled a moment after the UI has painted.
// True when a track was put back.
static bool restore_saved_track(void) {
	char saved_track[512];
	double saved_pos = 0;
	if (!library_playback_state_load(saved_track, sizeof(saved_track), &saved_pos) ||
		access(saved_track, R_OK) != 0) {
		return false;
	}

	player_prime_cover(saved_track);

	// The queue is saved next to the track, so a library list or a shuffled
	// order comes back as the queue the user left behind rather than as a
	// folder queue built out of the remembered file.
	// A queue that was a library list comes back as the query it was, re-run
	// against whatever the library holds now, so a rescan since the last boot
	// is reflected rather than restored around.
	library_index_spec_t spec;
	int spec_pos = 0;
	bool had_query = library_queue_load_query(&spec, &spec_pos);
	if (had_query) {
		library_index_t *ix = library_index_open(spec.kind, spec.filter, spec.value, spec.order, spec.desc);
		if (library_index_count(ix) > 0) {
			// Whatever was added to that queue by hand rides in the same table
			// the path form uses; here it is a handful of rows, not a library.
			// Each carries the slot it sat at, so they go back where they were
			// instead of in front of whatever is playing.
			char **extra = NULL;
			int *extra_slots = NULL;
			int extra_count = library_queue_load_extra(&extra, &extra_slots);
			player_restore_index(ix, spec_pos, (const char *const *)extra, extra_slots, extra_count, saved_track,
								 saved_pos);
			library_queue_free(extra, extra_count);
			free(extra_slots);
			return true;
		}
		library_index_close(ix);
	}

	// The rows form, but only when there was no query: with one, whatever is in
	// that table is the handful of tracks added to the library queue by hand,
	// and restoring those alone comes back as a two-track folder queue.
	char **queue = NULL;
	int queue_index = 0;
	bool queue_custom = false;
	int queue_count = had_query ? 0 : library_queue_load(&queue, &queue_index, &queue_custom);
	if (queue_count > 0) {
		player_restore_list((const char *const *)queue, queue_count, queue_index, queue_custom, saved_track, saved_pos);
		library_queue_free(queue, queue_count);
		return true;
	}

	player_restore_track(saved_track, saved_pos);
	return true;
}

static void restore_track_timer_cb(lv_timer_t *timer) {
	lv_timer_delete(timer);
	restore_saved_track();
}

#ifndef HOST_BUILD
// Powering the Bluetooth radio down waits for three daemons to take their
// SIGTERM, so it happens off the interface thread. See the call site.
static void *bluetooth_off_thread(void *arg) {
	(void)arg;
	power_bluetooth_off();
	return NULL;
}
#endif

static void sigint_handler(int sig) {
	(void)sig;
	running = 0;
}

// ---------------------------------------------------------------------------
// staying alive
//
// morpthis_player.sh starts the player through morpthis_launch, which does
// `sleep 1; reboot` when it exits (the shell does it on a rootfs without it).
// Whatever the reason -- a clean exit, a failed display init, a segfault, a
// stray SIGPIPE -- the moment this process goes away the device reboots, so a
// bug that would be a crash on a PC is a boot loop here, with no console.
//
// Two rules follow. Nothing may kill the process by default, and no failure
// path may return from main(): it parks instead, which leaves the device up,
// ADB reachable and the log readable.
// ---------------------------------------------------------------------------

// Everything the crash handler writes is also kept here, so the same text can
// be handed to the black box in one go. Static, because a signal handler has
// no business allocating.
static char crash_text[512];
static size_t crash_used;

static void crash_keep(const char *text, size_t len) {
	if (crash_used + len >= sizeof(crash_text)) {
		len = sizeof(crash_text) - 1 - crash_used;
	}
	if (len == 0) {
		return;
	}
	memcpy(crash_text + crash_used, text, len);
	crash_used += len;
}

static void write_raw(const char *text) {
	size_t len = strlen(text);
	ssize_t ignored = write(STDERR_FILENO, text, len);
	(void)ignored;
	crash_keep(text, len);
}

// Writes an unsigned value as hex. Async-signal-safe: no snprintf, no malloc.
static void write_hex(unsigned long value) {
	static const char digits[] = "0123456789abcdef";
	char buf[2 + 2 * sizeof(unsigned long)];
	char *p = buf + sizeof(buf);
	do {
		*--p = digits[value & 0xf];
		value >>= 4;
	} while (value);
	*--p = 'x';
	*--p = '0';
	size_t len = (size_t)(buf + sizeof(buf) - p);
	ssize_t ignored = write(STDERR_FILENO, p, len);
	(void)ignored;
	crash_keep(p, len);
}

// The same as a plain decimal. A pid in hex is a pid nobody can match against
// what `ps` prints, and matching it is the whole point of printing it.
static void write_dec(unsigned long value) {
	char buf[3 * sizeof(unsigned long) + 1];
	char *p = buf + sizeof(buf);
	do {
		*--p = (char)('0' + (value % 10));
		value /= 10;
	} while (value);
	size_t len = (size_t)(buf + sizeof(buf) - p);
	ssize_t ignored = write(STDERR_FILENO, p, len);
	(void)ignored;
	crash_keep(p, len);
}

// ---------------------------------------------------------------------------
// what the machine was holding when it fell over
//
// On this device the kernel reports every user fault with si_code SI_KERNEL
// (0x80) and si_addr zero, so the address that faulted is NOT in the siginfo
// and a logged "fault address: 0x0" is an empty field, not a null pointer. It
// has to be worked out instead: disassemble the instruction at the program
// counter and read the register it used, which means the registers have to be
// in the log.
//
// Same reason for the stack. -O3 with no frame pointer leaves nothing a
// backtrace can walk, but return addresses are still lying in the frames, so
// reading the stack and keeping every word that falls inside the program's own
// code gives the chain of callers back. Both are plain memory reads, which is
// all a signal handler is allowed to do.
// ---------------------------------------------------------------------------

// The program's code, for telling a return address from a number that happens
// to be on the stack. Weak: a toolchain that defines neither simply gets no
// trace rather than a link error.
extern char _ftext[] __attribute__((weak));
extern char __executable_start[] __attribute__((weak));
extern char etext[] __attribute__((weak));

static uintptr_t text_begin(void) {
	if (_ftext) {
		return (uintptr_t)_ftext; // what the MIPS linker calls it
	}
	return (uintptr_t)__executable_start;
}

#if defined(__GLIBC__) && defined(__mips__)
#define CRASH_REGS 32
static const char *const REG_NAMES[CRASH_REGS] = {
	"zero", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2",	 "t3", "t4", "t5", "t6", "t7",
	"s0",	"s1", "s2", "s3", "s4", "s5", "s6", "s7", "t8", "t9", "k0",	 "k1", "gp", "sp", "s8", "ra",
};
static uintptr_t crash_reg(const ucontext_t *uc, int i) { return (uintptr_t)uc->uc_mcontext.gregs[i]; }
static uintptr_t crash_pc(const ucontext_t *uc) { return (uintptr_t)uc->uc_mcontext.pc; }
static uintptr_t crash_sp(const ucontext_t *uc) { return (uintptr_t)uc->uc_mcontext.gregs[29]; }
#elif defined(__GLIBC__) && defined(__x86_64__)
// The host build, so the whole report can be exercised in the simulator and
// not only on a device nobody can attach a debugger to.
//
// The REG_* names live behind _GNU_SOURCE, which this file does not ask for;
// the numbers are fixed by the x86-64 ABI's gregset_t and are only ever used
// here.
#ifndef REG_RSP
#define REG_RSP 15
#define REG_RIP 16
#endif
#define CRASH_REGS 16
static const char *const REG_NAMES[CRASH_REGS] = {
	"r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15", "rdi", "rsi", "rbp", "rbx", "rdx", "rax", "rcx", "rsp",
};
static uintptr_t crash_reg(const ucontext_t *uc, int i) { return (uintptr_t)uc->uc_mcontext.gregs[i]; }
static uintptr_t crash_pc(const ucontext_t *uc) { return (uintptr_t)uc->uc_mcontext.gregs[REG_RIP]; }
static uintptr_t crash_sp(const ucontext_t *uc) { return (uintptr_t)uc->uc_mcontext.gregs[REG_RSP]; }
#endif

#ifdef CRASH_REGS
// Four to a line, named, because a column of bare numbers is unreadable and the
// name is what says which one the faulting instruction was using.
static void write_registers(const ucontext_t *uc) {
	for (int i = 0; i < CRASH_REGS; i++) {
		write_raw((i % 4) == 0 ? "*** " : "  ");
		write_raw(REG_NAMES[i]);
		write_raw("=");
		write_hex(crash_reg(uc, i));
		if ((i % 4) == 3) {
			write_raw("\n");
		}
	}
}

// Where the stack pointer sits between the two ends of the stack. A fault on a
// store to sp with a handful of bytes left below it is a stack overflow and
// needs no further explanation; a fault with megabytes to spare is something
// else entirely, and knowing which is which is the difference between looking
// for the right bug and looking for the wrong one.
static void write_stack_room(uintptr_t sp) {
	uintptr_t low = 0, high = 0;
	write_raw("*** sp: ");
	write_hex(sp);
	if (!thread_stack_bounds(&low, &high)) {
		write_raw("  (stack bounds unknown on this thread)\n");
		return;
	}
	write_raw("  stack ");
	write_hex(low);
	write_raw("..");
	write_hex(high);
	if (sp < low || sp >= high) {
		write_raw("  OUTSIDE ITS STACK\n");
		return;
	}
	write_raw("  room left ");
	write_dec((unsigned long)(sp - low));
	write_raw(" bytes, used ");
	write_dec((unsigned long)(high - sp));
	write_raw("\n");
}

// The first CRASH_TRACE_MAX words still on the stack that point into the
// program's own code. Not a backtrace -- there is no unwinding here and dead
// frames leave stale addresses behind -- but running them through addr2line
// names the functions that were on the way in.
#define CRASH_TRACE_MAX 24

static void write_stack_trace(uintptr_t sp) {
	uintptr_t low = 0, high = 0;
	uintptr_t code_begin = text_begin();
	uintptr_t code_end = (uintptr_t)etext;

	// Only within bounds that are known: reading past the end of a stack would
	// fault a second time, inside the handler, and the log would say nothing at
	// all -- which is the one failure this whole function exists to prevent.
	if (!code_begin || !code_end || code_begin >= code_end) {
		return;
	}
	if (!thread_stack_bounds(&low, &high) || sp < low || sp >= high) {
		return;
	}

	write_raw("*** on the stack, addr2line these:\n*** ");
	int shown = 0;
	for (uintptr_t at = sp; at + sizeof(uintptr_t) <= high && shown < CRASH_TRACE_MAX;
		 at += sizeof(uintptr_t)) {
		uintptr_t word;
		memcpy(&word, (const void *)at, sizeof(word));
		if (word < code_begin || word >= code_end) {
			continue;
		}
		write_hex(word);
		shown++;
		write_raw((shown % 6) == 0 ? "\n*** " : " ");
	}
	write_raw("\n");
}
#endif

// The three breadcrumbs, whichever of them has something to say. They cost
// nothing when empty, and together they are what says which file the player
// had in hand when it fell over.
static void write_crumbs(void) {
	static const struct {
		const char *label;
		const char *(*read)(void);
	} CRUMBS[] = {
		{"*** last file the player touched: ", crumb_get},
		{"*** track: ", crumb_track},
		{"*** decoding the artwork of: ", crumb_artwork},
	};

	for (size_t i = 0; i < sizeof(CRUMBS) / sizeof(CRUMBS[0]); i++) {
		const char *what = CRUMBS[i].read();
		if (what && what[0]) {
			write_raw(CRUMBS[i].label);
			write_raw(what);
			write_raw("\n");
		}
	}
}

// Runs on SIGSEGV and friends. Only async-signal-safe calls here: write(2) to
// the log, then park. Deliberately does not re-raise, because dying is what
// causes the reboot.
//
// With the program counter in the log,
//   mipsel-rockbox-linux-gnu-addr2line -f -e morpthis_player 0x...
// names the function and the line.
static void crash_handler(int sig, siginfo_t *info, void *context) {
	const char *name = "signal";
	switch (sig) {
	case SIGSEGV:
		name = "SIGSEGV (bad memory access)";
		break;
	case SIGBUS:
		name = "SIGBUS (misaligned or bad address)";
		break;
	case SIGILL:
		name = "SIGILL (illegal instruction)";
		break;
	case SIGFPE:
		name = "SIGFPE (arithmetic error)";
		break;
	case SIGABRT:
		name = "SIGABRT (abort)";
		break;
	default:
		break;
	}

	write_raw("\n*** morpthis_player crashed: ");
	write_raw(name);
	write_raw(" ***\n");

	if (info) {
		write_raw("*** fault address: ");
		write_hex((unsigned long)info->si_addr);
		write_raw("  code: ");
		write_hex((unsigned long)info->si_code);
		write_raw("\n");
	}

#ifdef CRASH_REGS
	if (context) {
		const ucontext_t *uc = (const ucontext_t *)context;
		uintptr_t sp = crash_sp(uc);

		write_raw("*** pc: ");
		write_hex(crash_pc(uc));
#if defined(__mips__)
		write_raw("  ra: ");
		write_hex(crash_reg(uc, 31));
#endif
		write_raw("\n*** addr2line -f -C -i -e morpthis_player <pc> <ra>\n");

		// The stack first: it is the one question with a yes-or-no answer, and
		// it decides whether the registers below are even worth reading.
		write_stack_room(sp);
		write_registers(uc);
		write_stack_trace(sp);
	}
#else
	(void)context;
#endif

	write_crumbs();

	// Ask the scan to stop. Two stores to a bool, which is all this call is, so
	// it is safe from here -- and without it the scan thread keeps naming files
	// and the report ends up buried in the middle of the log.
	library_scan_stop();

	write_raw("*** staying alive so the device does not reboot; kill it over ADB to exit ***\n");

	// The log lives on the microSD and the card is never unmounted on the way
	// out, so a device whose power is pulled while frozen loses whatever the
	// kernel had not written back. fsync + sync put the crash block on the
	// card before anything else happens. Both are async-signal-safe.
	fsync(STDERR_FILENO);
	sync();

	// The charger back on. The player is about to sit here doing nothing, and
	// if it went down holding the charge limit the battery would never fill
	// again -- the charger driver keeps that bit until the next boot. One write
	// to one sysfs node, which is safe enough to do from here.
	power_charging_release();

	for (;;) {
		pause();
	}
}

#ifndef HOST_BUILD
// Called instead of returning from main() when something has gone wrong.
static void park(const char *reason) {
	fprintf(stderr, "*** %s\n", reason);
	fprintf(stderr, "*** staying alive so the device does not reboot; kill it over ADB to exit\n");
	fflush(stderr);

	while (running) {
		sleep(3600);
	}
}
#endif

#ifndef HOST_BUILD
// A couple of lines of process and system memory state. The same ones the
// watchdog prints when the interface locks up, but said once at boot so two
// boots can be compared.
static void report_memory(const char *when) {
	// For the process: VmSize is how much is mapped, VmRSS how much is really
	// in RAM, VmLck how much is pinned there and cannot be freed. VmLck is the
	// line that counts: it should be the code and nothing else.
	FILE *st = fopen("/proc/self/status", "r");
	if (st) {
		char line[128];
		while (fgets(line, sizeof(line), st)) {
			if (strncmp(line, "VmSize:", 7) == 0 || strncmp(line, "VmRSS:", 6) == 0 ||
				strncmp(line, "VmLck:", 6) == 0) {
				fprintf(stderr, "memory (%s): %s", when, line);
			}
		}
		fclose(st);
	}

	FILE *mi = fopen("/proc/meminfo", "r");
	if (mi) {
		char line[128];
		while (fgets(line, sizeof(line), mi)) {
			if (strncmp(line, "MemTotal:", 9) == 0 || strncmp(line, "MemFree:", 8) == 0 ||
				strncmp(line, "MemAvailable:", 13) == 0) {
				fprintf(stderr, "memory (%s): %s", when, line);
			}
		}
		fclose(mi);
	}
}


// Pins the executable pages -- the player's and the libraries' -- in RAM, and
// nothing else.
//
// Under memory pressure the kernel evicts clean code pages; the playback
// thread then page-faults in the middle of a FLAC frame with the card busy on
// a cover, stalls for seconds, and the starved audio stream dies with EIO. A
// fault in an icon only delays a redraw, so everything that is not code is
// left to the kernel: mlockall(MCL_CURRENT) would hold the untouched .bss and
// megabytes of icons in RAM at full price, on a machine with fifty-five.
//
// "Holds code" means executable AND NOT WRITABLE. The x alone is not enough:
// an ELF carrying no PT_GNU_STACK segment, or one marked executable, gets
// READ_IMPLIES_EXEC, and from then on the data segment, the .bss, the heap and
// the stack all come out of /proc/self/maps as "rwxp". Code is never writable,
// so the test is "r-x". The writable-and-executable bytes are counted and
// reported rather than silently dropped, because their being anything other
// than zero is what says this process runs under that flag.
//
// The map cannot tell code from read-only data either: this binary uses the
// classic two-segment layout, and the R E LOAD carries
//
//     .init .text .MIPS.stubs .fini .rodata .eh_frame_hdr .eh_frame
//
// in a single mapping. The linker places `etext` between .fini and .rodata, so
// the one mapping that holds this very function is locked only as far as
// etext and the read-only tail behind it is left to the kernel. Every other
// mapping, libraries included, is pinned whole: reading the marker wrong must
// cost protection, never correctness.
//
// If /proc/self/maps cannot be read, mlockall(MCL_CURRENT) is the fallback --
// pinning too much costs memory, never correctness.

// Provided by the linker: the first address past the code.
extern char etext[];

static void lock_code_pages(void) {
	FILE *maps = fopen("/proc/self/maps", "r");
	if (!maps) {
		if (mlockall(MCL_CURRENT) != 0) {
			perror("mlockall");
		}
		return;
	}

	long page_size = sysconf(_SC_PAGESIZE);
	unsigned long page = page_size > 0 ? (unsigned long)page_size : 4096u;
	unsigned long code_end = (unsigned long)etext;
	unsigned long here = (unsigned long)&lock_code_pages;

	char line[256];
	unsigned long locked = 0;
	unsigned long writable = 0;
	unsigned long readonly = 0;
	int regions = 0;
	int refused = 0;

	while (fgets(line, sizeof(line), maps)) {
		unsigned long start = 0;
		unsigned long end = 0;
		char perms[8] = "";
		if (sscanf(line, "%lx-%lx %7s", &start, &end, perms) != 3 || end <= start) {
			continue;
		}
		if (perms[2] != 'x') {
			continue;
		}
		// Executable and writable: data wearing the x this process gives to
		// everything readable. See the note above.
		if (perms[1] == 'w') {
			writable += end - start;
			continue;
		}

		unsigned long stop = end;
		// The player's own mapping, and the marker inside it: everything past
		// etext is .rodata and the unwind tables.
		if (here >= start && here < end && code_end > start && code_end < end) {
			stop = (code_end + page - 1) & ~(page - 1);
			if (stop > end) {
				stop = end;
			}
			readonly += end - stop;
		}

		if (mlock((void *)start, (size_t)(stop - start)) == 0) {
			locked += stop - start;
			regions++;
		} else {
			// The kernel keeps a few mappings of its own that cannot be
			// locked; they are not the player's code.
			refused++;
		}
	}
	fclose(maps);

	fprintf(stderr,
			"memory: %d code regions locked in RAM (%lu kB), %d refused, "
			"left %lu kB writable and %lu kB read-only\n",
			regions, locked / 1024, refused, writable / 1024, readonly / 1024);
}

// Tells the kernel who to kill when memory runs out. The player is the last
// thing that should go, because killing it reboots the device. The flip side
// of being this protected is that the player must never ask for more memory
// than the device can give -- see the decode budget in cover.c, which keeps a
// big cover from turning this protection into a thrashing kernel.
static void set_oom_priority(const char *value) {
	FILE *f = fopen("/proc/self/oom_score_adj", "w");
	if (!f) {
		return;
	}
	fputs(value, f);
	fclose(f);
}
#endif

// ---------------------------------------------------------------------------
// the interface watchdog
//
// If the interface thread ever stops turning the event loop, the device looks
// frozen and the log says nothing. This thread watches a heartbeat the main
// loop increments; when it stalls for a few seconds, every thread's name,
// state and kernel wait channel goes to the log, which names the stuck thread
// and the exact kernel call it is stuck in.
// ---------------------------------------------------------------------------

static volatile uint32_t ui_heartbeat;

#define WATCHDOG_STALL_SECONDS 5

// And how long a play request may sit unclaimed before the same dump is taken
// for the playback thread. Generous: opening a device can legitimately take a
// couple of seconds against a card that is still tearing the last stream down,
// and a track that is starting has already cleared the request by then.
#define WATCHDOG_PLAY_STALL_MS 10000

static void watchdog_dump_threads(void) {
	// Memory first: a stall with MemAvailable on the floor is the kernel
	// thrashing, not a bug in any one thread. Dirty and Writeback are pages
	// waiting to reach the card, so when those are most of what is missing the
	// card is the bottleneck and nobody has allocated anything. VmRSS answers
	// the other half -- whether the player itself has grown.
	FILE *mi = fopen("/proc/meminfo", "r");
	if (mi) {
		char line[128];
		while (fgets(line, sizeof(line), mi)) {
			if (strncmp(line, "MemFree:", 8) == 0 || strncmp(line, "MemAvailable:", 13) == 0 ||
				strncmp(line, "Dirty:", 6) == 0 || strncmp(line, "Writeback:", 10) == 0) {
				fprintf(stderr, "watchdog:   %s", line);
			}
		}
		fclose(mi);
	}

	FILE *st = fopen("/proc/self/status", "r");
	if (st) {
		char line[128];
		while (fgets(line, sizeof(line), st)) {
			if (strncmp(line, "VmRSS:", 6) == 0 || strncmp(line, "Threads:", 8) == 0) {
				fprintf(stderr, "watchdog:   %s", line);
			}
		}
		fclose(st);
	}

	const char *doing = crumb_get();
	if (doing && doing[0]) {
		fprintf(stderr, "watchdog:   last file: %s\n", doing);
	}
	if (crumb_track()[0]) {
		fprintf(stderr, "watchdog:   track: %s\n", crumb_track());
	}
	if (crumb_artwork()[0]) {
		fprintf(stderr, "watchdog:   decoding artwork of: %s\n", crumb_artwork());
	}

	DIR *tasks = opendir("/proc/self/task");
	if (!tasks) {
		return;
	}

	struct dirent *de;
	while ((de = readdir(tasks)) != NULL) {
		if (de->d_name[0] == '.') {
			continue;
		}

		char path[96], comm[32] = "?", state = '?', wchan[128] = "?";

		// Task ids are small integers, so the explicit precision only bounds a
		// case that cannot happen, and keeps the compiler quiet about it.
		snprintf(path, sizeof(path), "/proc/self/task/%.32s/comm", de->d_name);
		FILE *f = fopen(path, "r");
		if (f) {
			if (fgets(comm, sizeof(comm), f)) {
				comm[strcspn(comm, "\n")] = '\0';
			}
			fclose(f);
		}

		snprintf(path, sizeof(path), "/proc/self/task/%.32s/stat", de->d_name);
		f = fopen(path, "r");
		if (f) {
			// pid (comm) state ... -- the comm can hold spaces, so find the
			// closing parenthesis rather than trusting scanf.
			char line[256];
			if (fgets(line, sizeof(line), f)) {
				char *close = strrchr(line, ')');
				if (close && close[1] == ' ') {
					state = close[2];
				}
			}
			fclose(f);
		}

		snprintf(path, sizeof(path), "/proc/self/task/%.32s/wchan", de->d_name);
		f = fopen(path, "r");
		if (f) {
			size_t n = fread(wchan, 1, sizeof(wchan) - 1, f);
			wchan[n] = '\0';
			fclose(f);
		}

		fprintf(stderr, "watchdog:   tid %s (%s) state=%c wchan=%s\n", de->d_name, comm, state, wchan);
	}
	closedir(tasks);
	fflush(stderr);
}

static void *watchdog_thread(void *arg) {
	(void)arg;

	// Above the playback thread, which runs SCHED_RR at 10.
	//
	// The whole point of this thread is to report a device that has stopped
	// answering, and the way it stops answering on one core is a real-time
	// thread that never blocks. At normal priority the watchdog is exactly as
	// starved as the interface it is meant to report on -- which is why a freeze
	// can leave a log with nothing in it at all. It sleeps a second at a time
	// and then reads a few files, so it cannot take anything from the audio.
	thread_be_realtime("watchdog", 20);

	uint32_t last = ui_heartbeat;
	unsigned last_turns = audio_loop_turns();
	int stalled_for = 0;
	bool dumped = false;

	// The other thread worth watching. A stalled interface is obvious to the
	// person holding the device; a stalled playback thread is not -- the
	// interface answers, the track is logged as requested, and no sound comes
	// out, from any output. wchan in the dump names the syscall it went into
	// and did not come back from.
	bool play_dumped = false;

	for (;;) {
		sleep(1);

		// Above every other real-time thread, so this still runs while one of
		// them holds the core.
		logging_follow_kernel();
		logging_sync();

		unsigned turns = audio_loop_turns();
		unsigned turns_this_second = turns - last_turns;
		last_turns = turns;

		long waiting_ms = audio_play_request_age_ms();
		if (waiting_ms >= WATCHDOG_PLAY_STALL_MS) {
			if (!play_dumped) {
				play_dumped = true;
				fprintf(stderr, "watchdog: the playback thread has not taken a play request for %ld ms -- thread dump:\n",
						waiting_ms);
				watchdog_dump_threads();
				logging_sync();
			}
		} else {
			play_dumped = false;
		}

		uint32_t now = ui_heartbeat;
		if (now != last) {
			if (dumped) {
				fprintf(stderr, "watchdog: UI recovered after ~%d s\n", stalled_for);
			}
			last = now;
			stalled_for = 0;
			dumped = false;
			continue;
		}

		stalled_for++;
		if (stalled_for >= WATCHDOG_STALL_SECONDS && !dumped) {
			fprintf(stderr, "watchdog: UI thread has not run for %d s (playback loop %u turns in the last second) "
							"-- thread dump:\n",
					stalled_for, turns_this_second);
			watchdog_dump_threads();
			logging_sync();
			dumped = true; // once per stall, not once per second
		}
	}

	return NULL;
}

static void watchdog_start(void) {
	pthread_t thread;
	if (pthread_create(&thread, NULL, watchdog_thread, NULL) == 0) {
		pthread_detach(thread);
	}
}

// Runs on SIGTERM and the other "stop now" signals.
//
// These are not faults, so the crash handler above never sees them. The
// interesting part is not the signal but the sender: SA_SIGINFO carries the pid
// of whoever asked, so a supervisor script killing the player and the user
// holding the power button can be told apart afterwards.
//
// It reports and then dies the way it would have died anyway: default action,
// re-raise. Nothing about the shutdown changes.
static void terminate_handler(int sig, siginfo_t *info, void *context) {
	(void)context;

	const char *name = "signal";
	switch (sig) {
	case SIGTERM:
		name = "SIGTERM (asked to stop)";
		break;
	case SIGINT:
		name = "SIGINT";
		break;
	case SIGQUIT:
		name = "SIGQUIT";
		break;
	case SIGHUP:
		name = "SIGHUP";
		break;
	default:
		break;
	}

	write_raw("\n*** morpthis_player is being stopped: ");
	write_raw(name);
	write_raw(" ***\n");

	// si_pid is 0 when the kernel sent it rather than a process.
	if (info) {
		write_raw("*** sent by pid ");
		write_dec((unsigned long)info->si_pid);
		write_raw(" uid ");
		write_dec((unsigned long)info->si_uid);
		write_raw("\n");
	}

	write_crumbs();

	library_scan_stop();

	fsync(STDERR_FILENO);
	sync();

	signal(sig, SIG_DFL);
	raise(sig);
}

static void install_signal_guards(void) {
	// A closed socket or pipe must never be fatal: a failed sys_server
	// handshake would otherwise be a boot loop.
	signal(SIGPIPE, SIG_IGN);

	// A stack overflow raises SIGSEGV with no room left to run the handler in,
	// and the handler then faults again and the process dies with nothing in
	// the log. SA_ONSTACK sends it to the separate stack instead; the kernel
	// ignores the flag on a thread that has none.
	thread_signal_stack();

	// sigaction, not signal(): SA_SIGINFO is what carries the faulting
	// address and the register state the log needs.
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = crash_handler;
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
	sigemptyset(&sa.sa_mask);

	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	sigaction(SIGILL, &sa, NULL);
	sigaction(SIGFPE, &sa, NULL);
	sigaction(SIGABRT, &sa, NULL);

	// The other way a process ends: someone asks it to. SIGKILL is missing
	// from this list because it cannot be caught -- what catches that one is
	// the kernel's own log, read back at the next start (see
	// logging_report_previous_run).
	struct sigaction term;
	memset(&term, 0, sizeof(term));
	term.sa_sigaction = terminate_handler;
	term.sa_flags = SA_SIGINFO | SA_ONSTACK;
	sigemptyset(&term.sa_mask);

	sigaction(SIGTERM, &term, NULL);
	sigaction(SIGINT, &term, NULL);
	sigaction(SIGQUIT, &term, NULL);
	sigaction(SIGHUP, &term, NULL);
}

#ifdef HOST_BUILD
#include <SDL2/SDL.h>

#define GET_MUSIC_DIR() (snprintf((char[256]){0}, 256, "%s/Music", getenv("HOME") ? getenv("HOME") : ""))
#else
#include <fcntl.h>
#include <linux/fb.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#endif

// The longest the main loop will ever sleep between passes of
// lv_timer_handler(). See the loop itself for why this cap exists.
#define MAIN_LOOP_MAX_SLEEP_MS 250

// A pass of lv_timer_handler() that runs past this is long enough to be seen as
// a stall rather than a dropped frame. Reported by the loop below.
#define UI_SLOW_PASS_MS 50

// ---------------------------------------------------------------------------
// Kinetic scroll tuning.
//
// LVGL has kinetic scrolling of its own -- the list glides and brakes when the
// finger lifts -- but with the factory values it is barely noticeable on this
// screen. Two knobs, both per-indev:
//
//   * scroll_throw: the percentage the velocity drops on each frame of the
//     throw animation. The default 10 kills the glide in half a second; at 5
//     it lasts about twice as long and travels about twice as far.
//   * scroll_limit: how many pixels the finger must move before LVGL calls it
//     a scroll rather than a tap. The default 10 is a lot on a 480x720 panel
//     and the scroll starts late; at 4 the list latches on immediately.
//
// Applied to both the device touch panel and the simulator mouse, so the two
// feel the same.
// ---------------------------------------------------------------------------

#define SCROLL_THROW_DECAY_PCT 5
#define SCROLL_START_LIMIT_PX 4

// The display refreshes at LV_DEF_REFR_PERIOD (16 ms), but the pointer is read
// faster while a finger is down. lv_evdev drains every queued event and exposes
// only the latest point; at one read per display frame a controller that reports
// in bursts loses the positions in between and a slow scroll moves in visible
// steps. Sampling at 8 ms keeps those points apart; idle returns to 16 ms so the
// device does not wake twice as often with nothing to read.
#define POINTER_ACTIVE_READ_PERIOD_MS 8
#define POINTER_IDLE_READ_PERIOD_MS 16

// ---------------------------------------------------------------------------
// A drag is not a tap.
// ---------------------------------------------------------------------------
//
// LVGL drops the click only when a scrollable container claimed the gesture.
// This drops it for every other drag too: an indev event callback remembers
// where the finger landed and, when SHORT_CLICKED or CLICKED arrives more than
// TAP_SLOP_PX away from there, lv_indev_stop_processing() keeps the object from
// receiving it. RELEASED still arrives, for the handlers that drive a drag.
//
// The distance is from the press point to the release point; the indev
// callback is not offered PRESSING, so the path in between is not seen.
#define TAP_SLOP_PX 12

static void tap_guard_cb(lv_event_t *e) {
	lv_indev_t *indev = lv_indev_active();
	if (!indev || lv_indev_get_type(indev) != LV_INDEV_TYPE_POINTER) {
		return;
	}

	// One point for all pointers: there is only ever one pointer pressed.
	static lv_point_t press_at;

	lv_point_t p;
	lv_indev_get_point(indev, &p);

	lv_event_code_t code = lv_event_get_code(e);
	if (code == LV_EVENT_PRESSED) {
		press_at = p;
		return;
	}
	if (code != LV_EVENT_SHORT_CLICKED && code != LV_EVENT_CLICKED) {
		return;
	}

	int32_t dx = p.x - press_at.x;
	int32_t dy = p.y - press_at.y;
	if (dx * dx + dy * dy > TAP_SLOP_PX * TAP_SLOP_PX) {
		lv_indev_stop_processing(indev);
	}
}

static void tune_kinetic_scroll(lv_indev_t *indev) {
	if (!indev) {
		return;
	}
	lv_indev_set_scroll_throw(indev, SCROLL_THROW_DECAY_PCT);
	lv_indev_set_scroll_limit(indev, SCROLL_START_LIMIT_PX);
}

// What one drag cost, reported when the finger lifts.
//
// A pass is one lv_timer_handler(). The flush presents the damaged rectangle
// (directly, in queued mode) or hands it to the presenter. What matters is how
// many frames a drag produced, how often the pointer actually moved, whether a
// pass ran long, and whether the gap between two presented frames ran long:
// the last one is the difference between a busy pass and a frame the panel
// skipped.
static struct {
	bool active;
	lv_point_t press_at;
	lv_point_t last_point;
	uint32_t started;
	uint32_t frames;
	uint32_t moves;
	uint32_t pass_sum;
	uint32_t pass_max;
	uint32_t flush_sum_us;
	uint32_t flush_max_us;
	uint32_t presented_start;
	uint32_t frame_gap_sum_us;
	uint32_t frame_gap_max_us;
	uint32_t late_frames;
	uint64_t last_frame_us;
} drag_stats;

// The pointer the stats above are gathered from (the touch panel on the
// device, the mouse in the simulator). Read directly so a drag can be told
// apart from a slow scroll: a position that changes every pass means the touch
// stream is keeping up, one that changes every other pass does not.
static lv_indev_t *tuned_pointer;

// Kinetic scrolling and the tap guard, for the touch panel and the simulator mouse.
// Speed the pointer reads up only while a press is active. The read timer is
// what drains evdev, so the press has to raise the rate before the gesture can
// become a scroll.
static void pointer_pace_cb(lv_event_t *e) {
	lv_indev_t *indev = lv_indev_active();
	if (!indev || lv_indev_get_type(indev) != LV_INDEV_TYPE_POINTER) {
		return;
	}
	lv_timer_t *read_timer = lv_indev_get_read_timer(indev);
	if (!read_timer) {
		return;
	}
	lv_event_code_t code = lv_event_get_code(e);
	if (code == LV_EVENT_PRESSED) {
		lv_timer_set_period(read_timer, POINTER_ACTIVE_READ_PERIOD_MS);
		if (!debug_enabled()) {
			return;
		}
		lv_obj_t *pressed = indev->pointer.act_obj;
		if (pressed && lv_obj_is_click_focusable(pressed) && lv_obj_is_scroll_on_focus(pressed)) {
			DEBUG_ERR("input: pressed object still has scroll_on_focus set\n");
		}
		drag_stats.active = true;
		lv_indev_get_point(indev, &drag_stats.press_at);
		drag_stats.last_point = drag_stats.press_at;
		drag_stats.started = lv_tick_get();
		drag_stats.frames = 0;
		drag_stats.moves = 0;
		drag_stats.pass_sum = 0;
		drag_stats.pass_max = 0;
		drag_stats.flush_sum_us = 0;
		drag_stats.flush_max_us = 0;
		drag_stats.presented_start = presented_frames;
		drag_stats.frame_gap_sum_us = 0;
		drag_stats.frame_gap_max_us = 0;
		drag_stats.late_frames = 0;
		drag_stats.last_frame_us = 0;
	} else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
		lv_timer_set_period(read_timer, POINTER_IDLE_READ_PERIOD_MS);
		if (debug_enabled() && indev->pointer.scroll_obj) {
			int32_t throw_x = lv_indev_scroll_throw_predict(indev, LV_DIR_HOR);
			int32_t throw_y = lv_indev_scroll_throw_predict(indev, LV_DIR_VER);
			if (throw_x > 8 || throw_x < -8 || throw_y > 8 || throw_y < -8) {
				DEBUG_ERR("input: release throw predict x=%d y=%d\n", (int)throw_x, (int)throw_y);
			}
		}
		if (!drag_stats.active) {
			return;
		}
		drag_stats.active = false;
		if (!debug_enabled()) {
			return;
		}

		// A tap redraws a button in its pressed state once or twice; only a
		// gesture that actually travelled is worth a line.
		lv_point_t p;
		lv_indev_get_point(indev, &p);
		int32_t dx = p.x - drag_stats.press_at.x;
		int32_t dy = p.y - drag_stats.press_at.y;
		if (dx * dx + dy * dy <= TAP_SLOP_PX * TAP_SLOP_PX || drag_stats.frames == 0) {
			return;
		}
		uint32_t gaps = drag_stats.frames > 1 ? drag_stats.frames - 1 : 1;
		DEBUG_ERR("ui: drag %u ms, %u frames, %u moves, %u shown, gap avg %u max %u ms, late %u, "
				  "pass avg %u max %u ms, flush avg %u max %u ms\n",
				  lv_tick_get() - drag_stats.started, drag_stats.frames, drag_stats.moves,
				  presented_frames - drag_stats.presented_start, drag_stats.frame_gap_sum_us / gaps / 1000,
				  drag_stats.frame_gap_max_us / 1000, drag_stats.late_frames, drag_stats.pass_sum / drag_stats.frames,
				  drag_stats.pass_max, drag_stats.flush_sum_us / drag_stats.frames / 1000,
				  drag_stats.flush_max_us / 1000);
	}
}

static void tune_pointer(lv_indev_t *indev) {
	if (!indev) {
		return;
	}
	tune_kinetic_scroll(indev);
	tuned_pointer = indev;
	lv_timer_t *read_timer = lv_indev_get_read_timer(indev);
	if (read_timer) {
		lv_timer_set_period(read_timer, POINTER_IDLE_READ_PERIOD_MS);
	}
	lv_indev_add_event_cb(indev, pointer_pace_cb, LV_EVENT_ALL, NULL);
	lv_indev_add_event_cb(indev, tap_guard_cb, LV_EVENT_ALL, NULL);
}

// The panel of the player this binary was first written for, and what an
// unrecognised device-name falls back to.
#define SCREEN_WIDTH 480
#define SCREEN_HEIGHT 720

// The smallest regular panel the original layouts accept.  The TempoTec
// profile deliberately has its own, smaller floor; treating 240x320 as an
// invalid panel here was the reason board-specific widget sizes never reached
// the real framebuffer.
#define PANEL_MIN_WIDTH 320
#define PANEL_MIN_HEIGHT 480

// The panel size for gui_config_t, in this order: the TempoTec board profile;
// MORPTHIS_PANEL (for simulation); the model named in system-info.json; the model
// whose panel exactly matches the framebuffer; SCREEN_WIDTH x SCREEN_HEIGHT.
static void panel_size(int *width, int *height, int fb_w, int fb_h) {
	const bool tempotec = bp_is_tempotec_v1();
	const sysinfo_model_t *model = sysinfo_model();
	if (!tempotec && !model && fb_w > 0 && fb_h > 0) {
		model = sysinfo_model_by_panel(fb_w, fb_h);
		if (model) {
			printf("panel: system-info.json names no known model; the framebuffer is %dx%d, the %s's panel\n",
				   fb_w, fb_h, model->name);
		}
	}

	if (tempotec) {
		*width = bp_screen_w();
		*height = bp_screen_h();
	} else {
		*width = model ? model->panel_width : SCREEN_WIDTH;
		*height = model ? model->panel_height : SCREEN_HEIGHT;
	}

	const char *env = getenv("MORPTHIS_PANEL");
	int w = 0, h = 0;
	if (env && sscanf(env, "%dx%d", &w, &h) == 2 && w > 0 && h > 0) {
		*width = w;
		*height = h;
	}

	int min_w = tempotec ? 240 : PANEL_MIN_WIDTH;
	int min_h = tempotec ? 320 : PANEL_MIN_HEIGHT;
	if (*width < min_w || *height < min_h) {
		int fallback_w = tempotec ? bp_screen_w() : SCREEN_WIDTH;
		int fallback_h = tempotec ? bp_screen_h() : SCREEN_HEIGHT;
		printf("panel: %dx%d is too small to lay out, using %dx%d\n", *width, *height, fallback_w, fallback_h);
		*width = fallback_w;
		*height = fallback_h;
	}
}

static uint32_t custom_tick_get(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (ts.tv_sec * 1000) + (ts.tv_nsec / 1000000);
}

static void post_gui_popup(const char *message, void *user_data) {
	(void)user_data;
	gui_notify_popup(message);
}

#ifdef HOST_BUILD
static lv_display_t *host_display;

// The keyboard stands in for the buttons on the case.
//
// On the R3 Pro II and TempoTec V1 the two skip keys arrive from the kernel
// swapped -- NEXTSONG is the physical previous button and PREVIOUSSONG the
// physical next one (see keymap_button_for_code). On the R1, whose one skip key
// sends NEXTSONG, B is that key and M stands for a previous key the R1 does not
// have.
static const struct {
	SDL_Keycode key;
	int code;
} HOST_BUTTONS[] = {
	{SDLK_p, KEY_POWER},		{SDLK_u, KEY_VOLUMEUP},		{SDLK_i, KEY_VOLUMEDOWN},
	{SDLK_b, KEY_NEXTSONG},		{SDLK_n, KEY_PLAYPAUSE},	{SDLK_m, KEY_PREVIOUSSONG},
};

static int host_key_watch(void *userdata, SDL_Event *event) {
	(void)userdata;
	if (event->type != SDL_KEYDOWN && event->type != SDL_KEYUP) {
		return 1;
	}
	if (event->key.repeat) {
		return 1;
	}
	for (size_t i = 0; i < sizeof(HOST_BUTTONS) / sizeof(HOST_BUTTONS[0]); i++) {
		if (HOST_BUTTONS[i].key == event->key.keysym.sym) {
			input_host_button(HOST_BUTTONS[i].code, event->type == SDL_KEYDOWN);
			break;
		}
	}
	return 1;
}

static lv_display_t *init_host_display(void) {
	int width = 0, height = 0;
	panel_size(&width, &height, 0, 0); // the window is made from it: nothing to ask

	lv_display_t *disp = lv_sdl_window_create(width, height);
	if (!disp) {
		fprintf(stderr, "Error: Failed to create SDL2 window\n");
		return NULL;
	}

	// Non-resizeable, which also makes tiling window managers float it.
	lv_sdl_window_set_resizeable(disp, false);

	// Flushing the backbuffers once here avoids the initial viewport shift.
	SDL_Renderer *renderer = (SDL_Renderer *)lv_sdl_window_get_renderer(disp);
	if (renderer) {
		SDL_RenderClear(renderer);	 // Clear backbuffer state
		SDL_RenderPresent(renderer); // Flush context out to Wayland surface
		SDL_Delay(50);				 // Brief pause to allow the compositor coordinates to settle
	}

	lv_indev_t *mouse = lv_sdl_mouse_create();
	if (mouse) {
		lv_indev_set_display(mouse, disp);
		tune_pointer(mouse);
	}

	host_display = disp;

	lv_indev_t *kbd = lv_sdl_keyboard_create();
	if (kbd) {
		lv_indev_set_display(kbd, disp);
	}

	SDL_AddEventWatch(host_key_watch, NULL);
	fprintf(stderr, "input: keyboard buttons -- p power, u vol+, i vol-, b prev, n play/pause, m next\n");

	return disp;
}

// No panel to re-arm on the host: the SDL window never blanks.
void display_wake_begin(lv_display_t *disp) { (void)disp; }
void display_wake_end(lv_display_t *disp) { (void)disp; }
bool display_wait_vsync(int frames) {
	(void)frames;
	return false;
}

// The folder that stands in for the memory card: MORPTHIS_SD_ROOT, else the
// documents folder named by XDG, else ~/Documents or ~/Documenti.
static void host_card_root(char *out, size_t size) {
	const char *forced = getenv("MORPTHIS_SD_ROOT");
	if (forced && forced[0]) {
		snprintf(out, size, "%s", forced);
		return;
	}

	const char *home = getenv("HOME");
	if (!home || !home[0]) {
		home = ".";
	}

	char conf[1024];
	snprintf(conf, sizeof(conf), "%s/.config/user-dirs.dirs", home);
	FILE *f = fopen(conf, "r");
	if (f) {
		char line[1024];
		while (fgets(line, sizeof(line), f)) {
			const char *eq = strchr(line, '=');
			if (!eq || strncmp(line, "XDG_DOCUMENTS_DIR", 17) != 0) {
				continue;
			}
			char value[1024];
			snprintf(value, sizeof(value), "%s", eq + 1);
			value[strcspn(value, "\r\n")] = '\0';

			char *v = value;
			size_t len = strlen(v);
			if (len >= 2 && v[0] == '"' && v[len - 1] == '"') {
				v[len - 1] = '\0';
				v++;
			}
			if (strncmp(v, "$HOME", 5) == 0) {
				snprintf(out, size, "%s%s", home, v + 5);
			} else {
				snprintf(out, size, "%s", v);
			}
			fclose(f);
			if (out[0]) {
				return;
			}
			f = NULL;
			break;
		}
		if (f) {
			fclose(f);
		}
	}

	snprintf(out, size, "%s/Documents", home);
	if (access(out, F_OK) == 0) {
		return;
	}
	char italian[1024];
	snprintf(italian, sizeof(italian), "%s/Documenti", home);
	if (access(italian, F_OK) == 0) {
		snprintf(out, size, "%s", italian);
	}
}

// The simulator draws through SDL, which owns its own texture: there is no
// framebuffer page to rotate into. The setting is still remembered so the
// switch behaves the same way, it just has nothing to turn upside down.
static bool host_rotated;
bool display_rotation_supported(void) { return false; }
bool display_get_rotated(void) { return host_rotated; }
void display_set_rotated(bool rotated) { host_rotated = rotated; }

// The touch panel on the simulator is the mouse inside the SDL window: there
// is no evdev node to hand over.
const char *panel_touch_device(void) { return NULL; }

// There is no framebuffer to read on the simulator, but the SDL renderer can
// be read back. The rest of the path is identical (same copy, same flash, same
// PNG writer); only the source of the pixels differs.
uint16_t *display_capture_frame(int *out_w, int *out_h) {
	SDL_Renderer *renderer = host_display ? (SDL_Renderer *)lv_sdl_window_get_renderer(host_display) : NULL;
	if (!renderer) {
		return NULL;
	}

	int w = 0, h = 0;
	if (SDL_GetRendererOutputSize(renderer, &w, &h) != 0 || w <= 0 || h <= 0) {
		return NULL;
	}

	// A single reused block, the same rule as the framebuffer version below,
	// so callers behave identically in both builds.
	static uint16_t *copy;
	static size_t copy_size;
	size_t want = (size_t)w * (size_t)h * sizeof(uint16_t);
	if (!copy || copy_size != want) {
		free(copy);
		copy = malloc(want);
		copy_size = copy ? want : 0;
	}
	if (!copy) {
		return NULL;
	}
	if (SDL_RenderReadPixels(renderer, NULL, SDL_PIXELFORMAT_RGB565, copy, w * (int)sizeof(uint16_t)) != 0) {
		fprintf(stderr, "fb: SDL_RenderReadPixels: %s\n", SDL_GetError());
		return NULL;
	}

	if (out_w) {
		*out_w = w;
	}
	if (out_h) {
		*out_h = h;
	}
	return copy;
}

// There is no framebuffer to hand anything to on the simulator.
uint32_t fb_flush_us_take(void) { return 0; }

#else
// ---------------------------------------------------------------------------
// Page-flipped framebuffer, presented from a thread of its own.
//
// jzfb latches FBIOPAN_DISPLAY on vsync, but the call itself waits for the
// panel: 16.8 ms measured on this device, against a 16.7 ms panel interval.
// A flush that waited for that flip gave the touch panel 16.8 ms to collect
// reports; lv_evdev drains the queue and exposes only the latest point, so a
// slow drag arrived in lumps.  It also made the draw loop miss vblanks, and
// the wait landed after the drawing where nothing could pay for it.
//
// The presenter thread hides the wait, but hiding it is not enough if the
// drawing thread still waits for the previous flip before it may write the
// other framebuffer page.  So a frame is snapshotted into one of two
// full-page staging buffers and handed over; the flush returns immediately.
// The presenter is the only one that touches the framebuffer pages, copies
// the staging buffer into the page the panel is not scanning, and flips to it.
// The flip is queued -- no wait for the panel is made here -- so the presenter
// keeps draining the staging pool at the rate the drawing thread fills it.
//
// This is the third buffer that made triple buffering possible here: fb0 has
// room for exactly two scan-out pages, but the staging buffers are ordinary
// RAM and never scanned by the panel. Three of them let the drawing thread run
// through a burst -- a slow label rebind, a cover arriving -- while the
// presenter waits on vsync; input keeps being read at its own 8 ms pace
// instead of once per panel interval.
//
// The copy is affordable: a whole 153600 byte page takes 348 us here, and the
// snapshot is still only the damaged rectangle.
//
// A framebuffer that cannot give two pages, or a thread that will not start,
// falls back to LVGL's plain driver, which draws straight into the visible
// page and tears.
// ---------------------------------------------------------------------------

static int fb_fd = -1;
static uint8_t *fb_mem;
static size_t fb_page_size;
static struct fb_var_screeninfo fb_var;

static lv_display_t *fb_display; // the page-flipping display, NULL on the fallback
static lv_indev_t *fb_touch;	 // so the calibration can be flipped with the screen
static bool fb_rotated;
static uint8_t *draw_page; // the RAM page LVGL draws into

// What this frame touched, and what each framebuffer page has not been given
// yet (a bounding box each -- cheap, and a frame's damage is one region in
// practice). Empty is x1 > x2.
static lv_area_t frame_dirty;
static lv_area_t page_owed[2];

// The software staging pages. A frame is copied into one of these on the
// drawing thread; the presenter copies it into a framebuffer page and flips.
// `target` is the page this frame belongs on, decided while it is published so
// the page-owed bookkeeping stays in the same order as the flips. The stage is
// claimed and filled under fb_lock, so the presenter can never read a
// half-written one.
enum { FB_STAGE_FREE, FB_STAGE_READY, FB_STAGE_PRESENTING };
typedef struct {
	uint8_t *buf;
	lv_area_t rect;
	int target;
	int state;
	uint32_t seq; // publication order: the presenter must flip in this order
} fb_stage_t;

#define FB_STAGE_COUNT 3 // three software buffers plus the two scan-out pages
static fb_stage_t fb_stages[FB_STAGE_COUNT];
static uint32_t fb_stage_seq;

// The page the panel is scanning. The presenter keeps it; everything else only
// reads it under fb_lock.
static int fb_shown;
// The page the next published frame belongs on. Frames are presented in the
// order they are published, so this simply alternates; fb_shown is the truth
// for what is on the glass now.
static int fb_next_target = 1;
// Set after a refused flip or a mode change: the next frame is copied whole
// and the page-owed bookkeeping starts again from nothing.
static bool fb_resync;
// True when no stage is presenting and no flip is in flight.
static bool fb_presenter_idle = true;

static pthread_t fb_presenter;
static bool fb_presenter_started;
static pthread_mutex_t fb_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t fb_work = PTHREAD_COND_INITIALIZER;	   // presenter: a stage is ready
static pthread_cond_t fb_stage_free = PTHREAD_COND_INITIALIZER; // drawing: a stage is free
static pthread_cond_t fb_flip_done = PTHREAD_COND_INITIALIZER;  // idle waiters

// Whether the driver's synchronous pan is in use.  soc_fb offers the choice
// through its pan_display_sync parameter.  The player asks for the queued mode
// (0, the default) and the presenter does not add its own wait: that wait was
// measured to make the interface stutter, because it caps the presenter at one
// flip per panel interval and empties the staging pool.  [display] pan_sync = 1
// asks the driver to wait inside FBIOPAN_DISPLAY instead.
static bool fb_pan_waits;

// One integer out of sysfs. `fallback` when the file is absent or unreadable,
// which is also the answer on kernels that do not have the module at all.
static int read_sysfs_int(const char *path, int fallback) {
	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		return fallback;
	}
	char buf[32] = {0};
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0) {
		return fallback;
	}
	return atoi(buf);
}

static void area_clear(lv_area_t *a) {
	a->x1 = 1;
	a->y1 = 1;
	a->x2 = 0;
	a->y2 = 0;
}

static bool area_is_empty(const lv_area_t *a) { return a->x1 > a->x2 || a->y1 > a->y2; }

static void area_merge(lv_area_t *into, const lv_area_t *add) {
	if (area_is_empty(add)) {
		return;
	}
	if (area_is_empty(into)) {
		*into = *add;
		return;
	}
	if (add->x1 < into->x1) {
		into->x1 = add->x1;
	}
	if (add->y1 < into->y1) {
		into->y1 = add->y1;
	}
	if (add->x2 > into->x2) {
		into->x2 = add->x2;
	}
	if (add->y2 > into->y2) {
		into->y2 = add->y2;
	}
}

static void area_set_full(lv_area_t *a) {
	a->x1 = 0;
	a->y1 = 0;
	a->x2 = (int32_t)fb_var.xres - 1;
	a->y2 = (int32_t)fb_var.yres - 1;
}

// Microseconds the current pass has spent handing this frame to the presenter:
// waiting for a free staging page and copying the damaged rectangle into it.
// The vsync wait is not here anymore -- it belongs to the presenter thread.
//
// Reported beside a slow pass, because drawing a frame and handing it over lead
// to completely different fixes, and only one of them is inside the player.
static uint64_t fb_flush_us_total;

static uint64_t now_us(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

// Takes the total for the pass just finished, and starts the next at zero.
uint32_t fb_flush_us_take(void) {
	uint32_t value = (uint32_t)fb_flush_us_total;
	fb_flush_us_total = 0;
	return value;
}

// Two pixels of a row, read and written as one word. `memcpy` rather than a
// cast, because a run of pixels does not begin on a word boundary in general and
// the compiler is free to assume that a uint32_t pointer does.
static inline uint32_t load_pair(const uint16_t *p) {
	uint32_t v;
	memcpy(&v, p, sizeof(v));
	return v;
}

static inline void store_pair(uint16_t *p, uint32_t v) { memcpy(p, &v, sizeof(v)); }

// Copies one dirty rectangle from the RAM page into `dst` (a whole framebuffer
// page), turned through 180 degrees when the screen is rotated: the pixel at
// (x, y) lands at (W-1-x, H-1-y). Upright it is a row copy.
//
// The rotated case is the one piece of the player that runs over every pixel it
// shows, on every frame, so it is written a word at a time: two pixels are read
// together, their halves swapped, and written together. That is half the loads
// and half the stores of the obvious loop, and the loop itself is half as long,
// which is what decides how much of the frame budget a sliding page has left for
// the page itself.
static void blit_page(uint16_t *dst, const uint16_t *src, const lv_area_t *area, int32_t width, int32_t height,
					  bool rotated) {
	int32_t x1 = area->x1 < 0 ? 0 : area->x1;
	int32_t y1 = area->y1 < 0 ? 0 : area->y1;
	int32_t x2 = area->x2 >= width ? width - 1 : area->x2;
	int32_t y2 = area->y2 >= height ? height - 1 : area->y2;
	if (x1 > x2 || y1 > y2) {
		return;
	}

	int32_t run = x2 - x1 + 1;

	if (!rotated) {
		for (int32_t y = y1; y <= y2; y++) {
			memcpy(dst + (size_t)y * width + x1, src + (size_t)y * width + x1, (size_t)run * sizeof(uint16_t));
		}
		return;
	}

	// The source run x1..x2 lands, reversed, at dest_x .. dest_x + run - 1.
	int32_t dest_x = width - 1 - x2;

	for (int32_t y = y1; y <= y2; y++) {
		const uint16_t *src_row = src + (size_t)y * width + x1;
		uint16_t *dst_row = dst + (size_t)(height - 1 - y) * width + dest_x;

		int32_t i = 0;
		for (; i + 1 < run; i += 2) {
			uint32_t pair = load_pair(src_row + i);
			// The first pixel of the pair belongs after the second once the row
			// is turned, so the halves trade places on the way through.
			store_pair(dst_row + (run - 2 - i), (pair >> 16) | (pair << 16));
		}
		if (i < run) {
			// Odd run: the last source pixel is the first of the destination.
			dst_row[0] = src_row[i];
		}
	}
}

// Waits until the presenter has no flip in flight and no stage is waiting.
// Frames that were ready but not yet on the glass are dropped: every caller
// is about to change the mode or the geometry and repaint everything anyway,
// and a queued frame belongs to the old geometry.
static void fb_wait_presenter_idle(void) {
	if (!fb_presenter_started) {
		return;
	}
	pthread_mutex_lock(&fb_lock);
	for (int i = 0; i < FB_STAGE_COUNT; i++) {
		if (fb_stages[i].state == FB_STAGE_READY) {
			fb_stages[i].state = FB_STAGE_FREE;
		}
	}
	pthread_cond_broadcast(&fb_stage_free);
	while (!fb_presenter_idle) {
		pthread_cond_wait(&fb_flip_done, &fb_lock);
	}
	pthread_mutex_unlock(&fb_lock);
}

// Makes a published frame impossible to reuse without starting the page
// bookkeeping again. Both framebuffer pages are marked as owing a full frame,
// so the next one is copied whole whichever page it lands on.
static void fb_resync_locked(void) {
	fb_resync = true;
	fb_next_target = fb_shown ? 0 : 1;
	area_set_full(&page_owed[0]);
	area_set_full(&page_owed[1]);
	// A queued frame belongs to the geometry or page order that just failed.
	for (int i = 0; i < FB_STAGE_COUNT; i++) {
		if (fb_stages[i].state == FB_STAGE_READY) {
			fb_stages[i].state = FB_STAGE_FREE;
		}
	}
	pthread_cond_broadcast(&fb_stage_free);
}

// Runs the page flip, and waits for it, while the drawing thread carries on.
// Nothing here touches LVGL: it takes a prepared staging page, copies it into
// the framebuffer page the panel is not scanning, and points the panel at it.
// The copy happens before FBIOPAN_DISPLAY, so the panel is never shown a
// half-updated page.
static void *fb_present_thread(void *arg) {
	(void)arg;
	for (;;) {
		pthread_mutex_lock(&fb_lock);

		int slot = -1;
		while (slot < 0) {
			// Oldest first. A slot can be refilled while an older frame waits in
			// the other one, so slot order is not publication order.
			for (int i = 0; i < FB_STAGE_COUNT; i++) {
				if (fb_stages[i].state != FB_STAGE_READY) {
					continue;
				}
				if (slot < 0 || (int32_t)(fb_stages[i].seq - fb_stages[slot].seq) < 0) {
					slot = i;
				}
			}
			if (slot < 0) {
				pthread_cond_wait(&fb_work, &fb_lock);
			}
		}

		fb_stage_t *stage = &fb_stages[slot];
		int target = stage->target;
		lv_area_t redraw = stage->rect;

		// A refused flip can leave the alternation pointing at the page the
		// panel is still scanning. Never write that one; drop the frame and
		// make the next publication rebuild both pages.
		if (fb_resync || target == fb_shown) {
			stage->state = FB_STAGE_FREE;
			fb_resync_locked();
			fb_presenter_idle = true;
			pthread_cond_broadcast(&fb_stage_free);
			pthread_cond_broadcast(&fb_flip_done);
			pthread_mutex_unlock(&fb_lock);
			continue;
		}

		stage->state = FB_STAGE_PRESENTING;
		fb_presenter_idle = false;
		pthread_mutex_unlock(&fb_lock);

		if (!area_is_empty(&redraw)) {
			blit_page((uint16_t *)(fb_mem + (size_t)target * fb_page_size), (const uint16_t *)stage->buf, &redraw,
					  (int32_t)fb_var.xres, (int32_t)fb_var.yres, fb_rotated);
		}

		// A wake re-arm sets FB_ACTIVATE_FORCE in the shared var; a normal flip
		// must not carry it. FB_ACTIVATE_NOW is zero.
		fb_var.activate = FB_ACTIVATE_NOW;
		fb_var.yoffset = (uint32_t)target * fb_var.yres;
		uint64_t started = now_us();
		int flipped = ioctl(fb_fd, FBIOPAN_DISPLAY, &fb_var);
		// With the driver's synchronous pan off, nothing here waits.  The panel
		// latches the queued page at its own frame boundary, and the drawing
		// thread is paced by the display refresh, so the next page is written on
		// the far side of that boundary.  Waiting here -- with FBIO_WAITFORVSYNC
		// or a sleep -- was the regression: it put the presenter back on one flip
		// per panel interval, the three staging pages filled, and the drawing
		// thread stopped at fb_stage_publish() exactly as it did with the
		// synchronous pan.
		uint64_t took = now_us() - started;
		// Said twice: the first flip can be the slow one (the panel has just
		// been mode-set), and the thirty-first says what it settled at. This is
		// the cost the presenter exists to hide.
		static uint32_t seen;
		seen++;
		if (seen == 1 || seen == 31) {
			printf("fb: page flip #%u took %llu us\n", seen, (unsigned long long)took);
		}
		if (flipped < 0) {
			// One warning, not one per frame.
			static bool warned;
			if (!warned) {
				perror("fb: FBIOPAN_DISPLAY");
				warned = true;
			}
		}

		pthread_mutex_lock(&fb_lock);
		if (flipped == 0) {
			fb_shown = target; // a refused flip leaves the panel where it was
			presented_frames++;
		} else {
			fb_resync_locked();
		}
		stage->state = FB_STAGE_FREE;
		fb_presenter_idle = true;
		pthread_cond_broadcast(&fb_stage_free);
		pthread_cond_broadcast(&fb_flip_done);
		pthread_mutex_unlock(&fb_lock);
	}
	return NULL;
}

// Snapshots the finished frame into a free staging buffer and hands it to the
// presenter. The copy is made while fb_lock is held, but it is a damaged
// rectangle (348 us for a whole page), and the presenter never waits on it for
// longer than that. Nothing here waits for vsync.
static void fb_stage_publish(const uint8_t *px) {
	uint64_t wait_started = now_us();
	pthread_mutex_lock(&fb_lock);

	int slot = -1;
	while (slot < 0) {
		for (int i = 0; i < FB_STAGE_COUNT; i++) {
			if (fb_stages[i].state == FB_STAGE_FREE) {
				slot = i;
				break;
			}
		}
		if (slot >= 0) {
			break;
		}

		// Both stages are still owed to the panel. Waiting is the correct
		// backpressure -- but never forever, in case the presenter or the
		// driver has died. On a timeout this frame is dropped into the next
		// one's damage instead of stalling the interface.
		struct timespec deadline;
		clock_gettime(CLOCK_REALTIME, &deadline);
		deadline.tv_nsec += 50 * 1000 * 1000;
		if (deadline.tv_nsec >= 1000000000) {
			deadline.tv_sec++;
			deadline.tv_nsec -= 1000000000;
		}
		if (pthread_cond_timedwait(&fb_stage_free, &fb_lock, &deadline) == ETIMEDOUT) {
			break;
		}
	}

	if (slot < 0) {
		area_merge(&page_owed[0], &frame_dirty);
		area_merge(&page_owed[1], &frame_dirty);
		pthread_mutex_unlock(&fb_lock);
		if (debug_enabled()) {
			DEBUG_ERR("fb: no staging page for %llu us, frame dropped\n", (unsigned long long)(now_us() - wait_started));
		}
		return;
	}

	int target;
	lv_area_t redraw;
	if (fb_resync) {
		target = fb_shown ? 0 : 1;
		area_set_full(&redraw);
		fb_resync = false;
		fb_next_target = target ? 0 : 1;
		// The other page has not seen this geometry either.
		area_set_full(&page_owed[target ? 0 : 1]);
	} else {
		target = fb_next_target;
		// While an earlier frame is still queued its flip will change fb_shown,
		// so target may legitimately equal the page on the glass now. Only with
		// nothing in flight would that be a real disagreement.
		bool in_flight = false;
		for (int i = 0; i < FB_STAGE_COUNT; i++) {
			if (fb_stages[i].state == FB_STAGE_READY || fb_stages[i].state == FB_STAGE_PRESENTING) {
				in_flight = true;
				break;
			}
		}
		if (target == fb_shown && !in_flight) {
			fb_resync_locked();
			target = fb_shown ? 0 : 1;
			area_set_full(&redraw);
			fb_resync = false;
			fb_next_target = target ? 0 : 1;
			area_set_full(&page_owed[target ? 0 : 1]);
		} else {
			redraw = page_owed[target];
			area_merge(&redraw, &frame_dirty);
			fb_next_target = target ? 0 : 1;
		}
	}

	fb_stage_t *stage = &fb_stages[slot];
	if (!area_is_empty(&redraw)) {
		blit_page((uint16_t *)stage->buf, (const uint16_t *)px, &redraw, (int32_t)fb_var.xres, (int32_t)fb_var.yres,
				  false);
	}
	stage->rect = redraw;
	stage->target = target;
	stage->seq = ++fb_stage_seq;
	stage->state = FB_STAGE_READY;

	area_clear(&page_owed[target]);
	area_merge(&page_owed[target ? 0 : 1], &frame_dirty);
	pthread_cond_signal(&fb_work);
	pthread_mutex_unlock(&fb_lock);

	// A wait here is the only place the drawing thread can still be held up by
	// panel timing. It should be sub-millisecond; anything longer means the
	// presenter is behind and the drag diagnostic will show fewer flips.
	uint64_t waited = now_us() - wait_started;
	if (waited > 3000 && debug_enabled()) {
		DEBUG_ERR("fb: stage wait %llu us\n", (unsigned long long)waited);
	}
}

// The panel scans a frame every 16.67 ms (60 Hz), and the frames have to be
// produced at exactly that average or the difference shows as a regular hitch
// -- a frame the panel shows twice -- however fast each one is drawn.
//
// LVGL's own period cannot hold that average. A timer is due when
// `lv_tick_get() - last_run >= period`, and last_run is stamped with the tick
// at which the timer actually ran, not the one at which it was due: every
// frame that starts late (the poll() wake-up, a millisecond tick, another
// timer in the same pass) moves every later frame by the same amount. A fixed
// 17/17/16 ms cycle therefore averaged 16.67 ms plus the mean lateness, about
// 57-58 frames a second against the panel's 60, and a scroll repeated a frame
// several times a second.
//
// So the frames follow an absolute schedule instead: the next one is due one
// panel interval after the previous one was DUE, and the period handed to the
// timer is whatever reaches that moment from this frame's last_run. Lateness
// is absorbed by the next period instead of being carried forward. After a
// pause in drawing (nothing to refresh) or a pass that ran long, the schedule
// restarts from now rather than trying to catch up with frames that were
// never going to be shown.
#define DISPLAY_FRAME_US 16667u

static void display_pace_refresh(lv_display_t *disp, bool advance) {
	static uint64_t next_due_us; // when the next frame is due, on now_us()'s clock

	lv_timer_t *timer = lv_display_get_refr_timer(disp);
	if (!timer) {
		return;
	}
	if (!advance) {
		next_due_us = 0;
		lv_timer_set_period(timer, DISPLAY_FRAME_US / 1000u);
		return;
	}

	uint64_t now = now_us();
	if (next_due_us == 0 || now >= next_due_us + DISPLAY_FRAME_US) {
		next_due_us = now + DISPLAY_FRAME_US; // a new run of frames
	} else {
		next_due_us += DISPLAY_FRAME_US;
	}

	// The tick at which the next frame is due, rounded up so it is never
	// early, against the tick this frame was stamped with.
	uint32_t tick_now = lv_tick_get();
	uint32_t ahead_ms = next_due_us > now ? (uint32_t)((next_due_us - now + 999u) / 1000u) : 0;
	int32_t period = (int32_t)(tick_now + ahead_ms - timer->last_run);
	if (period < 1) {
		period = 1;
	} else if (period > 2 * (int32_t)(DISPLAY_FRAME_US / 1000u)) {
		period = 2 * (int32_t)(DISPLAY_FRAME_US / 1000u);
	}
	lv_timer_set_period(timer, (uint32_t)period);
}

// The queued-flip path: one frame, copied straight into the page the panel is
// not showing and panned in the flush itself.  There is no staging page and no
// presenter thread: with the driver's synchronous pan off, FBIOPAN_DISPLAY
// returns as soon as the address is taken, so the copy the flush would have
// made into a stage can be made into the framebuffer page instead.  The panel
// latches the queued page at its own boundary, and the next flush is one
// display refresh later, on the far side of it.
static void fb_present_direct(const uint8_t *px) {
	uint64_t started = now_us();
	pthread_mutex_lock(&fb_lock);

	int target = fb_shown ? 0 : 1;
	lv_area_t redraw;
	if (fb_resync) {
		area_set_full(&redraw);
		// The other page has not seen this geometry either.
		area_set_full(&page_owed[target ? 0 : 1]);
		fb_resync = false;
	} else {
		redraw = page_owed[target];
		area_merge(&redraw, &frame_dirty);
	}

	if (!area_is_empty(&redraw)) {
		blit_page((uint16_t *)(fb_mem + (size_t)target * fb_page_size), (const uint16_t *)px, &redraw,
				  (int32_t)fb_var.xres, (int32_t)fb_var.yres, fb_rotated);
	}

	fb_var.activate = FB_ACTIVATE_NOW;
	fb_var.yoffset = (uint32_t)target * fb_var.yres;
	int flipped = ioctl(fb_fd, FBIOPAN_DISPLAY, &fb_var);
	if (flipped == 0) {
		fb_shown = target;
		presented_frames++;
		area_clear(&page_owed[target]);
		area_merge(&page_owed[target ? 0 : 1], &frame_dirty);
	} else {
		static bool warned;
		if (!warned) {
			perror("fb: FBIOPAN_DISPLAY");
			warned = true;
		}
		fb_resync_locked();
	}

	static uint32_t seen;
	seen++;
	if (seen == 1 || seen == 31) {
		printf("fb: direct flip #%u took %llu us\n", seen, (unsigned long long)(now_us() - started));
	}

	pthread_mutex_unlock(&fb_lock);
}

// The last area of a frame.  The drawing is already in the RAM page; this
// presents it and returns.  Queued mode copies the damaged rectangle straight
// into the back framebuffer page and pans there; synchronous mode snapshots it
// for the presenter thread.  Neither waits for the panel on the drawing thread.
static void fb_pan_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px) {
	uint64_t flush_started = now_us();

	area_merge(&frame_dirty, area);
	if (!lv_display_flush_is_last(disp)) {
		fb_flush_us_total += now_us() - flush_started;
		lv_display_flush_ready(disp);
		return;
	}

	if (!fb_pan_waits) {
		fb_present_direct(px);
	} else if (fb_presenter_started) {
		fb_stage_publish(px);
	} else {
		// No presenter: whichever page is written next has to carry this frame.
		area_merge(&page_owed[0], &frame_dirty);
		area_merge(&page_owed[1], &frame_dirty);
	}
	area_clear(&frame_dirty);

	fb_flush_us_total += now_us() - flush_started;
	lv_display_flush_ready(disp);

	// How far apart two presented frames were. This is the number that says
	// whether a stutter is a slow pass or a frame the panel skipped: a slow
	// pass shows in pass_max, a skipped frame here while pass_max stays small.
	if (drag_stats.active) {
		uint64_t now = now_us();
		if (drag_stats.last_frame_us) {
			uint32_t gap = (uint32_t)(now - drag_stats.last_frame_us);
			drag_stats.frame_gap_sum_us += gap;
			if (gap > drag_stats.frame_gap_max_us) {
				drag_stats.frame_gap_max_us = gap;
			}
			if (gap > 25000) {
				drag_stats.late_frames++;
			}
		}
		drag_stats.last_frame_us = now;
	}

	// See display_pace_refresh(): the next refresh is due one panel interval
	// after this one was, whenever this one actually ran.
	display_pace_refresh(disp, true);
}

static lv_display_t *try_panned_display(void) {
	fb_fd = open("/dev/fb0", O_RDWR);
	if (fb_fd < 0) {
		perror("fb: /dev/fb0");
		return NULL;
	}

	struct fb_fix_screeninfo fix;
	if (ioctl(fb_fd, FBIOGET_VSCREENINFO, &fb_var) < 0 || ioctl(fb_fd, FBIOGET_FSCREENINFO, &fix) < 0) {
		perror("fb: cannot read the screen info");
		close(fb_fd);
		fb_fd = -1;
		return NULL;
	}

	// Said out loud before anything is decided from it. The panel is the one
	// thing about this device the player cannot work out for itself, it is what
	// the whole interface is then laid out against, and it is the first thing
	// anyone needs when the interface does not appear.
	printf("fb: %ux%u (virtual %ux%u), %u bpp, stride %u, %u bytes of memory, driver %.16s\n", fb_var.xres, fb_var.yres,
		   fb_var.xres_virtual, fb_var.yres_virtual, fb_var.bits_per_pixel, fix.line_length, fix.smem_len, fix.id);

	// LVGL renders with a stride of xres * bytespp; a padded framebuffer line
	// would shear the picture, so refuse and fall back.
	uint32_t bytespp = fb_var.bits_per_pixel / 8;
	if (bytespp != 2 || fix.line_length != fb_var.xres * bytespp) {
		printf("fb: not 16 bits with a tight stride, so no page flipping\n");
		close(fb_fd);
		fb_fd = -1;
		return NULL;
	}

	// Two pages, and exactly two: one is scanned by the panel while the other
	// is written, and this framebuffer has room for that much and no more
	// (307200 bytes at 240x320, 16 bpp). Ask for it and check what the driver
	// took -- it may clamp yres_virtual, and flipping to a page that was never
	// granted fails with the panel left where it was.
	fb_var.yres_virtual = fb_var.yres * 2;
	fb_var.xres_virtual = fb_var.xres;
	fb_var.yoffset = 0;
	fb_var.activate = FB_ACTIVATE_NOW;
	if (ioctl(fb_fd, FBIOPUT_VSCREENINFO, &fb_var) < 0) {
		printf("fb: fb0 refused a two-page virtual screen, so no page flipping\n");
		close(fb_fd);
		fb_fd = -1;
		return NULL;
	}
	ioctl(fb_fd, FBIOGET_VSCREENINFO, &fb_var);
	ioctl(fb_fd, FBIOGET_FSCREENINFO, &fix); // smem_len may have been updated

	fb_page_size = (size_t)fix.line_length * fb_var.yres;
	if (fb_page_size == 0 || (size_t)fix.smem_len < fb_page_size * 2 ||
	   fb_var.yres_virtual < fb_var.yres * 2) {
		printf("fb: fb0 gave %u bytes and a %ux%u virtual screen, not the two pages page flipping needs\n",
			   fix.smem_len, fb_var.xres, fb_var.yres_virtual);
		close(fb_fd);
		fb_fd = -1;
		return NULL;
	}

	if (fix.line_length != fb_var.xres * bytespp) {
		printf("fb: page setup changed the stride, so no page flipping\n");
		close(fb_fd);
		fb_fd = -1;
		return NULL;
	}

	const size_t pages_size = fb_page_size * 2;
	fb_mem = mmap(NULL, pages_size, PROT_READ | PROT_WRITE, MAP_SHARED, fb_fd, 0);
	if (fb_mem == MAP_FAILED) {
		close(fb_fd);
		fb_fd = -1;
		return NULL;
	}

	// The page LVGL draws into. It never changes, so direct mode's incremental
	// drawing is safe: the page always holds the whole current frame, and the
	// framebuffer pages only ever receive copies of it.
	draw_page = malloc(fb_page_size);
	if (!draw_page) {
		fprintf(stderr, "fb: no memory for the draw page (%zu bytes)\n", fb_page_size);
		munmap(fb_mem, pages_size);
		fb_mem = NULL;
		close(fb_fd);
		fb_fd = -1;
		return NULL;
	}
	memset(draw_page, 0, fb_page_size);

	// The panel latches a queued pan at the next frame boundary; the queueing
	// mode is what makes the direct flush below possible.  The module parameter
	// is global, so the player sets it to match the config on every start rather
	// than leaving whatever the last process or the boot default put there.
	// [display] pan_sync = 1 asks for the driver's synchronous call back, which
	// blocks for a panel interval and needs the staging pages and presenter.
	const char *sync_path = "/sys/module/soc_fb/parameters/pan_display_sync";
	int want_sync = config_get_int("display", "pan_sync", 0) != 0;
	int sync_fd = open(sync_path, O_WRONLY);
	if (sync_fd >= 0) {
		char sync[4];
		int len = snprintf(sync, sizeof(sync), "%d\n", want_sync ? 1 : 0);
		if (len > 0 && write(sync_fd, sync, (size_t)len) < 0) {
			perror("fb: pan_display_sync");
		}
		close(sync_fd);
	}
	// If the parameter cannot be read at all, assume the driver waits: the
	// presenter path is the one that works with either behaviour, and queued
	// paging without the module is not something to guess at.
	fb_pan_waits = read_sysfs_int(sync_path, 1) != 0;

	// Staging pages exist only for the synchronous mode: there the presenter
	// waits for the panel, and the drawing thread needs somewhere to put the
	// next frame meanwhile.  Queued mode copies straight into the back page in
	// the flush and needs none of them.
	bool stages_ok = true;
	if (fb_pan_waits) {
		for (int i = 0; i < FB_STAGE_COUNT; i++) {
			fb_stages[i].buf = malloc(fb_page_size);
			fb_stages[i].state = FB_STAGE_FREE;
			area_clear(&fb_stages[i].rect);
			if (!fb_stages[i].buf) {
				stages_ok = false;
				break;
			}
		}
	}
	if (!stages_ok) {
		fprintf(stderr, "fb: no memory for the %d staging pages (%zu bytes each)\n", FB_STAGE_COUNT, fb_page_size);
		for (int i = 0; i < FB_STAGE_COUNT; i++) {
			free(fb_stages[i].buf);
			fb_stages[i].buf = NULL;
		}
		free(draw_page);
		draw_page = NULL;
		munmap(fb_mem, pages_size);
		fb_mem = NULL;
		close(fb_fd);
		fb_fd = -1;
		return NULL;
	}

	lv_display_t *disp = lv_display_create((int32_t)fb_var.xres, (int32_t)fb_var.yres);
	if (!disp) {
		for (int i = 0; i < FB_STAGE_COUNT; i++) {
			free(fb_stages[i].buf);
			fb_stages[i].buf = NULL;
		}
		free(draw_page);
		draw_page = NULL;
		munmap(fb_mem, pages_size);
		fb_mem = NULL;
		close(fb_fd);
		fb_fd = -1;
		return NULL;
	}

	// Both pages are stale until each has been given a frame.
	fb_shown = 0;
	fb_next_target = 1;
	fb_resync = true;
	fb_presenter_idle = true;
	area_clear(&frame_dirty);
	area_set_full(&page_owed[0]);
	area_set_full(&page_owed[1]);

	lv_display_set_color_format(disp, LV_COLOR_FORMAT_RGB565);
	lv_display_set_buffers(disp, draw_page, NULL, (uint32_t)fb_page_size, LV_DISPLAY_RENDER_MODE_DIRECT);
	lv_display_set_flush_cb(disp, fb_pan_flush_cb);
	fb_display = disp;
	display_pace_refresh(disp, false);

	// The synchronous mode needs a thread to carry the panel wait; queued mode
	// presents from the flush itself, see fb_present_direct().

	if (fb_pan_waits) {
		if (pthread_create(&fb_presenter, NULL, fb_present_thread, NULL) != 0) {
			fprintf(stderr, "fb: no presenter thread, so no page flipping\n");
			lv_display_delete(disp);
			fb_display = NULL;
			for (int i = 0; i < FB_STAGE_COUNT; i++) {
				free(fb_stages[i].buf);
				fb_stages[i].buf = NULL;
			}
			free(draw_page);
			draw_page = NULL;
			munmap(fb_mem, pages_size);
			fb_mem = NULL;
			close(fb_fd);
			fb_fd = -1;
			return NULL;
		}
		pthread_detach(fb_presenter);
		fb_presenter_started = true;
	}

	if (fb_pan_waits) {
		printf("fb: two pages, %d staging pages, flipped from a presenter thread (%ux%u); pan_display_sync on\n",
			   FB_STAGE_COUNT, fb_var.xres, fb_var.yres);
	} else {
		printf("fb: two pages, flipped directly from the flush (%ux%u); pan_display_sync off\n", fb_var.xres,
			   fb_var.yres);
	}
	return disp;
}

// A copy of what the panel is showing right now.
//
// `fb_shown` is the page the panel is scanning, kept by the presenter. The
// presenter only ever writes the other page, so this one can be read while the
// next frame is being prepared. Nothing else is needed, not even whether
// rotation is on, because the framebuffer already holds the turned image,
// which is exactly what is visible.
uint16_t *display_capture_frame(int *out_w, int *out_h) {
	if (!fb_mem || fb_page_size == 0) {
		return NULL; // plain fbdev fallback, no page flipping
	}

	// One block, kept for the life of the process instead of allocating one
	// per shot: nearly 700 KB contiguous, which is exactly the request malloc
	// refuses on this device while an app is downloading and a decoder is open.
	//
	// The caller must not free it (see screenshot.c): the block stays here.
	static uint16_t *copy;
	static size_t copy_size;
	if (!copy || copy_size != fb_page_size) {
		free(copy);
		copy = malloc(fb_page_size);
		copy_size = copy ? fb_page_size : 0;
	}
	if (!copy) {
		fprintf(stderr, "fb: no memory for the screen copy (%zu bytes)\n", fb_page_size);
		return NULL;
	}

	// The page the panel is scanning, which is also the one nothing is writing:
	// the presenter only ever writes the other one. The lock is held through
	// the copy so a flip cannot turn the source page over underneath it.
	pthread_mutex_lock(&fb_lock);
	memcpy(copy, fb_mem + (size_t)fb_shown * fb_page_size, fb_page_size);
	pthread_mutex_unlock(&fb_lock);

	if (out_w) {
		*out_w = (int)fb_var.xres;
	}
	if (out_h) {
		*out_h = (int)fb_var.yres;
	}
	return copy;
}

// ---------------------------------------------------------------------------
// Wake-from-blank kick (called by power.c around the wake repaint).
//
// The sysfs blank/unblank cycle tears down the panel's scan-out, and some
// drivers also reset the video mode -- which for the page-flipping display
// means losing the multi-page virtual resolution, after which every
// FBIOPAN_DISPLAY to a later page fails and the panel stays black. So on
// wake the mode is put back explicitly (ACTIVATE_NOW | FORCE re-arms scan-out
// even when nothing changed) and the current page is re-panned. The plain
// fbdev fallback has its own mechanism: force_refresh makes its next flush
// issue the same re-arming FBIOPUT_VSCREENINFO.
//
// lv_linux_fbdev_set_force_refresh() must only be called on that fallback: on
// the page-flipping display it dereferences fbdev driver data the display does
// not have, and the SIGSEGV parks the process with the panel dark.
// ---------------------------------------------------------------------------

void display_wake_begin(lv_display_t *disp) {
	if (fb_fd >= 0) {
		// The presenter owns the flip and the yoffset; let it finish before the
		// mode is re-armed under it.
		fb_wait_presenter_idle();

		// Keep FORCE local to the wake re-arm; the shared struct is the one the
		// presenter flips with.
		struct fb_var_screeninfo wake_var = fb_var;
		wake_var.activate = FB_ACTIVATE_NOW | FB_ACTIVATE_FORCE;
		if (ioctl(fb_fd, FBIOPUT_VSCREENINFO, &wake_var) < 0) {
			perror("fb: FBIOPUT_VSCREENINFO (wake)");
		}
		// A pan is refused with EBUSY while the panel is blanked, so leave it
		// to the wake repaint after unblank. The backlight is held at zero
		// through panel init, and that repaint's own flush presents the freshly
		// drawn page. The guard also keeps this safe if called on a blank panel.
		if (!power_panel_is_blanked() && ioctl(fb_fd, FBIOPAN_DISPLAY, &wake_var) < 0) {
			perror("fb: FBIOPAN_DISPLAY (wake)");
		}

		// The mode set has just re-armed the page it was given. A flip refused
		// while the panel was blanked can leave the presenter's idea of the shown
		// page behind the panel's, and this is the one moment both are known.
		pthread_mutex_lock(&fb_lock);
		if (fb_var.yres) {
			int page = (int)(wake_var.yoffset / fb_var.yres);
			if (page == 0 || page == 1) {
				fb_shown = page;
			}
		}
		// Whatever the panel was scanning while dark is not a frame this
		// player drew. The wake repaint publishes a full one.
		fb_resync_locked();
		pthread_mutex_unlock(&fb_lock);
		return;
	}
	lv_linux_fbdev_set_force_refresh(disp, true);
}

void display_wake_end(lv_display_t *disp) {
	if (fb_fd >= 0) {
		return; // the wake repaint's own flush pans to the freshly drawn page
	}
	lv_linux_fbdev_set_force_refresh(disp, false);
}

// FBIO_WAITFORVSYNC returns once the controller has scanned a frame out to
// the panel. After an unblank that is the only word from the kernel that the
// page LVGL drew while the panel was dark has actually been transferred into
// the panel's own memory, which is what a frame on an SLCD is: until then the
// glass still shows whatever its reset left in it. Only on the page-flipping
// display, whose descriptor is at hand; the plain fbdev fallback keeps its
// own and is not asked.
bool display_wait_vsync(int frames) {
	if (fb_fd < 0) {
		return false;
	}
	for (int i = 0; i < frames; i++) {
		uint32_t crtc = 0;
		if (ioctl(fb_fd, FBIO_WAITFORVSYNC, &crtc) < 0) {
			static bool said;
			if (!said) {
				said = true;
				perror("fb: FBIO_WAITFORVSYNC");
			}
			return false;
		}
	}
	return true;
}

bool display_rotation_supported(void) { return fb_display != NULL; }

// The node lv_evdev_create() actually opened, for the diagnostics page: touch
// is event1 on this device, but the event0 fallback exists because that is not
// guaranteed.
static char fb_touch_node[32];

const char *panel_touch_device(void) { return fb_touch_node[0] ? fb_touch_node : NULL; }

bool display_get_rotated(void) { return fb_rotated; }

void display_set_rotated(bool rotated) {
	if (!fb_display || rotated == fb_rotated) {
		return;
	}

	// The drawing page never changes: rotation is applied by the copy into the
	// framebuffer, so turning the picture over only changes the direction of
	// that copy. Wait for the flip in flight, then put both pages down as owing
	// the whole frame -- they still hold the other way up.
	fb_wait_presenter_idle();
	pthread_mutex_lock(&fb_lock);
	fb_rotated = rotated;
	area_clear(&frame_dirty);
	fb_resync_locked();
	pthread_mutex_unlock(&fb_lock);

	// The touch panel turns with the picture: an inverted calibration maps
	// the top-left corner of the glass to the bottom-right of the screen.
	if (fb_touch) {
		if (fb_rotated) {
			lv_evdev_set_calibration(fb_touch, (int)fb_var.xres - 1, (int)fb_var.yres - 1, 0, 0);
		} else {
			lv_evdev_set_calibration(fb_touch, 0, 0, (int)fb_var.xres - 1, (int)fb_var.yres - 1);
		}
	}

	// Every framebuffer page still holds the picture the other way up. One
	// invalidation is enough: the page bookkeeping above already has each page
	// owing a full frame, so the next flips repaint them all. No lv_refr_now()
	// here, because this runs inside a settings event handler and rendering
	// from one is unsafe.
	lv_obj_invalidate(lv_screen_active());
	lv_obj_invalidate(lv_layer_top());
	lv_obj_invalidate(lv_layer_sys());

	printf("fb: rotation %s\n", fb_rotated ? "on (180 degrees)" : "off");
}

// The touch panel among /dev/input/event*.
//
// Its number is not fixed: it is the order the drivers probed in, and a touch
// controller that comes up late -- the R1's after a firmware update, with its
// loader script broken -- lands on a later one, while event1 goes to a key
// device. Opened as the pointer, that leaves a screen that looks frozen. So
// the panel is recognised by what it reports: absolute coordinates, and
// preferably the "direct" property a touchscreen sets (a touchpad does not).
// The cable remote, which also lives here, is never it.
//
// Waits up to TOUCH_PROBE_WAIT_MS for one to appear, in case it is still
// probing; false when none does.
#define TOUCH_PROBE_WAIT_MS 2000

static bool input_bit(const unsigned long *bits, int bit) {
	return (bits[bit / (8 * (int)sizeof(long))] >> (bit % (8 * (int)sizeof(long)))) & 1UL;
}

// What the panel actually reports for its axes. A controller whose native range
// is only a few hundred counts has a coarser grid than the 240x320 glass; a
// low-resolution axis walks in steps no filter can turn into 1:1 motion, and a
// wrong min/max turns a scale error into a diagonal one after calibration.
static void log_touch_abs(const char *node) {
	int fd = open(node, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		return;
	}

	static const struct {
		int code;
		const char *name;
	} axes[] = {
		{ABS_X, "ABS_X"},
		{ABS_Y, "ABS_Y"},
		{ABS_PRESSURE, "ABS_PRESSURE"},
		{ABS_MT_POSITION_X, "ABS_MT_POSITION_X"},
		{ABS_MT_POSITION_Y, "ABS_MT_POSITION_Y"},
		{ABS_MT_PRESSURE, "ABS_MT_PRESSURE"},
	};
	for (size_t i = 0; i < sizeof(axes) / sizeof(axes[0]); i++) {
		struct input_absinfo info;
		if (ioctl(fd, EVIOCGABS(axes[i].code), &info) == 0) {
			printf("input: %s %s min=%d max=%d fuzz=%d flat=%d resolution=%d\n", node, axes[i].name, (int)info.minimum,
				   (int)info.maximum, (int)info.fuzz, (int)info.flat, (int)info.resolution);
		}
	}
	close(fd);
}

static bool find_touch_node(char *out, size_t out_size) {
	for (int waited = 0; waited <= TOUCH_PROBE_WAIT_MS; waited += 100) {
		int fallback = -1;
		for (int n = 0; n < 16; n++) {
			char node[32];
			snprintf(node, sizeof(node), "/dev/input/event%d", n);
			int fd = open(node, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
			if (fd < 0) {
				continue;
			}
			unsigned long types[(EV_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {0};
			unsigned long props[(INPUT_PROP_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {0};
			char name[64] = {0};
			bool abs = ioctl(fd, EVIOCGBIT(0, sizeof(types)), types) >= 0 && input_bit(types, EV_ABS);
			bool direct = ioctl(fd, EVIOCGPROP(sizeof(props)), props) >= 0 && input_bit(props, INPUT_PROP_DIRECT);
			ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
			close(fd);
			if (!abs || strncmp(name, "earpods_", 8) == 0) {
				continue;
			}
			if (direct) {
				snprintf(out, out_size, "%s", node);
				printf("input: %s is the touch panel (%s)\n", node, name);
				return true;
			}
			if (fallback < 0) {
				fallback = n;
			}
		}
		if (fallback >= 0) {
			snprintf(out, out_size, "/dev/input/event%d", fallback);
			printf("input: %s is the touch panel (absolute axes, no direct property)\n", out);
			return true;
		}
		usleep(100 * 1000);
	}
	fprintf(stderr, "input: no touch panel among the event devices\n");
	return false;
}

// ---------------------------------------------------------------------------
// Touch smoothing
//
// The CST8xx reports integer panel coordinates. At slow speeds one report can
// be a one-pixel step and the next can be 1.3 pixels away once the driver's
// range has been scaled to 240x320, so the pointer walks in visible steps even
// when the frame rate is steady. This is a low-pass filter over the calibrated
// point, not over the raw axis: lv_evdev has already done the range mapping,
// and filtering before that would turn a scale error into lag.
//
// The filter is deliberately adaptive. Slow motion is smoothed, but a fast
// flick increases the coefficient so the finger is not left behind. A large
// jump is taken whole: that is a new position, or a lift and a new press, not
// something to ease into. The first point of a press is passed through raw so
// a tap lands where it touched, and the release uses the filtered point so it
// does not add a spurious velocity spike to the kinetic throw.
// ---------------------------------------------------------------------------

#define TOUCH_FILTER_Q 8
#define TOUCH_FILTER_SLOW 160 // 0.625 of the remaining distance per report
#define TOUCH_FILTER_FAST 232 // 0.906, for a deliberate movement
#define TOUCH_FILTER_FAST_PX 8
// A jump this large is a discontinuity, not a finger moving: a lift and a new
// press, a palm, or a driver reset. It was 18 px; that is inside the range a
// normal swipe reaches when the panel reports in bursts, and snapping there is
// itself a visible jump. Keep the escape hatch for a real discontinuity.
#define TOUCH_FILTER_SNAP_PX 64
#define TOUCH_FILTER_ROUND 64 // quarter-pixel bias, so a 1 px step still moves

typedef struct {
	int32_t x_q8;
	int32_t y_q8;
	bool pressed;
} touch_filter_t;

static touch_filter_t touch_filter;
static lv_indev_read_cb_t touch_raw_read_cb;

// ---------------------------------------------------------------------------
// Touch panel seam compensation
//
// The panel is hysteretic around one Y position: across a band of about 28
// counts it stops following the finger and holds the coordinate it entered
// with.  When the finger leaves the far side, the coordinate jumps by the width
// of the band -- from about 140 to about 168, or the other way round, depending
// on direction.  The reports on either side are smooth.
//
// A crossing is therefore a step that starts on one side of the band and ends
// on the other, at any finger speed.  The step carries up to a band's worth of
// motion the panel did not report while it was holding, so the correction folds
// no more than the band width into an offset and lets the rest of the step
// through: beyond the band is the finger's own movement.  The offset is then
// walked back to zero, so the finger and the content do not stay out of step.
//
// Detecting the band rather than exact plateau values matters.  At speed the
// reported position can overshoot the far plateau by ten counts or more, and a
// detector that insists on landing on the plateau misses exactly those
// crossings.  Requiring two small reports first (the first version) missed
// them too.
//
// A press has two jobs, and the seam means they want different maps.  While it
// moves it scrolls, and only the deltas matter: an absolute error of half a band
// is invisible.  When it lifts as a tap, the point itself picks the row, and a
// held coordinate would pick a row up to a band away from the finger.  So the
// crossing above is compensated in the delta domain, and the press point is
// additionally placed at the middle of the band: a tap that lands on either
// held value is then at most half a band from the finger, not a whole one.  The
// offset is held for the whole gesture so the filtered point does not drift
// back toward the plateau and turn a tap into a drag.
//
// Only Y is compensated: the capture shows the discontinuity there and nowhere
// in X.
// ---------------------------------------------------------------------------

// The band, its edges, the fold and the tap snap live in touchcal.c: the
// calibration page under Developer options measures them on the device and
// stores them in device_config.ini, with the V1's values as the defaults until
// it has.  The relax stays here because it is a property of the correction, not
// of the panel.
#define TOUCH_SEAM_RELAX 2 // counts per report back toward the true position

typedef struct {
	int32_t prev_raw;
	int32_t prev_out;
	int32_t offset;
	int32_t lo;
	int32_t hi;
	int32_t tap_lo;
	int32_t tap_hi;
	int32_t tap_offset;
	int32_t min_step;
	int32_t fold;
	int32_t tap_snap;
} touch_seam_t;

static touch_seam_t touch_seam_y;
static uint32_t touch_seam_fixes;
static int32_t touch_seam_logged_lo = -1;
static int32_t touch_seam_logged_hi = -1;

static void touch_seam_relax(touch_seam_t *s) {
	if (s->offset > 0) {
		s->offset = s->offset > TOUCH_SEAM_RELAX ? s->offset - TOUCH_SEAM_RELAX : 0;
	} else if (s->offset < 0) {
		s->offset = s->offset < -TOUCH_SEAM_RELAX ? s->offset + TOUCH_SEAM_RELAX : 0;
	}
}

// Starts a press on `y`, and fixes which side of the seam this panel is
// holding.  Turning the screen over also mirrors the touch calibration (see
// display_set_rotated()), so the band moves with it.
static void touch_seam_reset(touch_seam_t *s, int32_t y) {
	memset(s, 0, sizeof(*s));
	s->prev_raw = y;
	s->prev_out = y;

	int32_t last = 319;
	lv_display_t *disp = lv_display_get_default();
	if (disp) {
		last = (int32_t)lv_display_get_vertical_resolution(disp) - 1;
	}
	int32_t band_lo = touchcal_band_lo();
	int32_t band_hi = touchcal_band_hi();
	int32_t plateau_lo = touchcal_low();
	int32_t plateau_hi = touchcal_high();
	s->min_step = touchcal_min_step();
	s->fold = touchcal_gap();
	s->tap_snap = touchcal_tap_snap();

	if (display_get_rotated()) {
		s->lo = last - band_hi;
		s->hi = last - band_lo;
		s->tap_lo = last - plateau_hi;
		s->tap_hi = last - plateau_lo;
	} else {
		s->lo = band_lo;
		s->hi = band_hi;
		s->tap_lo = plateau_lo;
		s->tap_hi = plateau_hi;
	}

	// Once per orientation, so a hardware report shows the band this build is
	// looking for without logging on every press.
	if (debug_enabled() && (s->lo != touch_seam_logged_lo || s->hi != touch_seam_logged_hi)) {
		touch_seam_logged_lo = s->lo;
		touch_seam_logged_hi = s->hi;
		DEBUG_ERR("input: seam band %d..%d fold=%d (rotated=%d)\n", s->lo, s->hi, s->fold,
				  display_get_rotated());
	}
}

// The offset that puts a held value at the middle of the band.  Zero for a
// press that did not land on a plateau, which is most of them.
static int32_t touch_seam_tap_offset(const touch_seam_t *s, int32_t y) {
	int32_t d = y - s->tap_lo;
	if (d >= -s->tap_snap && d <= s->tap_snap) {
		return (s->tap_lo + s->tap_hi) / 2 - y;
	}
	d = y - s->tap_hi;
	if (d >= -s->tap_snap && d <= s->tap_snap) {
		return (s->tap_lo + s->tap_hi) / 2 - y;
	}
	return 0;
}

static int32_t touch_seam_axis(touch_seam_t *s, int32_t raw) {
	int32_t delta = raw - s->prev_raw;
	int32_t adelta = delta < 0 ? -delta : delta;

	// A crossing starts on one side of the band and ends on the other.  The
	// previous report is the held plateau when the panel was stuck, which is
	// exactly what the two inequalities ask for.
	bool crossed = adelta >= s->min_step &&
				   ((s->prev_raw < s->lo && raw > s->hi) ||
					(s->prev_raw > s->hi && raw < s->lo));
	if (crossed) {
		// Only the band's width is folded away: that is the motion the panel
		// did not report while it held the coordinate.  Anything past the far
		// side is the finger's own movement and passes through in this report.
		int32_t fold = delta;
		if (fold > s->fold) {
			fold = s->fold;
		} else if (fold < -s->fold) {
			fold = -s->fold;
		}
		s->offset -= fold;
		if (s->offset > s->fold) {
			s->offset = s->fold;
		} else if (s->offset < -s->fold) {
			s->offset = -s->fold;
		}
		touch_seam_fixes++;
		DEBUG_ERR("input: seam Y raw=%d delta=%d fold=%d offset=%d\n", raw, delta, fold, s->offset);
	}

	s->prev_raw = raw;
	s->prev_out = raw + s->offset + s->tap_offset;
	touch_seam_relax(s);
	return s->prev_out;
}

// What the panel actually delivered during one press. The point handed to the
// filter is already calibrated by lv_evdev; this is what LVGL would have seen
// without any smoothing. max_step against max_gap says whether a jump came from
// the panel (large step in a short gap) or from the UI having been busy (large
// gap). snaps says whether the smoothing itself jumped.
static struct {
	bool active;
	lv_point_t last;
	uint32_t started_tick;
	uint32_t last_tick;
	uint32_t last_read_tick;
	uint32_t reads;
	uint32_t max_read_gap;
	uint32_t moves;
	uint32_t first_move_at;
	uint32_t max_step;
	uint32_t max_step_at;
	uint32_t max_gap;
	uint32_t snaps;
	uint32_t max_lag;
} touch_diag;

static int32_t touch_filter_axis(int32_t raw, int32_t *q8) {
	int32_t want = raw << TOUCH_FILTER_Q;
	int32_t diff = want - *q8;
	int32_t distance = diff < 0 ? -diff : diff;
	int32_t distance_px = distance >> TOUCH_FILTER_Q;

	if (distance_px >= TOUCH_FILTER_SNAP_PX) {
		*q8 = want;
		if (debug_enabled()) {
			touch_diag.snaps++;
		}
	} else {
		int32_t alpha = distance_px >= TOUCH_FILTER_FAST_PX ? TOUCH_FILTER_FAST : TOUCH_FILTER_SLOW;
		*q8 += (diff * alpha) >> TOUCH_FILTER_Q;
	}

	return (*q8 + TOUCH_FILTER_ROUND) >> TOUCH_FILTER_Q;
}

static void touch_filter_read_cb(lv_indev_t *indev, lv_indev_data_t *data) {
	touch_raw_read_cb(indev, data);

	// The calibration page measures the panel itself, before the seam and the
	// filter, so what it records is the discontinuity rather than the correction
	// of it.  Coordinates are brought back to the unrotated frame: the values in
	// device_config.ini mean the same thing either way up.
	if (touchcal_active()) {
		int32_t last = 319;
		lv_display_t *disp = lv_display_get_default();
		if (disp) {
			last = (int32_t)lv_display_get_vertical_resolution(disp) - 1;
		}
		int32_t y = display_get_rotated() ? last - data->point.y : data->point.y;
		touchcal_feed(y, data->state == LV_INDEV_STATE_PRESSED);
	}

	if (data->state == LV_INDEV_STATE_PRESSED) {
		uint32_t read_tick = 0;
		if (debug_enabled()) {
			read_tick = lv_tick_get();
			if (touch_diag.active) {
				uint32_t read_gap = read_tick - touch_diag.last_read_tick;
				if (read_gap > touch_diag.max_read_gap) {
					touch_diag.max_read_gap = read_gap;
				}
				touch_diag.reads++;
			}
		}

		if (!touch_filter.pressed) {
			int32_t raw_press_y = data->point.y;

			// A tap has no direction to disambiguate the seam with, so a press
			// that landed on a held value is placed at the middle of the band.
			// The offset stays for the whole gesture; touch_seam_axis() adds it
			// to every report so the point cannot ease back to the plateau.
			touch_seam_reset(&touch_seam_y, raw_press_y);
			touch_seam_fixes = 0;
			touch_seam_y.tap_offset = touch_seam_tap_offset(&touch_seam_y, raw_press_y);
			data->point.y = raw_press_y + touch_seam_y.tap_offset;
			touch_seam_y.prev_out = data->point.y;
			if (debug_enabled() && touch_seam_y.tap_offset != 0) {
				DEBUG_ERR("input: tap Y raw=%d mapped=%d (held %d/%d)\n", raw_press_y, data->point.y,
						  touch_seam_y.tap_lo, touch_seam_y.tap_hi);
			}

			// The press point is the tap point; do not ease into it.
			touch_filter.pressed = true;
			touch_filter.x_q8 = data->point.x << TOUCH_FILTER_Q;
			touch_filter.y_q8 = data->point.y << TOUCH_FILTER_Q;

			if (debug_enabled()) {
				memset(&touch_diag, 0, sizeof(touch_diag));
				touch_diag.active = true;
				touch_diag.last = data->point;
				touch_diag.last.y = raw_press_y; // diagnostics measure the panel
				touch_diag.started_tick = read_tick;
				touch_diag.last_tick = read_tick;
				touch_diag.last_read_tick = read_tick;
			}
		} else {
			if (debug_enabled() && touch_diag.active) {
				int32_t dx = data->point.x - touch_diag.last.x;
				int32_t dy = data->point.y - touch_diag.last.y;
				uint32_t step_x = (uint32_t)(dx < 0 ? -dx : dx);
				uint32_t step_y = (uint32_t)(dy < 0 ? -dy : dy);
				uint32_t step = step_x > step_y ? step_x : step_y;
				if (step > 0) {
					uint32_t gap = read_tick - touch_diag.last_tick;
					if (touch_diag.moves == 0) {
						touch_diag.first_move_at = read_tick - touch_diag.started_tick;
					}
					touch_diag.moves++;
					if (step > touch_diag.max_step) {
						touch_diag.max_step = step;
						touch_diag.max_step_at = read_tick - touch_diag.started_tick;
					}
					if (gap > touch_diag.max_gap) {
						touch_diag.max_gap = gap;
					}
					touch_diag.last = data->point;
					touch_diag.last_tick = read_tick;
				}
				touch_diag.last_read_tick = read_tick;
			}

			int32_t raw_x = data->point.x;
			int32_t raw_y = data->point.y;

			// The seam correction comes before the smoothing: the filter should
			// see one continuous coordinate, not a step.  Detection is by the two
			// plateau values, so it works whether the press starts on the seam or
			// arrives there at speed.
			int32_t seam_y = touch_seam_axis(&touch_seam_y, raw_y);
			data->point.x = touch_filter_axis(raw_x, &touch_filter.x_q8);
			data->point.y = touch_filter_axis(seam_y, &touch_filter.y_q8);

			if (debug_enabled() && touch_diag.active) {
				int32_t lag_x = raw_x - data->point.x;
				int32_t lag_y = raw_y - data->point.y;
				uint32_t lag = (uint32_t)((lag_x < 0 ? -lag_x : lag_x) + (lag_y < 0 ? -lag_y : lag_y));
				if (lag > touch_diag.max_lag) {
					touch_diag.max_lag = lag;
				}
			}
		}
	} else if (touch_filter.pressed) {
		// Finish on the filtered position rather than snapping to the last raw
		// report: the difference is exactly the velocity the filter was still
		// removing, and releasing it here would throw the list a little further.
		data->point.x = (touch_filter.x_q8 + TOUCH_FILTER_ROUND) >> TOUCH_FILTER_Q;
		data->point.y = (touch_filter.y_q8 + TOUCH_FILTER_ROUND) >> TOUCH_FILTER_Q;
		touch_filter.pressed = false;

		if (debug_enabled() && touch_diag.active) {
			if (touch_diag.moves > 0) {
				DEBUG_ERR("input: touch %u moves in %u reads, first move %u ms, max step %u px at %u ms, "
						  "max move gap %u ms, max read gap %u ms, filter snaps %u, seam fixes %u, max lag %u px\n",
						  touch_diag.moves, touch_diag.reads, touch_diag.first_move_at, touch_diag.max_step,
						  touch_diag.max_step_at, touch_diag.max_gap, touch_diag.max_read_gap, touch_diag.snaps,
						  touch_seam_fixes, touch_diag.max_lag);
			}
			touch_diag.active = false;
		}
	}
}

// Wraps the evdev read callback. Everything lv_evdev does -- calibration,
// touch-data handling, the read timer -- stays in place; only the point handed
// to LVGL is filtered.
static void touch_filter_install(lv_indev_t *indev) {
	if (!indev || touch_raw_read_cb) {
		return;
	}

	lv_indev_read_cb_t raw = lv_indev_get_read_cb(indev);
	if (raw) {
		touch_raw_read_cb = raw;
		lv_indev_set_read_cb(indev, touch_filter_read_cb);
	}
}

static lv_display_t *init_target_display(void) {
	// Tear-free page flipping when the framebuffer supports it...
	lv_display_t *disp = try_panned_display();

	// ...and LVGL's plain single-buffer driver when it does not.
	if (!disp) {
		fprintf(stderr, "fb: page flipping unavailable, falling back to the plain fbdev driver\n");
		disp = lv_linux_fbdev_create();
		if (!disp) {
			fprintf(stderr, "Error: Failed to create Linux framebuffer display\n");
			return NULL;
		}
		lv_linux_fbdev_set_file(disp, "/dev/fb0");
	}

	// The panel as the kernel describes it, not by its number; event1 and then
	// event0, as before, only when nothing answers to that description.
	char found[sizeof(fb_touch_node)];
	lv_indev_t *touch = NULL;
	if (find_touch_node(found, sizeof(found))) {
		touch = lv_evdev_create(LV_INDEV_TYPE_POINTER, found);
		if (touch) {
			snprintf(fb_touch_node, sizeof(fb_touch_node), "%s", found);
		}
	}
	if (!touch) {
		touch = lv_evdev_create(LV_INDEV_TYPE_POINTER, "/dev/input/event1");
		if (touch) {
			snprintf(fb_touch_node, sizeof(fb_touch_node), "%s", "/dev/input/event1");
		}
	}
	if (!touch) {
		fprintf(stderr, "Warning: Failed to open /dev/input/event1. Trying event0...\n");
		touch = lv_evdev_create(LV_INDEV_TYPE_POINTER, "/dev/input/event0");
		if (touch) {
			snprintf(fb_touch_node, sizeof(fb_touch_node), "%s", "/dev/input/event0");
		}
	}

	if (touch) {
		lv_indev_set_display(touch, disp);
		tune_pointer(touch);
		touch_filter_install(touch);
		fb_touch = touch;
		if (fb_touch_node[0]) {
			log_touch_abs(fb_touch_node);
		}
		printf("Touch screen input driver successfully registered.\n");
	} else {
		fprintf(stderr, "Warning: No touch input device found.\n");
	}

	return disp;
}
#endif

#ifndef HOST_BUILD
// The kernel's real-time throttling: of every sched_rt_period_us, at most
// sched_rt_runtime_us goes to real-time threads and the rest to everything
// else. At -1 there is no limit, and one real-time thread that stops blocking
// holds the single core for good: the interface, the card's I/O and the kernel
// threads never run again, and the device resets with nothing on the card.
// Held to nine tenths of the period, so a spin slows the device down instead.
#define RT_SHARE_TENTHS 9

static long read_proc_long(const char *path) {
	FILE *f = fopen(path, "r");
	if (!f) {
		return 0;
	}
	long v = 0;
	if (fscanf(f, "%ld", &v) != 1) {
		v = 0;
	}
	fclose(f);
	return v;
}

static void limit_realtime_share(void) {
	long period = read_proc_long("/proc/sys/kernel/sched_rt_period_us");
	long runtime = read_proc_long("/proc/sys/kernel/sched_rt_runtime_us");
	if (period <= 0) {
		return;
	}
	long wanted = period / 10 * RT_SHARE_TENTHS;
	if (runtime >= 0 && runtime <= wanted) {
		return;
	}
	FILE *f = fopen("/proc/sys/kernel/sched_rt_runtime_us", "w");
	if (f) {
		fprintf(f, "%ld", wanted);
		fclose(f);
	}
}
#endif

#ifdef HOST_BUILD
#include "ui_stress.inc"
#endif

int main(int argc, char **argv) {
	// Nothing arrives on the command line: the launcher starts the player and
	// everything it needs it reads from files.
	(void)argc;
	(void)argv;

	// On this device dying means rebooting (see above).
	install_signal_guards();

	// How the allocator behaves matters more here than anywhere else. glibc
	// raises its mmap threshold on its own once it sees large blocks being
	// freed, after which a decoded cover comes out of the arena instead of its
	// own mapping -- and the arena never shrinks. Pinning both thresholds
	// keeps every large, short-lived allocation in a mapping that is handed
	// straight back to the kernel when it is freed.
	mallopt(M_MMAP_THRESHOLD, 96 * 1024);
	mallopt(M_TRIM_THRESHOLD, 128 * 1024);
	signal(SIGINT, sigint_handler);

#ifdef HOST_BUILD
	// Keep benchmark output separate from the firmware's redirected logs.
	bool stress = argc == 5 && !strcmp(argv[1], "--stress-ui");
	bool demo = argc > 2 && strcmp(argv[1], "--cover-demo") == 0;
	int report = (demo || stress) ? dup(STDOUT_FILENO) : -1;
	int track = 2;
	uint32_t started = 0, settled = 0, prior_serial = 0;
	bool waiting = false;
#endif
	logging_init();

	printf("Starting morpthis_player...\n");

	// After logging_init and not before it: both of these say what they did,
	// and anything printed before the log is holding output goes to whatever
	// the launcher left on stdout, which on this device is nothing.
	//
	// Nothing between here and there maps executable pages, so the set this
	// walks is the same one it would find a few lines earlier.
#ifndef HOST_BUILD
	set_oom_priority("-500");

	lock_code_pages();

	// Before the first real-time thread starts.
	limit_realtime_share();
#endif

#ifndef HOST_BUILD
	// Straight away, before anything is opened: how much RAM the binary takes
	// and how much is left for the rest of the device. Here and not up at
	// lock_code_pages() because nothing collects stderr before logging_init().
	//
	// Printed every time, because the player sets oom_score_adj to -500: when
	// RAM runs out the kernel kills something else, and if that is a system
	// service the device restarts with nothing in the player's log to say so.
	report_memory("startup");
#endif

	// Settings live on the UBIFS partition, the one writable place that is
	// always present: the rootfs is read-only and the card may be missing.
	// MORPTHIS_CONFIG points it somewhere else for the host build and for testing.
	const char *config_file = getenv("MORPTHIS_CONFIG");
#ifndef HOST_BUILD
	if (!config_file) {
		config_file = "/usr/data/device_config.ini";
	}
	struct stat config_st;
	bool first_start = stat(config_file, &config_st) != 0;
#endif
	config_init(config_file);
#ifndef HOST_BUILD
	// Before the card is mounted and before either radio starts.
	factoryreset_clear_stock_data(first_start);
#endif

	// Now that the switches have been read: whether any of them asks for
	// diagnostic work at all. Everything below asks this one cached answer.
	debug_refresh();

	// The interface's own text, before any of it is built. MORPTHIS_LANG_DIR points
	// it somewhere else for the host build, the same way MORPTHIS_CONFIG does.
	const char *lang_dir = getenv("MORPTHIS_LANG_DIR");
	lang_init(lang_dir && lang_dir[0] ? lang_dir : LANG_DIR);
	// The playback mode (repeat/shuffle) as it was left. Restored before the
	// GUI builds, so the repeat button is born showing the right icon.
	playlist_set_mode((playback_mode_t)config_get_int("player", "playback_mode", 0));
	// The equalizer's bands and switch, before any playback can start.
	eq_init();
	// Gapless playback, before anything can start: the engine reads this at
	// the end of every track.
	// On by default: an unset key means a new install, and a saved 0 stays off.
	audio_set_gapless(config_get_int("audio", "gapless", 1) != 0);
	clock_init();
	adb_apply_saved_state();
	// The wireless listener, if the developer option was left on. After the USB
	// one, which is the daemon it may have to restart with a port. No Wi-Fi
	// address is needed to start listening: the row says what to connect to
	// once there is one.
	adb_tcp_apply_saved_state();
	// The buttons on the headset cable: the kernel module starts disabled and
	// only remembers what was last written to it, so the configured state has
	// to be written back on every boot, on or off.
	headset_init();
	// What the three side keys do: the table is read once here, and the key
	// threads consult it on every press.
	keymap_init();

	// Which player this is. Before the display, because on the simulator the
	// window opens at the panel size of the model named in the file; on the
	// device the framebuffer answers that question itself and this is read for
	// the update file's name, the converter's name and the serial number.
	sysinfo_load();

	// Last.fm's application credentials. Before the GUI builds its settings
	// page, which says whether scrobbling can work.
	streamkeys_init();
	lastfm_init();

	lv_init();

	// lv_init() seeds its generator with a literal (0x1234ABCD), so without
	// this the sequence is the same on every boot -- and lv_rand() picks the
	// track a shuffle starts on. The queue's own deal seeds from the clock
	// itself (playlist.c seed_once); only the starting point comes from here.
	//
	// After lv_init(), never before: it would overwrite this.
	lv_rand_set_seed((uint32_t)time(NULL) ^ (uint32_t)getpid());

	// The fonts, before anything can create a widget: every lv_font_t the
	// interface points at is filled in here, from /usr/resource/morpthis/fonts through
	// FreeType -- the stock player's own mechanism. Without a usable base face
	// (default.otf, or Neon.ttf on the V1), startup cannot draw the interface.
	if (!fonts_init()) {
#ifdef HOST_BUILD
		fprintf(stderr, "fonts: no default.otf or V1 Neon.ttf in usr/resource/morpthis/fonts or assets/fonts --\n"
						"       start the simulator from the folder that holds them\n");
		return 1;
#else
		park("fonts: no readable default.otf or V1 Neon.ttf in /usr/resource/morpthis/fonts");
		return 1;
#endif
	}

	lv_tick_set_cb(custom_tick_get);

#ifdef HOST_BUILD
	printf("Initializing Host Build (SDL2 simulation)...\n");
	lv_display_t *disp = init_host_display();
	if (!disp) {
		return 1; // on a PC, exiting is the right thing to do
	}

	char music_path[1024];
	host_card_root(music_path, sizeof(music_path));
	fprintf(stderr, "card: %s\n", music_path);
#else
	printf("Initializing Target Build (Linux Framebuffer and EVDEV touch)...\n");
	lv_display_t *disp = init_target_display();
	if (!disp) {
		park("no framebuffer: cannot start the UI");
		return 1;
	}
#endif

	// Nothing in HiBy OS mounts the microSD on its own: mdev has no rule for
	// mmcblk, and sys_server -- the daemon that does the mounting -- only acts
	// on requests over its socket. The stock hiby_player is what sends those
	// requests, because it doubles as the hotplug manager. Replacing it means
	// taking over that job, which is what manage_mount does; the player still
	// stays out of the way if it finds the card already mounted.
	storage_config_t storage_cfg = {
		// Both NULL: the player probes the block devices and the mount-point
		// names the stock firmware uses and reports what it found in the log.
		.device = NULL,
		.mount_point = NULL,
#ifdef HOST_BUILD
		.manage_mount = false, // never touch the developer's own filesystem
#else
		.manage_mount = true,
#endif
	};

#ifdef HOST_BUILD
	// A PC has no battery here, so the status bar would always show an empty
	// shell. Point these at any two files to fake one while working on the UI:
	//   echo 80 > /tmp/cap; echo Charging > /tmp/stat
	//   MORPTHIS_BATTERY_CAPACITY=/tmp/cap MORPTHIS_BATTERY_STATUS=/tmp/stat ./morpthis_player_host
	battery_config_t battery_cfg = {
		.battery_capacity_file = getenv("MORPTHIS_BATTERY_CAPACITY"),
		.battery_status_file = getenv("MORPTHIS_BATTERY_STATUS"),
	};
#else
	// Both NULL: the player enumerates /sys/class/power_supply and picks the
	// battery and the chargers out by their `type`, the same way the stock
	// firmware does. Hardcoding "battery" and "mp2731-charger" would work today
	// and break on the next revision.
	battery_config_t battery_cfg = {
		.battery_capacity_file = NULL,
		.battery_status_file = NULL,
	};
#endif

	system_config_t system_cfg = {
		.battery_cfg = &battery_cfg,
		.storage_cfg = &storage_cfg,
	};

	system_start_services(&system_cfg, post_gui_popup, NULL);

#ifndef HOST_BUILD
	logging_attach_sd(storage_sd_root());
	btlog_card_attach(storage_sd_root());
	// Now that the log is on the card: whatever the kernel said about the
	// previous run, which is the only place a SIGKILL leaves a trace.
	logging_report_previous_run();
#endif

	// The panel: the model, not the framebuffer. See panel_size().
	int panel_w = 0, panel_h = 0;
#ifndef HOST_BUILD
	int fb_w = (int)lv_display_get_horizontal_resolution(disp);
	int fb_h = (int)lv_display_get_vertical_resolution(disp);
	panel_size(&panel_w, &panel_h, fb_w, fb_h);

	// What the framebuffer says it is, beside what the interface is being laid
	// out at. They should agree; when they do not, this line is the one that
	// says so, and it costs nothing to print once.
	if (fb_w != panel_w || fb_h != panel_h) {
		printf("panel: the framebuffer reports %dx%d, the model says %dx%d -- laying out at the model's\n", fb_w,
			   fb_h, panel_w, panel_h);
	}
#else
	panel_size(&panel_w, &panel_h, 0, 0);
#endif

	{
		const sysinfo_model_t *model = sysinfo_model();
		const char *layout_name = bp_is_tempotec_v1() ? "TempoTec V1 profile"
												 : (model ? model->name : "no model this build knows, so the default");
		printf("panel: laying the interface out at %dx%d (%s)\n", panel_w, panel_h, layout_name);
	}

	gui_config_t gui_cfg = {
		.screen_width = (uint32_t)panel_w,
		.screen_height = (uint32_t)panel_h,
		.top_bar_height = (int8_t)(bp_is_tempotec_v1() ? bp_status_bar_h() : 44),
		.padding = (int8_t)(bp_is_tempotec_v1() ? bp_padding() : 15),
#ifdef HOST_BUILD
		.sd_root_path = music_path,
#else
		// Resolved by the mount code above rather than hardcoded: /mnt/sd_0,
		// /data/mnt/sd_0 and /usr/data/mnt/sd_0 are the same directory reached
		// through different symlinks, and which one is real varies by firmware.
		.sd_root_path = storage_sd_root(),
#endif
	};

	// Artwork thumbnails are kept on the card, next to the music, so that
	// browsing a library only ever decodes each cover once -- the same trick
	// the stock player uses with its own .hiby/.../cache folder.
	cover_set_cache_dir(gui_cfg.sd_root_path);

	// The shapes of tracks, for the player's alternative layout. The worker
	// sleeps until a page asks for one, so starting it costs a thread and
	// nothing else.
	waveform_set_cache_dir(gui_cfg.sd_root_path);
	waveform_start();

	// User playlists: plain .m3u files in <card>/Playlist.
	playlists_init(gui_cfg.sd_root_path);

	// And the tree "play by folder" is allowed to walk: the same card, so the
	// walk cannot wander off it.
	playlist_set_card_root(gui_cfg.sd_root_path);

	// MSEB presets: one small file each in <card>/.local/MSEB.
	mseb_presets_set_dir(gui_cfg.sd_root_path);
	eq_presets_set_dir(gui_cfg.sd_root_path);
	peq_presets_set_dir(gui_cfg.sd_root_path);

	// The music index, beside the thumbnails. Same schema as the stock
	// player's, so the two can read each other's database.
	if (gui_cfg.sd_root_path && gui_cfg.sd_root_path[0]) {
		// A card that cannot be written to keeps its databases in /tmp instead.
		// They do not survive a reboot, so the library has to be scanned again
		// each time -- but with no library.db at all, library_scan_start()
		// gives up at its first line and the scan button does nothing, for any
		// database and with no message. The thumbnail cache falls back the
		// same way.
		const char *db_root = gui_cfg.sd_root_path;
		// A demo owns its temporary card. The host storage probe checks
		// the device mount, which would share /tmp/.local across runs.
		if (!storage_sd_writable()
#ifdef HOST_BUILD
			&& !demo && !stress
#endif
		) {
			db_root = "/tmp";
			mkdir("/tmp/.local", 0755);
			fprintf(stderr, "main: the card is read-only, so the databases live in /tmp for this session\n");
		}

		// Before the index opens, because the collation it registers reads it.
		library_set_skip_articles(config_get_int("player", "skip_articles", 1) != 0);

		char db_path[600];
		snprintf(db_path, sizeof(db_path), "%s/.local/library.db", db_root);
		library_open(db_path);
		// The same file the app downloads: one index, served as it is.
		sonixlink_set_db_path(db_path);

		// The thumbnails the player has already made for its own lists: the app
		// downloads that same file rather than having a second one built for it.
		char thumbs_path[600];
		snprintf(thumbs_path, sizeof(thumbs_path), "%s/.local/thumbnails", db_root);
		sonixlink_set_thumbs_path(thumbs_path);

		// The audiobook index lives beside it, in its own file.
		snprintf(db_path, sizeof(db_path), "%s/.local/audiobooks.db", db_root);
		audiobookdb_open(db_path);

	}

	// TLS, so an https:// request can be opened at all. Warmed up here rather
	// than on first use for two reasons: the first call parses a ~200 KB
	// certificate bundle, which on this CPU is long enough to be felt if it
	// happens while a list is being drawn, and the log line it prints says
	// which bundle was found.
	tls_set_card_root(gui_cfg.sd_root_path);
	// The real card, not gui_cfg.sd_root_path: on the simulator the latter is a
	// different folder, and the card watcher and anything writing to the card
	// must agree on one root.
	const char *card_root = storage_sd_root();

	// Last.fm's credentials may be on the card instead of in the image. The
	// card is mounted only now, which is why the look at startup could not see
	// it. One read at startup is enough; it is retried here only when the card
	// supplied a file that was not there before.
	if (streamkeys_load_card(card_root)) {
		lastfm_init();
	}

	// Where a track arriving over DLNA lands: same card, same reason.
	dlna_set_root(card_root && card_root[0] ? card_root : gui_cfg.sd_root_path);

	if (!tls_available()) {
		fprintf(stderr, "tls: unavailable; https requests cannot be opened\n");
	}

	// The radios, before the interface: both read their switch out of the
	// config here, and the Wireless pages are built from those switches, so a
	// Wi-Fi left on is drawn as on from the first frame. Each starts a worker
	// and returns at once; if a switch was on, the bring-up happens on that
	// worker while the interface carries on drawing.
	wifi_init();
	// Before the radio, so a bring-up that fails is in the Bluetooth log from
	// its first line.
	btlog_init();
	bluetooth_init();
	// Its worker starts here but stays idle: no socket is opened until the
	// switch is on, which the same config read decides.
	sonixlink_init();

	// The sleep timers, as they were left. Before the interface: the music and
	// audiobook pages read their switch and their wheels while they are built,
	// and read before this they all say off, 0 minutes.
	sleeptimer_init();

	gui_init(&gui_cfg);

	// "Rotate screen", as it was left. After gui_init so there are screens to
	// redraw, and before the first frame the user sees.
	if (config_get_int("screen", "rotate_180", 0)) {
		display_set_rotated(true);
	}

	// The USB-C port, allowed to take a peripheral. Before the volume restore
	// below, so that a DAC already plugged in at boot is found and the level
	// lands on it rather than on a CS43198 nobody is listening to.
	usbaudio_init();
	usbaudio_poll();

	// "Remember volume": the saved levels replace audio_init's default. Every
	// output's, not only the one in use, because which output is in force at
	// boot depends on what is plugged in or connected: loading one level would
	// start another output at the wrong level and then write that level over
	// the right one.
	//
	// The two sockets fall back to the 3.5 mm level and USB-C to whatever the
	// jack was left at: a player updating from a build that kept one level for
	// all of them comes up exactly where it was, and the levels part company
	// from the first time each output is used.
	if (config_get_int("player", "remember_volume", 0)) {
		int wired = (int)config_get_int("player", "volume", get_volume_percent());
		int balanced = (int)config_get_int("player", "volume_balanced", wired);
		int usb = (int)config_get_int("player", "volume_usb", wired);
		int bt = (int)config_get_int("wireless", "bt_volume", wired);
		volume_profile_init(wired, bt);
		volume_profile_set_level(VOLUME_OUTPUT_BALANCED, balanced);
		volume_profile_set_level(VOLUME_OUTPUT_USB, usb);

		// Which one the player is actually on right now. The routing watcher
		// would settle it within a second anyway, but a second of the wrong
		// loudness in a pair of headphones is exactly the second that matters.
		int level = wired;
		if (bluetooth_audio_active()) {
			level = bt;
			volume_profile_set_output(VOLUME_OUTPUT_BLUETOOTH);
		} else if (usbaudio_active()) {
			level = usb;
			volume_profile_set_output(VOLUME_OUTPUT_USB);
		} else if (headphone_jack_state() == JACK_BALANCED) {
			level = balanced;
			volume_profile_set_output(VOLUME_OUTPUT_BALANCED);
		}
		set_volume_percent(level);
	}

	// "Remember track", once the first frames are on screen (see the timer).
	//
	// Except with "Show Now Playing at startup" (Music > Display options): then
	// the first frame is the now-playing page, so the track is put back here,
	// before it, and the page opened over the home screen without the slide.
	// The artwork still arrives from its worker a moment later.
	if (config_get_int("player", "remember_track", 0)) {
		if (config_get_bool("music", "nowplaying_at_boot", false)) {
			if (restore_saved_track()) {
				player_sheet_open();
			}
		} else {
			lv_timer_create(restore_track_timer_cb, 600, NULL);
		}
	}


#ifdef HOST_BUILD
	lv_timer_create(host_shot_poll_cb, 200, NULL); // see host_shot_poll_cb
#endif

	// The media player bluez shows to the headphones. After gui_init, because
	// the transport commands it receives are sent onto the GUI thread; it does
	// nothing at all until Bluetooth is switched on.
	btplayer_init();

	// The status LED: aqua from power-on, exactly like the stock firmware.
	led_init();

#ifndef HOST_BUILD
	// USB mass storage: hand the card to a PC when one is attached, exactly
	// like the stock firmware (see usb.h).
	usb_start(storage_sd_device(), storage_sd_root());
#endif

	// power / display idle management (backlight, screen-off, SoC suspend).
	// On the host build every device path is left NULL so nothing touches the
	// developer's own backlight/framebuffer/suspend.
	power_config_t power_cfg = {
#ifdef HOST_BUILD
		.brightness_path = NULL,
		.max_brightness_path = NULL,
		.blank_path = NULL,
#else
		.brightness_path = "/sys/class/backlight/backlight_pwm0/brightness",
		.max_brightness_path = "/sys/class/backlight/backlight_pwm0/max_brightness",
		// Screen on/off via the framebuffer blank node -- the same mechanism
		// Rockbox's HiBy port uses. Writing here powers the backlight, panel,
		// and touch controller together, and is reliably reversible.
		.blank_path = "/sys/class/graphics/fb0/blank",
		// The suspend-to-RAM prototype writes "mem" here. NULL on the host
		// build like every other device path, so nothing touches the
		// developer's own machine.
		.power_state_path = "/sys/power/state",
#endif
		.brightness = -1, // adopt the panel's current level as the on-brightness
		.screen_off_enabled = false,
		// Five seconds: the floor, and the default, that the Screen page
		// offers. A dark screen ignores touch -- a single tap does nothing and
		// only the power key -- or the double-tap gesture, where it is enabled
		// -- brings it back, so the wait is kept short enough to be noticed
		// straight away rather than a minute of nothing. Replaced just below by
		// whatever was chosen in Settings.
		.screen_off_timeout_ms = 5000,
	};
	// Whatever was chosen in Settings last time; five seconds, the Screen
	// page's default, for a player that has never saved a choice.
	power_cfg.screen_off_timeout_ms = (uint32_t)config_get_int("power", "screen_off_seconds", 5) * 1000;
	power_cfg.screen_off_enabled = (power_cfg.screen_off_timeout_ms > 0);
	// The brightness picked in Settings > Screen; -1 (not set yet) keeps
	// the adopt-the-panel's-level behaviour above.
	power_cfg.brightness = config_get_int("screen", "brightness", -1);
	// Double-tap wake as it was left: the touch controller's gesture switch
	// must be told again on every boot.
	power_set_double_tap_wake(config_get_int("screen", "double_tap_wake", 0) != 0);

	power_init(&power_cfg, disp);

	// Charge limit, automatic shutdown and standby, as they were left. The
	// screen timeout is the Screen page's setting and comes from there.
	powersettings_apply();
	settings_apply_screen_off();

#ifndef HOST_BUILD
	// Bluetooth off. A firmware whose /etc/init.d/S80_bt_init has not been
	// replaced powers the radio up at every boot -- rfkill on, patchram,
	// bluetoothd, bluealsa -- and with the switch off nothing in this player
	// talks to it, so it is current spent on nothing. Done on a thread of its
	// own because it waits for the daemons to go, and the interface must not
	// stall for it.
	//
	// Not when Bluetooth is switched on in Wireless: the stack that is already
	// up is the one bluetooth_init() is about to want.
	if (config_get_int("power", "bluetooth_off", 1) && !config_get_int("wireless", "bluetooth", 0)) {
		pthread_t bt_thread;
		if (pthread_create(&bt_thread, NULL, bluetooth_off_thread, NULL) == 0) {
			pthread_detach(bt_thread);
		}
	}
#endif

	// The main event loop: run whatever LVGL timers are due, then sleep until
	// the next one is.
	//
	// The sleep is capped, and that cap is not a nicety. lv_timer_handler()
	// returns LV_NO_TIMER_READY (0xFFFFFFFF) when NO timer is scheduled at
	// all -- every one of them paused, which is exactly what the standby path
	// arranges. Multiplied by 1000 in 32-bit arithmetic that wraps to about
	// 2295 seconds, so uncapped the player would go deaf and blind for
	// thirty-eight minutes: the panel frozen on whatever it last drew, touches
	// unread (the input device is polled by a timer too), the clock stopped.
	//
	// A quarter of a second is the ceiling because that is the standby budget
	// this player runs to: four wakeups a second with nothing to do.
	//
	// The wait is a poll() on the gui_post wake descriptor rather than a
	// usleep() (see gui.c), so a thread that posts wakes the loop at once and
	// nothing wakes it while the queue is empty. With no descriptor (eventfd
	// not opened) poll() on a negative fd is exactly a timed sleep, and the
	// bridge timer polls fast in that case.
	player_collect_boot_cover();
	watchdog_start();

	printf("Entering main event loop...\n");
	// What a change of artwork cost is only visible from here. The swap happens
	// inside one of the timers lv_timer_handler() runs, and the frame it dirties
	// is drawn by the display's own timer -- which may run before or after that
	// one in the same pass, or first thing in the next. So the pass that carries
	// the change is timed, and the pass after it, and the sum is reported once:
	// one line per track, and none when nothing moves.
#ifdef HOST_BUILD
	if (stress && !stress_begin(report, argv, gui_cfg.sd_root_path))
		return 2;
#endif
	uint32_t shown_serial = player_cover_serial();
	uint32_t swap_ms = 0;
	bool swap_pending = false;
	while (running) {
#ifdef HOST_BUILD
		uint32_t stress_tick = lv_tick_get();
		if (stress && stress_step(stress_tick))
			return stress_errors ? 1 : 0;
		// Exercise the same paused restore, sheet and worker used on the device.
		if (demo && !waiting && (!settled || lv_tick_elaps(settled) >= 750)) {
			if (track == argc)
				break;
			prior_serial = player_cover_serial();
			started = lv_tick_get();
			player_restore_track(argv[track], 0);
			if (track == 2)
				player_sheet_open();
			waiting = true;
		}
#endif
		ui_heartbeat++;
		uint32_t pass_started = custom_tick_get();
		uint32_t time_till_next = lv_timer_handler();
#ifdef HOST_BUILD
		if (stress)
			stress_observe(stress_tick, &time_till_next);
		if (waiting && !player_artwork_pending()) {
			dprintf(report, "%u ms to artwork ready (%s) %s\n", lv_tick_elaps(started),
					!player_cover_image() ? "placeholder" : player_cover_serial() == prior_serial ? "reused" : "cover",
					argv[track++]);
			settled = lv_tick_get();
			waiting = false;
		}
#endif
		// Read every pass so the total never carries over into the next one.
		uint32_t flush_us = fb_flush_us_take();

		if (debug_enabled()) {
			uint32_t pass_took = custom_tick_get() - pass_started;
			uint32_t flush_ms = flush_us / 1000;

			// How often the finger's position actually arrives. A stream that
			// reports at the frame rate updates on most passes; one that reports at
			// half of it leaves passes with the same point twice, and a slow scroll
			// then moves in steps however fast the display is.
			if (drag_stats.active && tuned_pointer) {
				lv_point_t p;
				lv_indev_get_point(tuned_pointer, &p);
				if (p.x != drag_stats.last_point.x || p.y != drag_stats.last_point.y) {
					drag_stats.moves++;
					drag_stats.last_point = p;
				}
			}

			// A pass that presented a frame is a frame of the drag. Counted from the
			// flush rather than from the pass time, because a pass can also be the
			// input timer on its own and would then read as a frame that never was.
			if (drag_stats.active && flush_us) {
				drag_stats.frames++;
				drag_stats.pass_sum += pass_took;
				if (pass_took > drag_stats.pass_max) {
					drag_stats.pass_max = pass_took;
				}
				drag_stats.flush_sum_us += flush_us;
				if (flush_us > drag_stats.flush_max_us) {
					drag_stats.flush_max_us = flush_us;
				}
			}

			uint32_t serial = player_cover_serial();
			if (serial != shown_serial) {
				shown_serial = serial;
				swap_ms = pass_took;
				swap_pending = true;
			} else if (swap_pending) {
				swap_pending = false;
				DEBUG_ERR("cover: artwork change cost %u ms (%u + %u)\n", swap_ms + pass_took, swap_ms, pass_took);
			} else if (pass_took >= UI_SLOW_PASS_MS) {
				// One pass that took this long is a stall somebody felt, and it is
				// the only place it is visible: whatever caused it ran inside
				// lv_timer_handler() and nothing else can say which. The flush figure
				// splits it: time in the flush is pixels reaching the panel, time
				// outside it is the frame being drawn or laid out, and the two have
				// nothing in common when it comes to fixing them.
				DEBUG_ERR("ui: pass took %u ms (flush %u)\n", pass_took, flush_ms);
			}
		}

		if (time_till_next > MAIN_LOOP_MAX_SLEEP_MS) {
			time_till_next = MAIN_LOOP_MAX_SLEEP_MS; // also catches LV_NO_TIMER_READY
		}

		struct pollfd wake = {.fd = gui_post_wake_fd(), .events = POLLIN};
		if (poll(&wake, 1, (int)time_till_next) > 0) {
			// Something was posted: drain the queue now instead of waiting
			// for the bridge's own timer to come round.
			gui_post_service();
		}
	}

	printf("\n");

	return 0;
}
