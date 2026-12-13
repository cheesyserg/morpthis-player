#ifndef WIFITRANSFER_H
#define WIFITRANSFER_H

#include <stdbool.h>

// Wi-Fi transfer: the microSD, reachable from a file manager on the same
// network, for dropping music onto the player without unplugging anything.
//
// This is the stock player's own feature, but not its implementation. The
// firmware's version is thttpd and a web page served out of the userdata
// partition, driven by cgic_enable/cgic_disable and announced by a UDP beacon
// on port 4399 for HiBy's phone app. None of that is used here any more: the
// page, the six CGI programs behind it and the beacon are gone from the image
// (morpthis-packer takes them out of the rootfs), and the card is served by
// this player's own anonymous FTP server instead -- src/system/net/ftpserver.c,
// port 21, passive, no accounts.
//
// FTP rather than HTTP because the client is then the file manager already on
// the phone or the desktop, which uploads whole folders by drag and drop. No
// page to copy, no fonts to link, no bind mount to put the card where a CGI's
// compiled-in path expects it, and nothing to keep in step with a firmware
// build.
//
// What is left here is the part the interface talks to: the switch, what the
// page prints, and the watchdog. Everything else is in ftpserver.c and
// mdns.c.

// True when this build can offer the feature at all: never on the host build,
// otherwise when there is a card mounted to serve. A card that is missing, or
// that was pulled, makes the page say so instead of offering a switch that
// cannot do anything.
bool wifitransfer_available(void);

// Starts or stops the server. Returns immediately: the work happens on a
// detached thread, because starting the server means binding a port and putting
// the passive listeners together, and stopping it means waiting for clients to
// let go -- neither of which belongs on the interface thread.
void wifitransfer_set_enabled(bool on);

// What was last asked for.
bool wifitransfer_get_enabled(void);

// Whether the server is actually there right now. This is what the page should
// believe, not the flag above.
bool wifitransfer_running(void);

// The name to type into the client -- "ftp://morpthis-transfer.local" -- or an
// empty string when the responder that publishes it is not up.
//
// This is the one to show first. It is published over mDNS (src/system/net/mdns.c,
// which the firmware has no equivalent of) and points at port 21, which is
// where FTP clients look anyway, so nothing has to be typed after it.
void wifitransfer_url(char *out, int size);

// The address, "ftp://192.168.1.42", or an empty string when there is no Wi-Fi
// address to build it from.
//
// Worth showing alongside the name rather than instead of it: Chrome and Firefox
// on Android do not resolve .local at all, and an Android phone is exactly the
// thing someone sends songs from. Both work; the name is just nicer to type.
void wifitransfer_address(char *out, int size);

// Puts the server back if it has gone away, and the mDNS name with it. Call it
// on the sort of cadence the transfer page's own poll uses. Does nothing when
// the feature is off.
void wifitransfer_watchdog(void);

#endif /* WIFITRANSFER_H */
