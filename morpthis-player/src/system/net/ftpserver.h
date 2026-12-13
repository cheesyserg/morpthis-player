#ifndef FTPSERVER_H
#define FTPSERVER_H

#include <stdbool.h>

// Wi-Fi transfer, done in process: an anonymous FTP server over the card.
//
// The firmware's own transfer stack -- thttpd, /usr/share/web and the six CGI
// programs, the udp_server beacon and the three cgic_* scripts -- is gone from
// this build (the packer takes it out of the rootfs). What replaces it is this:
// a server inside the player, so there is no page to copy into the writable
// partition, no bind mount to put the card where a compiled-in path expects it,
// no CGI, and no second process to watch.
//
// FTP rather than HTTP because the client is then a file manager instead of a
// browser: Windows Explorer, macOS Finder, Nautilus, Dolphin, FX File Explorer
// and every Android file manager speak it, and they upload whole folders with
// drag and drop. A browser needs the page, the page needs a server with an API
// of its own, and that API is six CGI programs this project does not own.
//
// Deliberately narrow:
//
//   IPv4 only, port 21 (the player runs as root, so the privileged port is
//   not a problem), anonymous -- any user name, any password, no accounts.
//   Passive transfers only; PORT and EPRT are answered 502, because active
//   mode means this process connects back to an address the client named,
//   which is a hole no one needs on a player.
//
//   One accept thread and one detached thread per control session, four
//   sessions at most. Blocking sockets with a socket timeout, so a client that
//   vanishes without closing costs a session slot for twenty seconds and
//   nothing more.
//
//   The card is the root, and the root is the only place anything is read or
//   written: every path is resolved and checked against it, which also catches
//   a symlink pointing out of it (FAT and exFAT have none, but the check is
//   two lines and it is the one that matters).
//
//   Nothing here calls into LVGL, and nothing here blocks the interface
//   thread: start and stop are called from the transfer page's own worker
//   (src/system/net/wifitransfer.c), the way the thttpd version was.

// Starts serving `root` -- the card's mount point, storage_sd_root() -- on
// `port` (21 when `port` is not a usable port).
//
// False when there is nothing to serve, when `root` cannot be resolved, or when
// the port cannot be bound: a second instance, or something else already on 21.
// Returns immediately; the accept loop and every session run on their own
// threads. Calling it while the server is already up is not an error and does
// nothing.
bool ftpserver_start(const char *root, int port);

// Stops serving. Shuts the listener down, shuts down every session socket -- a
// client in the middle of a transfer is dropped rather than waited for, and a
// half-written upload stays half-written, which is what the client's own
// restart is for -- and returns within a couple of seconds.
void ftpserver_stop(void);

// True while the listener is there. This is what the transfer page's switch
// shows, and what its watchdog watches.
bool ftpserver_running(void);

// The port being served, or 0 when the server is not running.
int ftpserver_port(void);

#endif /* FTPSERVER_H */
