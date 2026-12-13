#include "ftpserver.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "src/system/device/system.h"
#include "src/system/device/usb.h"

// ---------------------------------------------------------------------------
// What this is
//
// The whole server: an accept loop, four session slots, and the FTP commands a
// file manager actually sends. See ftpserver.h for why it exists at all and
// for what is deliberately left out; what follows is the shape of it.
//
// Every session is one thread reading lines off the control connection and
// answering them in turn. There is no command queue and no state machine to
// speak of: a transfer happens inside the command that asked for it, so the
// control connection is deaf until it is done. That is exactly what the
// protocol looks like in practice -- a client sends one command and waits for
// its reply.
//
// Paths are handled twice over, on purpose. The virtual side ("/Music/Albums")
// is what the client sees; it is normalised first, component by component, and
// any ".." in it is refused outright rather than resolved, so it cannot climb
// out by construction. The physical side is that path under the card's mount
// point, and it is always realpath()ed -- for reads and stats the thing itself,
// for creates the parent -- and then required to be the root or to start with
// the root and a slash. A symlink out of the card fails that test.
// ---------------------------------------------------------------------------

#define FTP_PORT_DEFAULT 21

// Four sessions at once. A phone's file manager uses two connections (control,
// plus one transfer at a time); a desktop client two or three. Beyond that the
// fifth connection is answered 421 and the client retries.
#define FTP_MAX_SESSIONS 4

// The passive listeners. A tiny range so the ports a client is told to connect
// to are predictable, rotated per session so two clients (or one client's two
// transfers) never fight over the same one.
#define FTP_PASSIVE_FIRST 50000
#define FTP_PASSIVE_COUNT 4

// The transfer buffer: 32 KB through the card and the radio at a time. The
// control line is RFC 959's 512 bytes with room to spare, and the session's
// input buffer is bigger than that so an over-long line can be read and
// refused instead of being split into bogus commands.
#define FTP_BUF (32 * 1024)
#define FTP_LINE 1024
#define FTP_IN 2048

// Nothing here waits forever. A client that vanishes without closing -- a phone
// that walks out of the room -- leaves recv() blocked, and the session would
// otherwise sit on its slot until it came back. Same for sends.
#define FTP_TIMEOUT_SECONDS 20

// How long the client has to connect to the passive listener once it has been
// told to. A client that connects while the command is still on its way (which
// is all of them) is already in the backlog and this returns at once.
#define FTP_DATA_WAIT_MS 5000

// How long ftpserver_stop() gives the threads to let go. Both waits together
// are what the caller is prepared to pay, and the caller is a worker thread.
#define FTP_STOP_WAIT_MS 2000

typedef struct session {
	int ctrl;	 // the control connection
	int data;	 // passive listener, -1 while there is none
	int data_port;
	int rest;				// REST, consumed by the next RETR or STOR
	char cwd[PATH_MAX];		// virtual, always starts with '/'
	char rename_from[PATH_MAX]; // RNFR, empty when there is nothing to rename
	char in[FTP_IN];			// control input, as it arrives
	size_t in_pos;
	size_t in_len;
	char buf[FTP_BUF]; // one transfer chunk, and the biggest thing here
} session_t;

typedef enum {
	LIST_LONG = 0, // LIST
	LIST_NAMES,	   // NLST
	LIST_MACHINE,  // MLSD
} listing_t;

// The server. `stopping` is read by every thread without the lock, which is
// enough here: it is only ever set once, and the threads that read it are in
// loops that do visible work (a recv, a poll, a transfer chunk) between checks.
static pthread_mutex_t server_lock = PTHREAD_MUTEX_INITIALIZER;
static bool running;
static bool stopping;
static bool accept_alive;
static int listen_fd = -1;
static int listen_port;
static char root_path[PATH_MAX]; // the card, resolved, with no trailing slash

// The sessions, so ftpserver_stop() can reach into every socket. A session
// clears its own slot before it frees itself, under this lock, so a pointer
// read here is a pointer that is still alive.
static pthread_mutex_t sessions_lock = PTHREAD_MUTEX_INITIALIZER;
static session_t *sessions[FTP_MAX_SESSIONS];
static int passive_next;

// ---------------------------------------------------------------------------
// sockets
// ---------------------------------------------------------------------------

// Both directions time out. Every loop here treats a failed recv or send as
// "the client is gone" and ends the session.
static void set_timeouts(int fd) {
	struct timeval tv;
	tv.tv_sec = FTP_TIMEOUT_SECONDS;
	tv.tv_usec = 0;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

// MSG_NOSIGNAL on every socket write: the player ignores SIGPIPE already, but
// this file must not be the one that depends on it. A client that closes its
// end mid-transfer is a normal event here, not a crash.
static bool send_all(int fd, const void *data, size_t len) {
	const char *p = data;

	while (len > 0) {
		ssize_t sent = send(fd, p, len, MSG_NOSIGNAL);
		if (sent < 0) {
			if (errno == EINTR) {
				continue;
			}
			return false;
		}
		if (sent == 0) {
			return false;
		}
		p += sent;
		len -= (size_t)sent;
	}

	return true;
}

static bool write_all(int fd, const void *data, size_t len) {
	const char *p = data;

	while (len > 0) {
		ssize_t put = write(fd, p, len);
		if (put < 0) {
			if (errno == EINTR) {
				continue;
			}
			return false;
		}
		if (put == 0) {
			return false;
		}
		p += put;
		len -= (size_t)put;
	}

	return true;
}

// One reply line. FTP's terminator is CRLF and every reply in this file goes
// through here, so there is no way to send one without.
static bool reply(session_t *s, const char *fmt, ...) {
	char line[FTP_LINE];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line) - 2, fmt, ap);
	va_end(ap);

	if (n < 0) {
		return false;
	}
	if (n > (int)sizeof(line) - 3) {
		n = (int)sizeof(line) - 3; // truncated, but still a whole line
	}
	line[n++] = '\r';
	line[n++] = '\n';

	return send_all(s->ctrl, line, (size_t)n);
}

// A one-line refusal for a connection that is about to be closed anyway: there
// is no session yet to reply through, and no time to build one.
static void refuse(int fd, const char *text) {
	char line[128];
	int n = snprintf(line, sizeof(line), "%s\r\n", text);

	if (n > 0 && n < (int)sizeof(line)) {
		send_all(fd, line, (size_t)n);
	}
}

