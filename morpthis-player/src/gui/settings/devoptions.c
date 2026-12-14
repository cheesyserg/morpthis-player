#include "devoptions.h"

#include <stdio.h>
#include <string.h>

#include "lvgl/lvgl.h"

#include "src/gui/fonts/fonts.h"
#include "src/gui/settings/processespage.h"
#include "src/gui/settings/touchcalpage.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/system/bluetooth/btlog.h"
#include "src/system/device/adb.h"
#include "src/system/core/lang.h"
#include "src/system/library/library.h"
#include "src/system/core/logging.h"
#include "src/system/core/config.h"
#include "src/system/core/fputest.h"
#include "src/system/device/bootlogo.h"
#include "src/system/net/wifi.h"

lv_obj_t *devoptions_screen;

static lv_obj_t *adb_switch;
static lv_obj_t *adb_tcp_switch;
static lv_obj_t *adb_tcp_value_label;
static lv_obj_t *log_switch;
static lv_obj_t *db_log_switch;
static lv_obj_t *log_name_label; // rises to make room for the path when logging
static lv_obj_t *log_path_label;
static lv_obj_t *bt_log_switch;
static lv_obj_t *bt_log_name_label;
static lv_obj_t *bt_log_path_label;
static lv_obj_t *fpu_result_label;
static lv_timer_t *adb_poll_timer;

// Turning ADB on or off happens on its own thread and takes a second or two:
// adbd has to appear, or be waited out and then insisted upon. The switch
// follows what is really running, so while that is in flight it has to be
// asked again rather than left showing the state from before the tap.
#define ADB_POLL_MS 700

// How long the switch keeps showing what was asked for before it gives up and
// shows what is there. Long enough for the slowest stop (two waits of two
// seconds, then the gadget taken apart), short enough that a request which
// never comes true cannot leave the switch lying.
#define ADB_PENDING_MAX_MS 8000

// Longer for the wireless row: its start can be a stop, a restart of the daemon
// and a second attempt with the port on the command line, which together
// outlast the plain USB one. Bounded all the same.
#define ADB_TCP_PENDING_MAX_MS 14000

static bool adb_pending;	// a tap is still being carried out
static bool adb_wanted;		// what that tap asked for
static uint32_t adb_asked_at;

// The same three for the wireless row, which is a restart of the same daemon:
// nothing listens for a second or two after the tap, and a switch that snapped
// back in that window would read as the toggle refusing it.
static bool adb_tcp_pending;
static bool adb_tcp_wanted;
static uint32_t adb_tcp_asked_at;

static void update_adb_row(void) {
	if (!adb_switch) {
		return;
	}

	// adbd alive is no longer the same question as this switch being on: with
	// the wireless listener up the daemon runs for that alone, with the USB
	// switch off and the controller back with the card reader (see adb.h). On
	// this firmware the two modes are exclusive -- the 4.2 adbd only opens TCP
	// when it has no USB endpoint -- so the USB row reads off while wireless is
	// the active mode, even if its saved switch is still on.
	bool running = adb_switched_on() && adb_is_running() && !adb_tcp_get_enabled();

	// Between the tap and the daemon agreeing with it there are one or two
	// seconds during which the truth is still the old state. Showing it pulls
	// the switch back under the user's finger, which reads as the toggle
	// refusing the tap -- so the request stands until it comes true.
	if (adb_pending) {
		if (running == adb_wanted || lv_tick_elaps(adb_asked_at) > ADB_PENDING_MAX_MS) {
			adb_pending = false;
		} else {
			running = adb_wanted;
		}
	}

	if (running) {
		lv_obj_add_state(adb_switch, LV_STATE_CHECKED);
	} else {
		lv_obj_remove_state(adb_switch, LV_STATE_CHECKED);
	}
}

