#ifndef ADB_H
#define ADB_H

#include <stdbool.h>

// ADB on/off.
//
// On this firmware ADB is not started by the boot sequence: /etc/init.d/rcS
// only runs the S?? scripts, and the adb service is a T?? one. The stock player
// starts it itself when the USB mode calls for it. A replacement player has to
// do the same, or the device has no way in at all.
//
// Both entry points from the firmware are used, picked the way its own T90adb
// script picks them: the configfs gadget (S440adb) or the older android_usb
// one (S310adb).

// True if adbd is currently running.
bool adb_is_running(void);

// Starts or stops the service and remembers the choice in the config, so the
// next boot comes up the same way. Returns whether the request was launched --
// not whether adbd has finished starting, which takes a moment.
bool adb_set_enabled(bool enabled);

// Whether the switch is on: set by the two functions around it, so it says
// what the user asked for, not whether adbd has come up yet. Safe from any
// thread.
bool adb_switched_on(void);

// Applies the remembered choice. Call once at startup, after config_init().
void adb_apply_saved_state(void);

// ---------------------------------------------------------------------------
// ADB over TCP ("wireless ADB")
//
// The same adbd, told to listen on a socket as well as -- or instead of -- the
// USB functionfs. It decides that at startup from the Android property
// service.adb.tcp.port, so a daemon that has to listen on one is started again
// with the property in place rather than talked to afterwards. The port is
// [system] adb_tcp_port, 5555 unless the config says otherwise; the switch is
// [system] adb_tcp, applied at boot.
//
// The two switches do not own the same thing. USB ADB needs the one USB
// controller; a wireless daemon gives it up (or never takes it), which is what
// lets the card reader work with wireless ADB on. With both on there is one
// daemon for the two.
// ---------------------------------------------------------------------------

// Whether this firmware can offer it at all: an adbd to run, and a wlan0 to be
// reached over. False is the row greyed out rather than a switch that never
// comes up.
bool adb_tcp_available(void);

// The switch as the user left it. Held in memory rather than read from the
// config, which is not made for two threads: it says what was asked for, not
// whether the daemon has come up yet.
bool adb_tcp_get_enabled(void);

// Starts or stops the listener and remembers the choice. Returns at once: the
// work is a restart of the daemon, a second or two. A start that never comes up
// turns the saved flag off again and says so.
void adb_tcp_set_enabled(bool enabled);

// Whether adbd is really listening: a nonblocking connect to 127.0.0.1 on the
// configured port, which is the question the other machine is about to ask.
// Not /proc, and not a cached flag.
bool adb_tcp_listening(void);

// The configured port.
int adb_tcp_port(void);

// Applies the remembered choice. Call once at startup, after
// adb_apply_saved_state().
void adb_tcp_apply_saved_state(void);

#endif /* ADB_H */