// "192.168.1.42:51234", for the log. Never for a reply: the address a client is
// told to connect to comes from getsockname() on its own control connection.
static void peer_text(int fd, char *out, size_t size) {
	struct sockaddr_in addr;
	socklen_t len = sizeof(addr);
	char ip[INET_ADDRSTRLEN];

	if (getpeername(fd, (struct sockaddr *)&addr, &len) != 0 || addr.sin_family != AF_INET ||
		!inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof(ip))) {
		snprintf(out, size, "?");
		return;
	}

	snprintf(out, size, "%s:%u", ip, (unsigned)ntohs(addr.sin_port));
}

// ---------------------------------------------------------------------------
// the card
// ---------------------------------------------------------------------------

// The card is asked about on every command rather than once per session. It can
// be pulled out from under a connected client, and a session that kept going
// would answer from a mount that is not there. The USB export takes the card
// away the same way -- the raw device is handed to a PC and the filesystem is
// unmounted here -- so it counts as "not there" too.
static bool card_ready(void) {
	return root_path[0] != '\0' && storage_card_attached() && !usb_storage_active();
}

// ---------------------------------------------------------------------------
// passive data connections
// ---------------------------------------------------------------------------

static void passive_close(session_t *s) {
	if (s->data >= 0) {
		close(s->data);
		s->data = -1;
	}
	s->data_port = 0;
}

// Opens a listener for the next data connection.
//
// Bound to the address the control connection arrived on, not to INADDR_ANY: a
// listener on every interface would also be reachable over the USB gadget and
// over loopback, and the card is not on offer there. SO_REUSEADDR because the
// four ports are reused by every session and the last listener may still be in
// TIME_WAIT.
static bool passive_open(session_t *s) {
	passive_close(s);

	struct sockaddr_in local;
	socklen_t len = sizeof(local);
	if (getsockname(s->ctrl, (struct sockaddr *)&local, &len) != 0 || local.sin_family != AF_INET ||
		local.sin_addr.s_addr == 0) {
		// No address to hand out. A 227 naming 0.0.0.0 is worse than a refusal:
		// the client would connect to itself.
		return false;
	}

	pthread_mutex_lock(&sessions_lock);
	int first = passive_next;
	pthread_mutex_unlock(&sessions_lock);

	for (int i = 0; i < FTP_PASSIVE_COUNT; i++) {
		int port = FTP_PASSIVE_FIRST + (first + i) % FTP_PASSIVE_COUNT;

		int fd = socket(AF_INET, SOCK_STREAM, 0);
		if (fd < 0) {
			continue;
		}

		int on = 1;
		setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));

		struct sockaddr_in addr;
		memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_addr = local.sin_addr;
		addr.sin_port = htons((uint16_t)port);

		if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0 && listen(fd, 1) == 0) {
			s->data = fd;
			s->data_port = port;

			pthread_mutex_lock(&sessions_lock);
			passive_next = (first + i + 1) % FTP_PASSIVE_COUNT;
			pthread_mutex_unlock(&sessions_lock);

			return true;
		}

		close(fd);
	}

	return false;
}

// Answers 150 and takes the client's connection to the passive listener.
//
// The 150 goes first on purpose: the listener has been up since PASV, so a
// client that connects before sending the command is already waiting in the
// backlog, and a client that waits for the 150 before it connects is entitled
// to. The other order deadlocks the second kind for five seconds and then
// refuses it.
//
// The listener outlives the transfer, like every other server's: a client that
// sends PASV once and then lists several directories connects to the same port
// each time. It goes when the session does, or when the next PASV replaces it.
static int data_begin(session_t *s, const char *opening) {
	if (s->data < 0) {
		reply(s, "425 Use PASV or EPSV first");
		return -1;
	}

	if (!reply(s, "150 %s", opening)) {
		passive_close(s);
		return -1;
	}

	struct pollfd waiting;
	waiting.fd = s->data;
	waiting.events = POLLIN;
	waiting.revents = 0;

	if (poll(&waiting, 1, FTP_DATA_WAIT_MS) <= 0) {
		reply(s, "425 No data connection");
		return -1;
	}

	int fd = accept(s->data, NULL, NULL);
	if (fd < 0) {
		reply(s, "425 No data connection");
		return -1;
	}

	set_timeouts(fd);
	return fd;
}

// ---------------------------------------------------------------------------
// paths
// ---------------------------------------------------------------------------

// True when `path` is the root itself or something inside it. The '/' in the
// comparison is what stops a sibling like /mnt/sd_01 passing for /mnt/sd_0.
static bool inside_root(const char *path) {
	size_t len = strlen(root_path);

	if (strncmp(path, root_path, len) != 0) {
		return false;
	}

	return path[len] == '\0' || path[len] == '/';
}

// The file a virtual path names, resolved. False when it is not there, when it
// cannot be resolved, or when what it resolves to is outside the root -- a
// symlink is followed here, which is the point: this is the check that stops
// one pointing at /etc.
static bool physical(const char *virt, char *out, size_t size) {
	char joined[PATH_MAX];
	int n;

	if (strcmp(virt, "/") == 0) {
		n = snprintf(joined, sizeof(joined), "%s", root_path);
	} else {
		n = snprintf(joined, sizeof(joined), "%s%s", root_path, virt);
	}
	if (n < 0 || n >= (int)sizeof(joined)) {
		return false;
	}

	char real[PATH_MAX];
	if (!realpath(joined, real) || !inside_root(real)) {
		return false;
	}

	snprintf(out, size, "%s", real);
	return true;
}

// A name the server is asked to create: not empty, no slash, nothing that
// climbs, and no control character -- a newline in a name is a listing that a
// client cannot parse.
static bool name_ok(const char *name) {
	if (!name || !name[0] || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
		return false;
	}

	for (const char *p = name; *p; p++) {
		if (*p == '/' || (unsigned char)*p < 0x20) {
			return false;
		}
	}

	return true;
}