// The line under a row's name: shown with its text, or out of the layout
// entirely. lv_label_set_text reallocates and invalidates whether or not the
// text changed, and this runs on a 700 ms poll -- the address does not move
// between two of those.
static void show_line(lv_obj_t *name_label, lv_obj_t *value_label, bool show, const char *text) {
	if (!name_label || !value_label) {
		return;
	}

	if (!show) {
		lv_obj_set_hidden(value_label, true);
		lv_obj_align(name_label, LV_ALIGN_LEFT_MID, 0, 0);
		return;
	}

	const char *shown = lv_label_get_text(value_label);
	if (!shown || strcmp(shown, text) != 0) {
		lv_label_set_text(value_label, text);
	}
	lv_obj_set_hidden(value_label, false);
	lv_obj_align(name_label, LV_ALIGN_TOP_LEFT, 0, 0);
}

// The path only means something while the log is actually being written.
// With logging on, the name moves up to the top of the row and the path
// slides in underneath as its subtitle; off, the row looks like any other.
static void show_path(lv_obj_t *toggle, lv_obj_t *name_label, lv_obj_t *path_label, bool on, const char *path) {
	if (toggle) {
		if (on) {
			lv_obj_add_state(toggle, LV_STATE_CHECKED);
		} else {
			lv_obj_remove_state(toggle, LV_STATE_CHECKED);
		}
	}

	show_line(name_label, path_label, on, path);
}

// What the wireless row has to say for itself, given where the daemon and the
// radio are. Empty while there is nothing to connect to -- the listener may
// still be coming up.
static void adb_tcp_value(char *out, size_t size, bool available, bool listening) {
	// A shell command reads the same in every language, which is why the one
	// line a user has to type is built here rather than put through the
	// translation table: nobody has to copy `adb connect` into ten files, and
	// nobody can get it wrong.
	char ip[64];

	if (!available) {
		snprintf(out, size, "%s", tr("devoptions_adb_wireless_unavailable"));
		return;
	}

	if (!listening) {
		out[0] = '\0';
		return;
	}

	// The kernel's answer, not the supplicant's: a status poll that lands
	// mid-scan comes back with no address while the listener is up and serving.
	if (!wifi_interface_address(ip, sizeof(ip))) {
		// Listening is one thing, being reachable another: with no address on
		// wlan0 there is nothing for the other machine to connect to.
		snprintf(out, size, "%s", tr("devoptions_adb_wireless_no_address"));
		return;
	}

	snprintf(out, size, "adb connect %s:%d", ip, adb_tcp_port());
}

static void update_adb_tcp_row(void) {
	if (!adb_tcp_switch) {
		return;
	}

	bool available = adb_tcp_available();
	bool listening = available && adb_tcp_listening();

	bool on = listening;
	if (adb_tcp_pending) {
		// adb_tcp_get_enabled() gives up on a start that never came up, and it
		// gives up before this window closes: the switch follows it back down
		// rather than sitting under a listener that is not there.
		if (on == adb_tcp_wanted || adb_tcp_get_enabled() != adb_tcp_wanted ||
			lv_tick_elaps(adb_tcp_asked_at) > ADB_TCP_PENDING_MAX_MS) {
			adb_tcp_pending = false;
		} else {
			on = adb_tcp_wanted;
		}
	}

	if (!available) {
		on = false;
	}

	// No adbd or no wlan0: the row is there so the option is not a mystery, but
	// there is nothing to switch on.
	if (available) {
		lv_obj_remove_state(adb_tcp_switch, LV_STATE_DISABLED);
	} else {
		lv_obj_add_state(adb_tcp_switch, LV_STATE_DISABLED);
	}

	if (on) {
		lv_obj_add_state(adb_tcp_switch, LV_STATE_CHECKED);
	} else {
		lv_obj_remove_state(adb_tcp_switch, LV_STATE_CHECKED);
	}

	char value[96];
	adb_tcp_value(value, sizeof(value), available, listening);

	// The command sits under the toggle, not inside it: a row with the name
	// pushed to the top and a second line squeezed beside the switch reads as
	// part of the switch, and the address is the one thing on this page someone
	// has to copy. Hidden while there is nothing to connect to.
	bool show_value = !available || (on && value[0] != '\0');
	if (!show_value) {
		lv_obj_set_hidden(adb_tcp_value_label, true);
		return;
	}
	const char *shown = lv_label_get_text(adb_tcp_value_label);
	if (!shown || strcmp(shown, value) != 0) {
		lv_label_set_text(adb_tcp_value_label, value);
	}
	lv_obj_set_hidden(adb_tcp_value_label, false);
}

