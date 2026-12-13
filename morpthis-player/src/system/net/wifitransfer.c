#include "wifitransfer.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include <arpa/inet.h>

#include "src/system/net/ftpserver.h"
#include "src/system/net/mdns.h"
#include "src/system/device/system.h"
#include "src/system/net/wifi.h"

// The port the card is served on. 21 is where every FTP client looks, so the
// address on the screen is complete as it stands -- which is the whole reason
// for choosing the protocol. The player runs as root, so the privileged port is
// not a problem.
#define WT_PORT 21

// What the server answers to on the network: ftp://morpthis-transfer.local
//
// A .local name resolves to an address and carries no port, which is why the
// old HTTP version needed a second server on port 80 to make a typed URL work.
// FTP's port is implied, so the name is enough on its own.
#define WT_MDNS_NAME "morpthis-transfer"

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_enabled;

// ---------------------------------------------------------------------------
// up and down
//
// Both run on the worker thread wifitransfer_set_enabled() starts, the way the
// thttpd version did: nothing here touches the interface.
// ---------------------------------------------------------------------------

static void stop_server(void) {
	// The name first: a client that resolves it while the port is already shut
	// gets a connection refused either way, but this way nothing advertises a
	// service that is on its way out.
	mdns_stop();
	ftpserver_stop();
}

static void start_server(void) {
	const char *root = storage_sd_root();

	if (!root || !root[0]) {
		printf("wifitransfer: no card mounted; there is nothing to serve\n");
		return;
	}

	if (!ftpserver_start(root, WT_PORT)) {
		printf("wifitransfer: the FTP server did not start\n");
		return;
	}

	// And the name. Failing to publish it is not failing to serve: the address
	// still works, which is why the player's screen shows both.
	if (!mdns_start(WT_MDNS_NAME, WT_PORT)) {
		printf("wifitransfer: the server is up but %s.local is not published\n", WT_MDNS_NAME);
	}
}

static void apply(bool on) {
	pthread_mutex_lock(&lock);
	if (on) {
		start_server();
	} else {
		stop_server();
	}
	pthread_mutex_unlock(&lock);
}

static void *apply_thread(void *arg) {
	apply(arg != NULL);
	return NULL;
}

// ---------------------------------------------------------------------------
// public
// ---------------------------------------------------------------------------

bool wifitransfer_available(void) {
#ifdef HOST_BUILD
	// No card, no radio and no reason for a server: the simulator says the
	// feature is not there, which is what the page prints.
	return false;
#else
	const char *root = storage_sd_root();
	return root && root[0];
#endif
}

void wifitransfer_set_enabled(bool on) {
	g_enabled = on;

	// Turning off is always honoured, card or no card: the port has to be given
	// back whether or not there was ever anything to serve on it.
	if (on && !wifitransfer_available()) {
		return;
	}

	pthread_t thread;
	if (pthread_create(&thread, NULL, apply_thread, on ? (void *)1 : NULL) != 0) {
		apply(on); // no thread to be had: do it here rather than not at all
		return;
	}
	pthread_detach(thread);
}

bool wifitransfer_get_enabled(void) { return g_enabled; }

bool wifitransfer_running(void) { return ftpserver_running(); }

void wifitransfer_url(char *out, int size) {
	if (!out || size <= 0) {
		return;
	}
	out[0] = '\0';

	if (!mdns_running()) {
		return;
	}

	char host[80];
	mdns_hostname(host, sizeof(host));
	if (!host[0]) {
		return;
	}

	// No port: FTP's is 21, which is where a client goes when nothing is said.
	snprintf(out, (size_t)size, "ftp://%s", host);
}

void wifitransfer_address(char *out, int size) {
	if (!out || size <= 0) {
		return;
	}
	out[0] = '\0';

	// The kernel's answer rather than the supplicant's: a status poll that
	// lands mid-scan comes back with no address while the server is happily
	// serving on one.
	char ip[INET_ADDRSTRLEN];
	if (!wifi_interface_address(ip, sizeof(ip))) {
		return;
	}

	// Also without a port, for the same reason.
	snprintf(out, (size_t)size, "ftp://%s", ip);
}

void wifitransfer_watchdog(void) {
	if (!g_enabled || !wifitransfer_available()) {
		return;
	}

	// The name is watched as well as the server: mDNS re-joins the multicast
	// group when the address changes, and a thread that gave up would otherwise
	// leave the address as the only way in.
	if (ftpserver_running() && mdns_running()) {
		return;
	}

	printf("wifitransfer: the server or its name went away; starting it again\n");
	wifitransfer_set_enabled(true);
}