// The path a file being created will have: the parent resolved and checked, the
// leaf appended to it. The leaf cannot contain a slash, be "." or be "..", so
// the result cannot be anywhere the parent is not.
static bool physical_target(const char *virt, char *out, size_t size, char *leaf, size_t leaf_size) {
	if (strcmp(virt, "/") == 0) {
		return false; // the root itself already exists
	}

	const char *slash = strrchr(virt, '/');
	if (!slash) {
		return false;
	}

	const char *name = slash + 1;
	if (!name_ok(name) || snprintf(leaf, leaf_size, "%s", name) >= (int)leaf_size) {
		return false;
	}

	char parent[PATH_MAX];
	size_t parent_len = (size_t)(slash - virt);
	if (parent_len == 0) {
		snprintf(parent, sizeof(parent), "/");
	} else {
		if (parent_len >= sizeof(parent)) {
			return false;
		}
		memcpy(parent, virt, parent_len);
		parent[parent_len] = '\0';
	}

	char parent_real[PATH_MAX];
	if (!physical(parent, parent_real, sizeof(parent_real))) {
		return false;
	}

	return snprintf(out, size, "%s/%s", parent_real, leaf) < (int)size;
}

// `arg`, relative to the session's working directory, as a virtual absolute
// path with one slash between components and none at the end.
//
// ".." is refused outright rather than resolved: a client has no business
// climbing out of the root, and a path that never contains ".." cannot climb
// out of it by construction.
static bool virtual_path(const session_t *s, const char *arg, char *out, size_t size) {
	char raw[PATH_MAX];
	int n;

	if (!arg || !arg[0]) {
		n = snprintf(raw, sizeof(raw), "%s", s->cwd);
	} else if (arg[0] == '/') {
		n = snprintf(raw, sizeof(raw), "%s", arg);
	} else {
		n = snprintf(raw, sizeof(raw), "%s/%s", s->cwd, arg);
	}
	if (n < 0 || n >= (int)sizeof(raw)) {
		return false;
	}

	size_t used = 0;
	out[used++] = '/';

	for (const char *p = raw; *p;) {
		while (*p == '/') {
			p++; // doubled slashes are one, as everywhere else
		}
		if (!*p) {
			break;
		}

		const char *start = p;
		while (*p && *p != '/') {
			p++;
		}
		size_t len = (size_t)(p - start);

		if (len == 1 && start[0] == '.') {
			continue;
		}
		if (len == 2 && start[0] == '.' && start[1] == '.') {
			return false;
		}

		if (used > 1) {
			if (used + 1 >= size) {
				return false;
			}
			out[used++] = '/';
		}
		if (used + len >= size) {
			return false;
		}

		memcpy(out + used, start, len);
		used += len;
	}

	out[used] = '\0';
	return true;
}

// The directory above a virtual path. CDUP cannot go through virtual_path()
// with "..", because ".." is exactly what that refuses.
static void virtual_parent(const char *virt, char *out, size_t size) {
	snprintf(out, size, "%s", virt);

	char *slash = strrchr(out, '/');
	if (slash && slash != out) {
		*slash = '\0';
	} else {
		out[1] = '\0';
	}
}

// ---------------------------------------------------------------------------
// listings
// ---------------------------------------------------------------------------

// English month names, from a table rather than from strftime("%b"): the
// listing format is a fixed string every client parses, and it must not follow
// whatever locale the rest of the process happens to be in.
static const char *const months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
									 "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

static void list_date(char *out, size_t size, time_t when) {
	struct tm tm;

	if (!localtime_r(&when, &tm) || tm.tm_mon < 0 || tm.tm_mon > 11) {
		snprintf(out, size, "%s", "Jan  1 00:00");
		return;
	}

	// `Jan  5 14:03`, which is what ls prints: the day is two wide, padded
	// with a space.
	snprintf(out, size, "%s %2d %02d:%02d", months[tm.tm_mon], tm.tm_mday, tm.tm_hour, tm.tm_min);
}

// `YYYYMMDDHHMMSS`, UTC, which is what RFC 3659 says a modify time is.
static void machine_date(char *out, size_t size, time_t when) {
	struct tm tm;

	if (!gmtime_r(&when, &tm)) {
		snprintf(out, size, "%s", "19700101000000");
		return;
	}

	snprintf(out, size, "%04d%02d%02d%02d%02d%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
			 tm.tm_min, tm.tm_sec);
}

// One line of a listing. The long form is the canonical Unix one --
// `-rw-r--r-- 1 root root 4021 Jan  5 14:03 Track.flac` -- because that is what
// every client and every file manager's FTP browser already parses, and the
// machine form is RFC 3659's, for the clients that prefer it.
static int format_entry(char *out, size_t size, const char *name, const struct stat *info, listing_t kind) {
	bool dir = S_ISDIR(info->st_mode);
	char when[32];

	switch (kind) {
	case LIST_NAMES:
		return snprintf(out, size, "%s\r\n", name);

	case LIST_MACHINE:
		machine_date(when, sizeof(when), info->st_mtime);
		return snprintf(out, size, "type=%s;size=%lld;modify=%s; %s\r\n", dir ? "dir" : "file",
						(long long)info->st_size, when, name);

	case LIST_LONG:
	default:
		list_date(when, sizeof(when), info->st_mtime);
		return snprintf(out, size, "%c%s 1 root root %lld %s %s\r\n", dir ? 'd' : '-',
						dir ? "rwxr-xr-x" : "rw-r--r--", (long long)info->st_size, when, name);
	}
}