static void update_log_row(void) {
	bool on = logging_to_sd();
	show_path(log_switch, log_name_label, log_path_label, on, on ? logging_path() : "");
}

static void update_bt_log_row(void) {
	bool on = btlog_enabled();
	show_path(bt_log_switch, bt_log_name_label, bt_log_path_label, on, on ? btlog_path() : "");
}

// The path as the subtitle of a row: the first thing anybody needs to know
// when asked to send the log, and only shown while the log is being written.
static lv_obj_t *add_path_label(lv_obj_t *card) {
	lv_obj_t *label = lv_label_create(card);
	lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
	lv_obj_set_width(label, lv_pct(72));
	lv_obj_add_style(label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(label, &font_ui_18, 0);
	lv_obj_align(label, LV_ALIGN_BOTTOM_LEFT, 0, 0);
	return label;
}

// A note under a card rather than a subtitle inside it: a sentence about when
// to use the switch, too long to sit on the row without crowding the name.
static void add_note(lv_obj_t *container, const char *key) {
	lv_obj_t *note = lv_label_create(container);
	lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(note, lv_pct(100));
	lv_obj_add_style(note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(note, &font_ui_22, 0);
	lv_label_set_text(note, tr(key));
}

static void adb_toggled_cb(lv_event_t *e) {
	(void)e;
	adb_wanted = lv_obj_has_state(adb_switch, LV_STATE_CHECKED);
	adb_pending = true;
	adb_asked_at = lv_tick_get();
	adb_set_enabled(adb_wanted);
}

static void adb_tcp_toggled_cb(lv_event_t *e) {
	(void)e;
	if (!adb_tcp_available()) {
		// The row is disabled, but a switch that was already under a finger when
		// the radio went away can still deliver this. The poll puts it back.
		return;
	}
	adb_tcp_wanted = lv_obj_has_state(adb_tcp_switch, LV_STATE_CHECKED);
	adb_tcp_pending = true;
	adb_tcp_asked_at = lv_tick_get();
	adb_tcp_set_enabled(adb_tcp_wanted);
}

static void log_toggled_cb(lv_event_t *e) {
	(void)e;
	logging_set_to_sd(lv_obj_has_state(log_switch, LV_STATE_CHECKED));
	update_log_row();
}

static void bt_log_toggled_cb(lv_event_t *e) {
	(void)e;
	btlog_set_enabled(lv_obj_has_state(bt_log_switch, LV_STATE_CHECKED));
	update_bt_log_row();
}

static void db_log_toggled_cb(lv_event_t *e) {
	(void)e;
	library_set_log_database(lv_obj_has_state(db_log_switch, LV_STATE_CHECKED));
}

static void adb_poll_cb(lv_timer_t *timer) {
	(void)timer;
	update_adb_row();
	update_adb_tcp_row();
}

static void fpu_test_cb(lv_event_t *e) {
	(void)e;

	char result[192];
	fputest_run(result, sizeof result);
	if (fpu_result_label) {
		lv_label_set_text(fpu_result_label, result);
	}
	fprintf(stderr, "fputest: %s\n", result);
}

static void screen_loaded_cb(lv_event_t *e) {
	(void)e;
	update_adb_row();
	update_adb_tcp_row();
	update_log_row();
	update_bt_log_row(); // the card may have come or gone since
	lv_timer_resume(adb_poll_timer);
}

static void screen_unloaded_cb(lv_event_t *e) {
	(void)e;
	lv_timer_pause(adb_poll_timer);
}

void devoptions_init(gui_config_t *cfg) {
	lv_obj_t *container = settingsrow_page(devoptions_screen, cfg, "developer_options");

	settingsrow_toggle(container, "devoptions_adb", &adb_switch, adb_toggled_cb);

	// Under the USB one, because it is the same daemon reached another way.
	settingsrow_toggle(container, "devoptions_adb_wireless", &adb_tcp_switch, adb_tcp_toggled_cb);
	// Below the toggle, as its own line: the connect command is information, not
	// a subtitle of the switch. The row's name stays where every other toggle's
	// name sits.
	adb_tcp_value_label = lv_label_create(container);
	lv_obj_set_width(adb_tcp_value_label, lv_pct(100));
	lv_label_set_long_mode(adb_tcp_value_label, LV_LABEL_LONG_WRAP);
	lv_obj_add_style(adb_tcp_value_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(adb_tcp_value_label, &font_ui_18, 0);
	lv_label_set_text(adb_tcp_value_label, "");
	lv_obj_set_hidden(adb_tcp_value_label, true);
	add_note(container, "devoptions_adb_wireless_note");

	lv_obj_t *log_card = settingsrow_toggle(container, "devoptions_log_to_microsd", &log_switch, log_toggled_cb);
	log_name_label = lv_obj_get_child(log_card, 0);
	log_path_label = add_path_label(log_card);

	// Under the log switch, because it only means anything with the log on: the
	// scan names every file it reads, which is how a crash during a scan can be
	// pinned to the file that caused it.
	settingsrow_toggle(container, "devoptions_database_log", &db_log_switch, db_log_toggled_cb);
	if (library_log_database()) {
		lv_obj_add_state(db_log_switch, LV_STATE_CHECKED);
	}
	add_note(container, "devoptions_dbtrace_note");

	// A file of its own, so it works with the log above off and is the one
	// thing to send about a device that will not connect.
	lv_obj_t *bt_card = settingsrow_toggle(container, "devoptions_bluetooth_log", &bt_log_switch, bt_log_toggled_cb);
	bt_log_name_label = lv_obj_get_child(bt_card, 0);
	bt_log_path_label = add_path_label(bt_card);
	add_note(container, "devoptions_bluetooth_log_note");

	// How far the boot script and the marker writer each got this boot. The
	// boot screen is drawn before anything in the player can log, so the
	// script leaves its trace in /tmp and this row repeats it, with the
	// player's own line under it: a boot-screen bug read off the device
	// instead of guessed at from a desktop.
	lv_obj_t *trace_label = lv_label_create(container);
	lv_label_set_long_mode(trace_label, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(trace_label, lv_pct(100));
	lv_obj_add_style(trace_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(trace_label, &font_ui_22, 0);
	{
		static char trace_text[768];
		const char *trace = bootlogo_trace();
		const char *status = bootlogo_status();
		snprintf(trace_text, sizeof(trace_text), "%s\n%s%s%s", tr("devoptions_boot_trace"),
				 trace ? trace : "(no trace left this boot)",
				 status ? "\n" : "", status ? status : "(marker untouched so far)");
		lv_label_set_text(trace_label, trace_text);
	}

	// Opens the page showing RAM and running processes. A navigation row with a
	// chevron, like the developer options entry on the previous page.
	settingsrow_add(container, "processes", NULL, switch_screen_cb, processespage_screen);

	// The panel's seam is a per-unit measurement. The page swipes across the
	// middle, reports the band it found and keeps it in device_config.ini.
	settingsrow_add(container, "Touch calibration", NULL, switch_screen_cb, touchcalpage_screen);

	// A few arithmetic checks and the float ABI the compiler selected. The
	// binary is the only place that knows whether it was built hard-float or
	// soft-float, and the page is where somebody asks the question on the
	// device rather than at a build log.
	settingsrow_action(container, "FPU test", fpu_test_cb, NULL);
	fpu_result_label = lv_label_create(container);
	lv_label_set_long_mode(fpu_result_label, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(fpu_result_label, lv_pct(100));
	lv_obj_add_style(fpu_result_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(fpu_result_label, &font_ui_18, 0);
	{
		char hint[96];
		snprintf(hint, sizeof hint, "Not run yet. Build: %s.", fputest_abi());
		lv_label_set_text(fpu_result_label, hint);
	}

	update_adb_row();
	update_adb_tcp_row();
	update_log_row();
	update_bt_log_row();

	adb_poll_timer = lv_timer_create(adb_poll_cb, ADB_POLL_MS, NULL);
	lv_timer_pause(adb_poll_timer);

	lv_obj_add_event_cb(devoptions_screen, screen_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_add_event_cb(devoptions_screen, screen_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
}