// LIST, NLST or MLSD over the data connection. `target` is a virtual path,
// already normalised; a file is listed as itself, which is what `LIST <file>`
// asks for.
static void do_listing(session_t *s, const char *target, listing_t kind) {
	char path[PATH_MAX];
	struct stat info;

	if (!physical(target, path, sizeof(path))) {
		reply(s, "550 No such file or directory");
		return;
	}

	// Whether it is a file or a directory is settled before the data
	// connection: a client that asked for something that is not there gets a
	// 550, not a 150 followed by another refusal.
	if (stat(path, &info) != 0) {
		reply(s, "550 No such file or directory");
		return;
	}

	int fd = data_begin(s, "Here comes the directory listing");
	if (fd < 0) {
		return; // data_begin has answered
	}

	int result = 0; // 0 complete, -1 the client went away, -2 the card did not answer
	char line[PATH_MAX + 128];

	if (!S_ISDIR(info.st_mode)) {
		const char *name = strrchr(target, '/');
		name = (name && name[1]) ? name + 1 : target;

		int n = format_entry(line, sizeof(line), name, &info, kind);
		if (n <= 0 || n >= (int)sizeof(line) || !send_all(fd, line, (size_t)n)) {
			result = -1;
		}
	} else {
		// The card lock is around the transfer only -- one listing here -- and
		// never around a session or around waiting for the client.
		storage_card_lock();

		DIR *dir = opendir(path);
		if (!dir) {
			result = -2;
		} else {
			struct dirent *entry;

			while (result == 0 && !stopping && (entry = readdir(dir)) != NULL) {
				// Hidden files are listed like any other: this is the card, and
				// a file manager that cannot see .nomedia is a worse answer
				// than one that can.
				if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
					continue;
				}

				char full[PATH_MAX];
				if (snprintf(full, sizeof(full), "%s/%s", path, entry->d_name) >= (int)sizeof(full)) {
					continue;
				}

				struct stat entry_info;
				if (lstat(full, &entry_info) != 0) {
					continue; // vanished between readdir and here
				}

				int n = format_entry(line, sizeof(line), entry->d_name, &entry_info, kind);
				if (n <= 0 || n >= (int)sizeof(line)) {
					continue; // a name too long for the transport cannot be sent
				}

				if (!send_all(fd, line, (size_t)n)) {
					result = -1;
				}
			}

			closedir(dir);
		}

		storage_card_unlock();
	}

	close(fd);

	if (result == 0) {
		reply(s, "226 Transfer complete");
	} else if (result == -1) {
		reply(s, "426 Connection closed; transfer aborted");
	} else {
		reply(s, "451 Requested action aborted: local error in processing");
	}
}

// ---------------------------------------------------------------------------
// transfers
// ---------------------------------------------------------------------------

// RETR. REST is the offset the client asked to restart at, and it is spent here
// whether the transfer happens or not: it belongs to one RETR, not to a
// session.
static void do_retr(session_t *s, const char *arg) {
	char virt[PATH_MAX];
	char path[PATH_MAX];

	int offset = s->rest;
	s->rest = 0;

	if (!virtual_path(s, arg, virt, sizeof(virt))) {
		reply(s, "550 Invalid path");
		return;
	}

	if (!physical(virt, path, sizeof(path))) {
		reply(s, "550 No such file");
		return;
	}

	int file = open(path, O_RDONLY);
	if (file < 0) {
		reply(s, "550 Cannot open the file: %s", strerror(errno));
		return;
	}

	struct stat info;
	if (fstat(file, &info) != 0 || !S_ISREG(info.st_mode)) {
		close(file);
		reply(s, "550 Not a regular file");
		return;
	}

	if (offset > 0 && lseek(file, (off_t)offset, SEEK_SET) < 0) {
		close(file);
		reply(s, "550 Cannot restart at that offset");
		return;
	}

	int fd = data_begin(s, "Opening BINARY mode data connection");
	if (fd < 0) {
		close(file);
		return;
	}

	int result = 0;

	storage_card_lock();

	for (;;) {
		if (stopping) {
			result = -1;
			break;
		}

		ssize_t got = read(file, s->buf, sizeof(s->buf));
		if (got < 0) {
			if (errno == EINTR) {
				continue;
			}
			result = -2;
			break;
		}
		if (got == 0) {
			break;
		}

		if (!send_all(fd, s->buf, (size_t)got)) {
			result = -1;
			break;
		}
	}

	storage_card_unlock();

	close(fd);
	close(file);

	if (result == 0) {
		reply(s, "226 Transfer complete");
	} else if (result == -1) {
		reply(s, "426 Connection closed; transfer aborted");
	} else {
		reply(s, "451 Requested action aborted: local error in processing");
	}
}

// STOR and APPE.
//
// An existing file is written through the path it resolved to; a new one is
// placed in the parent that resolved, with a leaf that has been checked. Either
// way what is opened is inside the root.
static void do_store(session_t *s, const char *arg, bool append) {
	char virt[PATH_MAX];
	char path[PATH_MAX];
	char leaf[NAME_MAX + 1];

	int offset = s->rest;
	s->rest = 0;

	if (!virtual_path(s, arg, virt, sizeof(virt))) {
		reply(s, "550 Invalid path");
		return;
	}

	// An existing file (or a symlink that resolves inside the root) first; the
	// parent when it is a new one.
	if (!physical(virt, path, sizeof(path)) && !physical_target(virt, path, sizeof(path), leaf, sizeof(leaf))) {
		reply(s, "550 Cannot create the file");
		return;
	}

	// A leaf that is a symlink is never written through. realpath() above has
	// already refused the ones that lead out of the root; a *dangling* one would
	// pass that check and then be created wherever it points, which is the one
	// way out of the root this server could otherwise be talked into.
	struct stat existing;
	if (lstat(path, &existing) == 0 && S_ISLNK(existing.st_mode)) {
		reply(s, "550 Not a regular file");
		return;
	}

	int flags = O_WRONLY | O_CREAT;
	if (!append && offset == 0) {
		flags |= O_TRUNC; // a plain STOR replaces; a REST-ed one writes into it
	}

	int file = open(path, flags, 0644);
	if (file < 0) {
		reply(s, "550 Cannot create the file: %s", strerror(errno));
		return;
	}

	off_t at = 0;
	if (append) {
		at = lseek(file, 0, SEEK_END);
	} else if (offset > 0) {
		at = (off_t)offset;
	}
	if (at < 0 || lseek(file, at, SEEK_SET) < 0) {
		close(file);
		reply(s, "550 Cannot position the file");
		return;
	}

	int fd = data_begin(s, "Ok to send data");
	if (fd < 0) {
		close(file);
		return;
	}

	int result = 0;

	storage_card_lock();

	for (;;) {
		if (stopping) {
			result = -1;
			break;
		}

		ssize_t got = recv(fd, s->buf, sizeof(s->buf), 0);
		if (got < 0) {
			if (errno == EINTR) {
				continue;
			}
			result = -1;
			break;
		}
		if (got == 0) {
			break; // the client said it is done
		}

		if (!write_all(file, s->buf, (size_t)got)) {
			result = -2;
			break;
		}
	}

	// On the card and not only in the page cache: the 226 below is the client's
	// permission to unplug and walk away, and without this the last of an
	// upload can still be in memory when the power goes.
	if (result == 0 && fsync(file) != 0) {
		result = -2;
	}

	storage_card_unlock();

	close(fd);
	if (close(file) != 0 && result == 0) {
		result = -2;
	}

	if (result == 0) {
		reply(s, "226 Transfer complete");
	} else if (result == -1) {
		reply(s, "426 Connection closed; transfer aborted");
	} else {
		reply(s, "451 Requested action aborted: local error in processing");
	}
}

// ---------------------------------------------------------------------------
// the commands that touch the card and nothing else
// ---------------------------------------------------------------------------

static void do_cwd(session_t *s, const char *virt) {
	char path[PATH_MAX];
	struct stat info;

	if (!physical(virt, path, sizeof(path)) || stat(path, &info) != 0 || !S_ISDIR(info.st_mode)) {
		reply(s, "550 Not a directory");
		return;
	}

	snprintf(s->cwd, sizeof(s->cwd), "%s", virt);
	reply(s, "250 Directory changed to %s", s->cwd);
}

static void do_size(session_t *s, const char *arg) {
	char virt[PATH_MAX];
	char path[PATH_MAX];
	struct stat info;

	if (!virtual_path(s, arg, virt, sizeof(virt)) || !physical(virt, path, sizeof(path)) || stat(path, &info) != 0 ||
		!S_ISREG(info.st_mode)) {
		reply(s, "550 Not a regular file");
		return;
	}

	reply(s, "213 %lld", (long long)info.st_size);
}

static void do_mdtm(session_t *s, const char *arg) {
	char virt[PATH_MAX];
	char path[PATH_MAX];
	char when[32];
	struct stat info;

	if (!virtual_path(s, arg, virt, sizeof(virt)) || !physical(virt, path, sizeof(path)) || stat(path, &info) != 0) {
		reply(s, "550 No such file or directory");
		return;
	}

	machine_date(when, sizeof(when), info.st_mtime);
	reply(s, "213 %s", when);
}

static void do_dele(session_t *s, const char *arg) {
	char virt[PATH_MAX];
	char path[PATH_MAX];
	struct stat info;

	if (!virtual_path(s, arg, virt, sizeof(virt)) || !physical(virt, path, sizeof(path)) || stat(path, &info) != 0) {
		reply(s, "550 No such file or directory");
		return;
	}

	if (S_ISDIR(info.st_mode)) {
		reply(s, "550 Is a directory");
		return;
	}

	if (unlink(path) != 0) {
		reply(s, "550 Cannot delete: %s", strerror(errno));
		return;
	}

	reply(s, "250 File deleted");
}

static void do_mkd(session_t *s, const char *arg) {
	char virt[PATH_MAX];
	char path[PATH_MAX];
	char leaf[NAME_MAX + 1];

	if (!virtual_path(s, arg, virt, sizeof(virt)) || !physical_target(virt, path, sizeof(path), leaf, sizeof(leaf))) {
		reply(s, "550 Cannot create the directory");
		return;
	}

	if (mkdir(path, 0777) != 0) {
		reply(s, "550 Cannot create the directory: %s", strerror(errno));
		return;
	}

	reply(s, "257 \"%s\" created", virt);
}

static void do_rmd(session_t *s, const char *arg) {
	char virt[PATH_MAX];
	char path[PATH_MAX];

	if (!virtual_path(s, arg, virt, sizeof(virt)) || strcmp(virt, "/") == 0 || !physical(virt, path, sizeof(path))) {
		reply(s, "550 No such directory");
		return;
	}

	if (rmdir(path) != 0) {
		reply(s, "550 Cannot remove the directory: %s", strerror(errno));
		return;
	}

	reply(s, "250 Directory removed");
}

static void do_rename_from(session_t *s, const char *arg) {
	char virt[PATH_MAX];
	char path[PATH_MAX];
	struct stat info;

	s->rename_from[0] = '\0';

	if (!virtual_path(s, arg, virt, sizeof(virt)) || !physical(virt, path, sizeof(path)) || stat(path, &info) != 0) {
		reply(s, "550 No such file or directory");
		return;
	}

	snprintf(s->rename_from, sizeof(s->rename_from), "%s", virt);
	reply(s, "350 Ready for the destination name");
}

static void do_rename_to(session_t *s, const char *arg) {
	char from[PATH_MAX];
	char virt[PATH_MAX];
	char path[PATH_MAX];
	char leaf[NAME_MAX + 1];

	if (!s->rename_from[0]) {
		reply(s, "503 RNFR first");
		return;
	}

	if (!virtual_path(s, arg, virt, sizeof(virt))) {
		s->rename_from[0] = '\0';
		reply(s, "550 Invalid path");
		return;
	}

	bool have_from = physical(s->rename_from, from, sizeof(from));
	s->rename_from[0] = '\0'; // one RNFR is one RNTO, whatever happens

	if (!have_from) {
		reply(s, "550 The source is gone");
		return;
	}

	// A rename onto an existing file writes through it, the same rule as a
	// download; a rename to a new name is placed in the parent that resolved.
	if (!physical(virt, path, sizeof(path)) && !physical_target(virt, path, sizeof(path), leaf, sizeof(leaf))) {
		reply(s, "550 Cannot rename to there");
		return;
	}

	if (rename(from, path) != 0) {
		reply(s, "550 Cannot rename: %s", strerror(errno));
		return;
	}

	reply(s, "250 Renamed");
}

// ---------------------------------------------------------------------------
// the command loop
// ---------------------------------------------------------------------------

// Whether a command reads or writes the card, and so has to be refused when
// there is no card. The rest -- the login, the feature list, PASV, TYPE and the
// working directory -- are about this session and nothing else.
static bool needs_card(const char *verb) {
	static const char *const verbs[] = {"LIST", "NLST",	 "MLSD", "RETR", "STOR", "APPE", "SIZE",
										"MDTM", "DELE", "MKD",  "RMD",  "RNFR", "RNTO", "CWD",
										"XCWD", "CDUP", "XCUP"};

	for (unsigned i = 0; i < sizeof(verbs) / sizeof(verbs[0]); i++) {
		if (strcmp(verb, verbs[i]) == 0) {
			return true;
		}
	}

	return false;
}

// Reads one command line. False when the client went away, when the socket
// timed out, or when the server is stopping -- all of which end the session.
static bool read_line(session_t *s, char *out, size_t size) {
	for (;;) {
		char *newline = memchr(s->in + s->in_pos, '\n', s->in_len - s->in_pos);
		if (newline) {
			size_t len = (size_t)(newline - (s->in + s->in_pos));
			size_t used = len < size - 1 ? len : size - 1;

			memcpy(out, s->in + s->in_pos, used);
			out[used] = '\0';
			if (used > 0 && out[used - 1] == '\r') {
				out[used - 1] = '\0';
			}

			s->in_pos += len + 1;
			return true;
		}

		// Whatever is left without a newline moves to the front, so the next
		// read has the whole buffer to fill.
		if (s->in_pos > 0) {
			memmove(s->in, s->in + s->in_pos, s->in_len - s->in_pos);
			s->in_len -= s->in_pos;
			s->in_pos = 0;
		}

		if (s->in_len >= sizeof(s->in)) {
			// A line this long is not a command. Throw it away rather than
			// spend the session on it.
			s->in_len = 0;
			reply(s, "500 Command line too long");
			continue;
		}

		if (stopping) {
			return false;
		}

		ssize_t got = recv(s->ctrl, s->in + s->in_len, sizeof(s->in) - s->in_len, 0);
		if (got < 0) {
			if (errno == EINTR) {
				continue;
			}
			return false;
		}
		if (got == 0) {
			return false;
		}

		s->in_len += (size_t)got;
	}
}

// Answers one command. False when the session is over (QUIT).
static bool handle_command(session_t *s, char *line) {
	char *arg = strchr(line, ' ');
	if (arg) {
		*arg++ = '\0';
		while (*arg == ' ') {
			arg++;
		}
	} else {
		arg = line + strlen(line); // empty, never NULL: every handler takes it
	}

	// The verb, and only the verb: a path keeps the case the client sent,
	// because the card does.
	for (char *p = line; *p; p++) {
		*p = (char)toupper((unsigned char)*p);
	}

	// Asked per command, not once per session: a card can be pulled while a
	// client sits connected, and a USB export takes it away the same way.
	if (needs_card(line) && !card_ready()) {
		reply(s, "421 Service not available: the card is not there");
		return false;
	}

	char virt[PATH_MAX];

	if (strcmp(line, "USER") == 0) {
		// Anonymous. The name is not looked at, which is what "anonymous" means
		// here; the password is not looked at either, so a client that sends an
		// email address as its password is doing the right thing and so is one
		// that sends nothing.
		reply(s, "331 Anonymous login ok, send an email address as the password");
	} else if (strcmp(line, "PASS") == 0) {
		reply(s, "230 Anonymous login ok");
	} else if (strcmp(line, "SYST") == 0) {
		reply(s, "215 UNIX Type: L8");
	} else if (strcmp(line, "FEAT") == 0) {
		// Only what is really there. EPRT and PORT are missing on purpose: this
		// server is passive only and says so when it is asked for them.
		reply(s, "211-Features:");
		reply(s, " EPSV");
		reply(s, " MDTM");
		reply(s, " MLSD");
		reply(s, " PASV");
		reply(s, " REST STREAM");
		reply(s, " SIZE");
		reply(s, " TVFS");
		reply(s, " UTF8");
		reply(s, "211 End");
	} else if (strcmp(line, "OPTS") == 0) {
		if (strncasecmp(arg, "UTF8", 4) == 0) {
			// Nothing to switch: names are bytes here, passed through, and the
			// card writes them back as they were given.
			reply(s, "200 UTF8 mode enabled");
		} else {
			reply(s, "501 Option not understood");
		}
	} else if (strcmp(line, "PWD") == 0 || strcmp(line, "XPWD") == 0) {
		reply(s, "257 \"%s\" is the current directory", s->cwd);
	} else if (strcmp(line, "CWD") == 0 || strcmp(line, "XCWD") == 0) {
		if (virtual_path(s, arg, virt, sizeof(virt))) {
			do_cwd(s, virt);
		} else {
			reply(s, "550 Invalid path");
		}
	} else if (strcmp(line, "CDUP") == 0 || strcmp(line, "XCUP") == 0) {
		virtual_parent(s->cwd, virt, sizeof(virt));
		do_cwd(s, virt);
	} else if (strcmp(line, "TYPE") == 0) {
		// Accepted and ignored: everything here is binary. A client that asks
		// for ASCII gets a 200 and binary, which is what every client on a
		// card full of music wants anyway.
		if (toupper((unsigned char)arg[0]) == 'A' || toupper((unsigned char)arg[0]) == 'I' ||
			toupper((unsigned char)arg[0]) == 'L') {
			reply(s, "200 Type set to BINARY");
		} else {
			reply(s, "504 Type not supported");
		}
	} else if (strcmp(line, "MODE") == 0) {
		if (toupper((unsigned char)arg[0]) == 'S') {
			reply(s, "200 Mode set to STREAM");
		} else {
			reply(s, "504 Mode not supported");
		}
	} else if (strcmp(line, "STRU") == 0) {
		if (toupper((unsigned char)arg[0]) == 'F') {
			reply(s, "200 Structure set to FILE");
		} else {
			reply(s, "504 Structure not supported");
		}
	} else if (strcmp(line, "NOOP") == 0) {
		reply(s, "200 NOOP ok");
	} else if (strcmp(line, "PASV") == 0) {
		if (!passive_open(s)) {
			reply(s, "425 Cannot open a passive connection");
			return true;
		}

		// The address is the one this control connection arrived on: a client on
		// the Wi-Fi is told the Wi-Fi address, and never 0.0.0.0, which some
		// clients answer by connecting to themselves.
		struct sockaddr_in local;
		socklen_t len = sizeof(local);
		char dotted[INET_ADDRSTRLEN];
		if (getsockname(s->ctrl, (struct sockaddr *)&local, &len) != 0 || local.sin_addr.s_addr == 0 ||
			!inet_ntop(AF_INET, &local.sin_addr, dotted, sizeof(dotted))) {
			passive_close(s);
			reply(s, "425 Cannot open a passive connection");
			return true;
		}

		// 227 carries the address as four decimal bytes, which is the dotted
		// quad with the dots spelled out.
		for (char *p = dotted; *p; p++) {
			if (*p == '.') {
				*p = ',';
			}
		}

		reply(s, "227 Entering Passive Mode (%s,%u,%u)", dotted, (unsigned)(s->data_port >> 8),
			  (unsigned)(s->data_port & 0xFF));
	} else if (strcmp(line, "EPSV") == 0) {
		if (arg[0] && strcasecmp(arg, "ALL") != 0 && strcmp(arg, "1") != 0) {
			// 2 is IPv6, which this server does not do; anything else is not a
			// protocol at all.
			reply(s, "522 Network protocol not supported, use (1)");
			return true;
		}
		if (!passive_open(s)) {
			reply(s, "425 Cannot open a passive connection");
			return true;
		}
		reply(s, "229 Entering Extended Passive Mode (|||%d|)", s->data_port);
	} else if (strcmp(line, "PORT") == 0 || strcmp(line, "EPRT") == 0) {
		// Active mode is not implemented: it means this process opening a
		// connection to an address the client names, from a server running as
		// root. Passive is the one to have.
		reply(s, "502 Active mode is not supported; use PASV or EPSV");
	} else if (strcmp(line, "LIST") == 0 || strcmp(line, "NLST") == 0 || strcmp(line, "MLSD") == 0) {
		// `LIST -la`, `LIST -a <path>`, `LIST <path>`, and the path may have
		// spaces in it: the flags are the words that start with '-', and the
		// rest is the path.
		const char *target = arg;
		for (;;) {
			while (*target == ' ') {
				target++;
			}
			if (*target != '-') {
				break;
			}
			const char *end = strchr(target, ' ');
			if (!end) {
				target = ""; // flags and nothing else: the working directory
				break;
			}
			target = end;
		}
		while (*target == ' ') {
			target++;
		}

		listing_t kind = strcmp(line, "NLST") == 0 ? LIST_NAMES : (strcmp(line, "MLSD") == 0 ? LIST_MACHINE : LIST_LONG);

		if (virtual_path(s, target, virt, sizeof(virt))) {
			do_listing(s, virt, kind);
		} else {
			reply(s, "550 Invalid path");
		}
	} else if (strcmp(line, "RETR") == 0) {
		do_retr(s, arg);
	} else if (strcmp(line, "STOR") == 0) {
		do_store(s, arg, false);
	} else if (strcmp(line, "APPE") == 0) {
		do_store(s, arg, true);
	} else if (strcmp(line, "REST") == 0) {
		char *end = NULL;
		long offset = strtol(arg, &end, 10);
		if (end == arg || (end && *end) || offset < 0 || offset > INT_MAX) {
			reply(s, "501 Restart offset not understood");
		} else {
			s->rest = (int)offset;
			reply(s, "350 Restarting at %ld. Send STOR or RETR to start the transfer", offset);
		}
	} else if (strcmp(line, "SIZE") == 0) {
		do_size(s, arg);
	} else if (strcmp(line, "MDTM") == 0) {
		do_mdtm(s, arg);
	} else if (strcmp(line, "DELE") == 0) {
		do_dele(s, arg);
	} else if (strcmp(line, "MKD") == 0) {
		do_mkd(s, arg);
	} else if (strcmp(line, "RMD") == 0) {
		do_rmd(s, arg);
	} else if (strcmp(line, "RNFR") == 0) {
		do_rename_from(s, arg);
	} else if (strcmp(line, "RNTO") == 0) {
		do_rename_to(s, arg);
	} else if (strcmp(line, "ABOR") == 0) {
		// Nothing is ever in flight while a command is being read: a transfer
		// happens inside the command that asked for it. So there is nothing to
		// stop, and the answer is the one a client expects.
		reply(s, "226 ABOR command successful");
	} else if (strcmp(line, "STAT") == 0) {
		reply(s, "211-FTP server status:");
		reply(s, " Connected");
		reply(s, " TYPE: BINARY");
		reply(s, " CWD: %s", s->cwd);
		reply(s, "211 End of status");
	} else if (strcmp(line, "AUTH") == 0) {
		// No TLS: the radio is a home network, anonymous access is the feature,
		// and a self-signed certificate would be turned off anyway.
		reply(s, "502 AUTH is not supported");
	} else if (strcmp(line, "QUIT") == 0) {
		reply(s, "221 Goodbye");
		return false;
	} else {
		reply(s, "502 Command not implemented");
	}

	return true;
}

// ---------------------------------------------------------------------------
// one session
// ---------------------------------------------------------------------------

static void session_retire(session_t *s) {
	passive_close(s);

	// Shut down as well as close: a client may still be sending, and the close
	// on its own would leave the descriptor in the table until the kernel gives
	// up.
	shutdown(s->ctrl, SHUT_RDWR);
	close(s->ctrl);

	// The slot goes first: ftpserver_stop() walks the table and must never find
	// a pointer to something that has been freed.
	pthread_mutex_lock(&sessions_lock);
	for (int i = 0; i < FTP_MAX_SESSIONS; i++) {
		if (sessions[i] == s) {
			sessions[i] = NULL;
		}
	}
	pthread_mutex_unlock(&sessions_lock);

	free(s);
}

static void *session_thread(void *arg) {
	session_t *s = arg;

	snprintf(s->cwd, sizeof(s->cwd), "/");
	s->rename_from[0] = '\0';

	char peer[64];
	peer_text(s->ctrl, peer, sizeof(peer));

	// The card can go between the accept and here, so it is asked again.
	bool keep = false;
	if (!card_ready()) {
		reply(s, "421 Service not available: the card is not there");
	} else {
		printf("ftpserver: %s connected\n", peer);
		keep = reply(s, "220 morpthis FTP server ready");
	}

	char line[FTP_LINE];

	while (keep && !stopping) {
		if (!read_line(s, line, sizeof(line))) {
			break;
		}
		keep = handle_command(s, line);
	}

	if (keep && stopping) {
		reply(s, "421 Service shutting down");
	}

	printf("ftpserver: %s disconnected\n", peer);
	session_retire(s);
	return NULL;
}

// ---------------------------------------------------------------------------
// the accept loop
// ---------------------------------------------------------------------------

static void *accept_thread(void *arg) {
	(void)arg;

	while (!stopping) {
		// Polled rather than accepted outright, so the stop flag is looked at
		// five times a second instead of whenever the next client turns up.
		struct pollfd waiting;
		waiting.fd = listen_fd;
		waiting.events = POLLIN;
		waiting.revents = 0;

		if (poll(&waiting, 1, 200) <= 0) {
			continue; // a timeout, or a signal: go round and look at the flag
		}

		int fd = accept(listen_fd, NULL, NULL);
		if (fd < 0) {
			if (errno == EINTR || errno == ECONNABORTED) {
				continue;
			}
			if (stopping) {
				break;
			}
			// Out of descriptors for a moment, most likely. Back off rather
			// than spin.
			usleep(20 * 1000);
			continue;
		}

		set_timeouts(fd);

		if (!card_ready()) {
			refuse(fd, "421 Service not available: the card is not there");
			close(fd);
			continue;
		}

		session_t *s = calloc(1, sizeof(*s));
		if (!s) {
			refuse(fd, "421 Out of memory");
			close(fd);
			continue;
		}

		s->ctrl = fd;
		s->data = -1;

		pthread_mutex_lock(&sessions_lock);
		int slot = -1;
		for (int i = 0; i < FTP_MAX_SESSIONS; i++) {
			if (!sessions[i]) {
				slot = i;
				break;
			}
		}
		if (slot >= 0) {
			sessions[slot] = s;
		}
		pthread_mutex_unlock(&sessions_lock);

		if (slot < 0) {
			refuse(fd, "421 Too many connections");
			close(fd);
			free(s);
			continue;
		}

		pthread_t thread;
		// A session is a few path buffers and a 32 KB transfer buffer that
		// lives on the heap; the default 8 MB stack is virtual memory this
		// device cannot spare four of.
		pthread_attr_t attr;
		pthread_attr_init(&attr);
		pthread_attr_setstacksize(&attr, 256 * 1024);
		int created = pthread_create(&thread, &attr, session_thread, s);
		pthread_attr_destroy(&attr);
		if (created != 0) {
			// Nothing to hand the session to: let the slot go before the
			// client's socket does.
			pthread_mutex_lock(&sessions_lock);
			sessions[slot] = NULL;
			pthread_mutex_unlock(&sessions_lock);

			refuse(fd, "421 Cannot start a session");
			close(fd);
			free(s);
			continue;
		}
		pthread_detach(thread);
	}

	close(listen_fd);
	listen_fd = -1;
	accept_alive = false;

	return NULL;
}

// ---------------------------------------------------------------------------
// public
// ---------------------------------------------------------------------------

bool ftpserver_start(const char *root, int port) {
	if (!root || !root[0]) {
		printf("ftpserver: there is no card to serve\n");
		return false;
	}

	pthread_mutex_lock(&server_lock);

	if (running) {
		pthread_mutex_unlock(&server_lock);
		return true; // already up; nothing to do
	}
	if (accept_alive) {
		// The last stop has not finished. Opening a second listener while its
		// thread still polls the same variable is a way to end up with two.
		printf("ftpserver: the previous server has not finished stopping\n");
		pthread_mutex_unlock(&server_lock);
		return false;
	}

	char real[PATH_MAX];
	if (!realpath(root, real)) {
		printf("ftpserver: cannot resolve %s: %s\n", root, strerror(errno));
		pthread_mutex_unlock(&server_lock);
		return false;
	}
	snprintf(root_path, sizeof(root_path), "%s", real);

	if (port <= 0 || port > 65535) {
		port = FTP_PORT_DEFAULT;
	}
	listen_port = port;

	listen_fd = socket(AF_INET, SOCK_STREAM, 0);
	if (listen_fd < 0) {
		printf("ftpserver: cannot create a socket: %s\n", strerror(errno));
		root_path[0] = '\0';
		pthread_mutex_unlock(&server_lock);
		return false;
	}

	int on = 1;
	setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_ANY);
	addr.sin_port = htons((uint16_t)port);

	if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(listen_fd, 8) != 0) {
		printf("ftpserver: cannot serve port %d: %s\n", port, strerror(errno));
		close(listen_fd);
		listen_fd = -1;
		root_path[0] = '\0';
		pthread_mutex_unlock(&server_lock);
		return false;
	}

	stopping = false;
	accept_alive = true;
	running = true;

	pthread_t thread;
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 128 * 1024);
	int created = pthread_create(&thread, &attr, accept_thread, NULL);
	pthread_attr_destroy(&attr);
	if (created != 0) {
		printf("ftpserver: cannot start the accept thread\n");
		close(listen_fd);
		listen_fd = -1;
		accept_alive = false;
		running = false;
		root_path[0] = '\0';
		pthread_mutex_unlock(&server_lock);
		return false;
	}
	pthread_detach(thread);

	pthread_mutex_unlock(&server_lock);

	printf("ftpserver: serving %s on port %d, anonymous, passive\n", root_path, port);
	return true;
}

void ftpserver_stop(void) {
	pthread_mutex_lock(&server_lock);
	if (!running) {
		pthread_mutex_unlock(&server_lock);
		return;
	}
	stopping = true;
	pthread_mutex_unlock(&server_lock);

	// The sessions first: each is sitting in recv() on its control socket, and
	// the shutdown is what wakes it. Their own threads close everything they
	// hold, which is why nothing here touches a session's descriptors.
	pthread_mutex_lock(&sessions_lock);
	for (int i = 0; i < FTP_MAX_SESSIONS; i++) {
		if (sessions[i]) {
			shutdown(sessions[i]->ctrl, SHUT_RDWR);
		}
	}
	pthread_mutex_unlock(&sessions_lock);

	// Then the accept loop, which notices the flag within one poll interval and
	// closes the listener itself.
	for (int waited = 0; accept_alive && waited < FTP_STOP_WAIT_MS; waited += 50) {
		usleep(50 * 1000);
	}

	// A thread that slept through all of that is woken here. The close still
	// belongs to the thread: it is the one that opened it.
	if (accept_alive && listen_fd >= 0) {
		shutdown(listen_fd, SHUT_RDWR);

		for (int waited = 0; accept_alive && waited < 500; waited += 50) {
			usleep(50 * 1000);
		}
	}

	// And the sessions are detached, so their slots are what says they are
	// gone. A transfer that was in flight has been stopped at its next chunk.
	for (int waited = 0; waited < FTP_STOP_WAIT_MS; waited += 50) {
		bool busy = false;

		pthread_mutex_lock(&sessions_lock);
		for (int i = 0; i < FTP_MAX_SESSIONS; i++) {
			if (sessions[i]) {
				busy = true;
			}
		}
		pthread_mutex_unlock(&sessions_lock);

		if (!busy) {
			break;
		}
		usleep(50 * 1000);
	}

	pthread_mutex_lock(&server_lock);
	running = false;
	root_path[0] = '\0';
	pthread_mutex_unlock(&server_lock);

	printf("ftpserver: stopped\n");
}

bool ftpserver_running(void) { return running && accept_alive; }

int ftpserver_port(void) { return (running && accept_alive) ? listen_port : 0; }
