#ifndef POWER_H
#define POWER_H

#include <stdbool.h>
#include <stdint.h>

#include "lvgl/lvgl.h"

// Power / display management: mirrors the stock firmware's idle behaviour.
//
//   - Short-pressing the power button toggles the screen off/on. Music keeps
//     playing while the screen is off. A plain screen-off only puts the
//     backlight out and leaves the panel powered, so a wake within the first
//     seconds is the backlight coming back over the frame already on the glass.
//     Five seconds after the screen goes dark the panel itself is powered down
//     -- PANEL_OFF_AFTER_DARK_MS in power.c -- whatever else the device is
//     doing (music playing, standby switched off), and a wake from there runs
//     the panel's own reset and init. That deadline is its own and has nothing
//     to do with the standby wait below.
//   - After screen_off_timeout_ms with no user input the screen turns off on
//     its own (even while music is playing). This is unconditional: it happens
//     on every page, and nothing a page or an app asks for can veto it any
//     more (see the holds further down).
//   - Suspend-to-RAM. The stock standby executes `mem` 60 s after the screen
//     goes dark, but only after a real, awaited STOP of the audio pipeline
//     (command 0x203, wait for state 2, then `echo mem`). That sequence is
//     replicated here: suspend only when stopped, with no ALSA object alive,
//     Wi-Fi parked and sync() done. Disabled with [power] standby_mem = 0.
//
// The state machine runs on the LVGL/main thread via an lv_timer. Input
// threads (physical buttons) feed it through the thread-safe power_notify_*
// functions; touch input is tracked automatically via LVGL's inactivity clock.
//
// Wi-Fi parking in standby has no switch: a minute after the screen goes dark
// with nothing wanting the radio it powers itself down, and wifi_in_use() in
// power.c keeps it up while something is using it -- an app holding the
// network, AirPlay, DLNA, file transfer. The wait is [power] radio_park_seconds.
//
// Every knob here is driven at runtime from the settings pages, so the config is
// copied into the module and exposed through setters and getters.

typedef struct {
	// sysfs / device paths. A NULL path disables the corresponding action,
	// which is how the host (SDL) build stays safe -- e.g. it must never write
	// "mem" to the developer's own /sys/power/state.
	const char *brightness_path;	 // e.g. /sys/class/backlight/backlight_pwm0/brightness
	const char *max_brightness_path; // e.g. /sys/class/backlight/backlight_pwm0/max_brightness
	const char *blank_path;			 // e.g. /sys/class/graphics/fb0/blank (screen on/off: 0=on, 1=off)
	const char *power_state_path;	 // e.g. /sys/power/state ("mem" = suspend to RAM); NULL = never

	// Desired on-screen backlight level in raw backlight units. If below
	// power_get_min_brightness() at init, the current sysfs value is adopted as
	// the on-level, or the panel maximum if that is too dim as well.
	long brightness;

	bool screen_off_enabled;
	uint32_t screen_off_timeout_ms;

} power_config_t;

// Initialize the power manager and start its state-machine timer. Copies cfg
// (does not retain the pointer) and remembers disp for inactivity tracking and
// display blanking. Call once, after lv_init() and gui_init().
void power_init(const power_config_t *cfg, lv_display_t *disp);

// Implemented by main.c, because only the display owner knows which
// framebuffer path is in use (the page-flipping display or LVGL's plain fbdev
// driver -- calling the fbdev driver's functions on the page-flipping display
// dereferences driver data it does not have). The blank/unblank cycle tears
// down the panel's scan-out and may reset the video mode, so waking a blanked
// panel needs a display-specific kick: `begin` restores the video mode and
// re-arms scan-out, `end` closes it off. Both are no-ops on the host build.
//
// `begin` brackets the repaint of a wake from a blanked panel. A dark spell
// shorter than the five seconds the panel stays powered wakes over the frame
// already on the glass and never calls this; one that outlasted them -- with or
// without a sleep in it -- wakes a panel that was reset and must. See
// power_panel_is_blanked().
void display_wake_begin(lv_display_t *disp);
void display_wake_end(lv_display_t *disp);

// Blocks until the display controller has finished `frames` more scan-outs,
// so the frame last flushed is known to have reached the panel. True when the
// driver answered; false when it cannot be asked (the plain fbdev fallback,
// the host build, a kernel without FBIO_WAITFORVSYNC), in which case the
// caller falls back to a fixed delay. Also main.c's.
bool display_wait_vsync(int frames);

// Screen rotation: turns the picture (and the touch panel with it) through
// 180 degrees. Also implemented by main.c, for the same reason -- only the
// display owner knows how the framebuffer is being fed. LVGL 9.1 has no
// rotation of its own, so this switches rendering to RAM pages that are
// copied into the framebuffer upside down. Unsupported (and a no-op) on the
// plain fbdev fallback and on the host build.
bool display_rotation_supported(void);
bool display_get_rotated(void);
void display_set_rotated(bool rotated);

// A copy of what is on screen right now, in RGB565, for screenshots. Lives in
// main.c for the same reason as the three above: only the framebuffer owner
// knows which of the two pages is the visible one.
//
// Must be called from the GUI thread: the pages are swapped inside the flush,
// and a copy taken from another thread at that moment would read half of one
// frame and half of the other.
//
// NULL on the plain fbdev fallback with no second page, or when the display
// cannot be read back.
//
// The buffer belongs to the module, not the caller, and must not be freed:
// there is one, kept aside and reused for every shot, valid until the next
// call. That is deliberate -- it is 700 kB contiguous, and reallocating it per
// shot is how it returns NULL exactly when memory is tight (an app downloading,
// a decoder open, a cover just decoded). Shots are taken one at a time, so
// reuse is safe.
uint16_t *display_capture_frame(int *out_w, int *out_h);

// --- Screen control (must be called on the LVGL/main thread) ---
void power_screen_on(void);
void power_screen_off(void);
void power_toggle_screen(void);
bool power_screen_is_on(void);

// Whether the panel itself is blanked, which is not the same question as
// whether the screen is on: the screen goes dark first and the panel is left
// powered for five seconds (false), so a wake inside that window needs no reset
// or init. After those five seconds -- and for any dark spell that went through
// standby -- the panel is blanked (true), and its wake unblanks it in the middle
// of its own sequence, before the repaint that pushes the new frame. The display
// uses this to skip what cannot succeed while the panel is dark -- see
// display_wake_begin(). False when the platform has no blank control, because
// then the panel is never blanked at all.
bool power_panel_is_blanked(void);

// Powers the panel and its touch controller down now. The screen-off gesture
// deliberately does not do this: it leaves them up so a wake within the first
// seconds is immediate. For the moments with no such wake ahead -- five seconds
// into a dark spell, which the idle timer handles on its own, entering standby,
// and the exits that end in a reboot or a power-off. Idempotent; a no-op where
// the platform has no blank control.
void power_panel_off(void);

// --- Activity notifications (thread-safe; call from any thread) ---
// Reset the idle timers because the user did something (e.g. a physical
// button press). Touch is accounted for automatically while the screen is on;
// a touch on a dark screen is not use and is not counted (see system.c).
void power_notify_activity(void);

// Double-tap-to-wake via the touch controller's gesture mode (gesture_sw).
// Where power_double_tap_wake_supported() is false it stays off whatever is
// asked.
void power_set_double_tap_wake(bool enabled);

// False on the R1: cst8xx_touch.ko puts the controller in deep sleep with its
// interrupt disabled when the panel blanks, and has no gesture mode. By the
// model table, or by the gesture node when the model is unknown.
bool power_double_tap_wake_supported(void);

// Whether that option is on. The input threads ask before treating a pair of
// taps on a dark screen as a wake: the touch controller keeps reporting them
// either way, so the decision has to be made here rather than trusted to the
// hardware's gesture mode.
bool power_double_tap_wake_enabled(void);

// Register an lv_timer that only exists to paint. It is paused when the panel
// goes dark and resumed -- and run once immediately -- when it comes back.
// With the screen off nothing is presented, so a painting timer is pure drain.
// Register once, at creation; power.c never unregisters, so the timer must live
// for the life of the program.
void power_pause_in_standby(lv_timer_t *timer);

// The same, for a timer that cannot simply stop. The battery poll is the case
// this exists for: it also drives the status LED, so stopping it in standby
// would leave the LED lit past its twenty seconds and never turning red on the
// charger. Slowed to `standby_period_ms` while the panel is dark, back to its
// own period -- and run once immediately -- at the wake.
void power_slow_in_standby(lv_timer_t *timer, uint32_t standby_period_ms);

// A hook run on the UI thread at both ends of a screen-off: once with the
// panel freshly dark (so whatever it puts up is what the framebuffer holds,
// and the next wake opens on it rather than on the page) and once as the panel
// comes back. The GUI uses it for the screensaver; power.c has no idea what it
// does. It returns true if it put something on screen, which is what tells
// power.c whether the extra repaint is worth doing. NULL clears it.
void power_set_wake_hook(bool (*cb)(void));
// Queue a power-button action. The physical key reader posts this on key-down
// for a dark-screen wake when no volume chord is armed (and consumes key-up);
// otherwise short presses post on release. Touch wake uses the same queue.
// Consumed on the next state-machine tick, which toggles the screen or absorbs
// a wake press after suspend.
void power_notify_power_button(void);

// True from just before the device suspends to RAM until a moment after it
// wakes: the headphone remote's keys are to be ignored then (see power.c).
// Safe to call from any thread.
bool power_headset_keys_settling(void);

// --- Runtime configuration (driven by the settings pages) ---
//
// The dimmest level the brightness sliders offer, as a percentage of the
// panel's range. Below this the panel is too dim to read in normal light, so
// the UI does not go lower; a stored value under the floor is treated as unset
// and the slider falls back to the panel's maximum.
#define POWER_BRIGHTNESS_MIN_PERCENT 5

void power_set_brightness(long value); // raw backlight units, clamped to [min, max]
long power_get_brightness(void);	   // current on-level
long power_get_max_brightness(void);   // panel maximum (100 if unknown)
long power_get_min_brightness(void);   // raw units for POWER_BRIGHTNESS_MIN_PERCENT, at least 1

// --- Screen holds (kept for source compatibility; they no longer hold) ---
//
// These used to stop the idle timer from blanking the screen. They do not any
// more: the screen blanks after screen_off_timeout_ms on every page, whatever
// any of them says (see power_timer_cb in power.c). A hold a page never
// released -- the first-boot welcome screen took one and never gave it back --
// no longer disables blanking everywhere, and an app's hold no longer keeps the
// panel lit. They are kept so existing callers still compile, and for one thing
// only: the release resets the idle clock, so a page that was covered by a long
// job gets its full timeout from the moment the job ended rather than blanking
// the instant it reports that it finished. Holding is a no-op, and so is
// repeating a value the function already has.

// Used by anything the user is expected to look at and think about before
// touching again -- the date picker, a card scan, a firmware update. Does not
// keep the screen lit.
void power_hold_screen_on(bool hold);

// The view variant: the lyrics in the player, for as long as they are on show.
// Does not keep the screen lit -- lyrics left up on a playing track stop being a
// reason to light a room nobody is looking at.
void power_hold_screen_for_view(bool hold);

// An app's SCREEN hold (the SDK's MORPTHIS_POWER_SCREEN). Safe from any thread:
// the little state that is left is locked, and the release posts the idle-clock
// reset to the GUI thread rather than touching LVGL from a worker. Does not keep
// the screen lit.
void power_hold_screen_for_app(bool hold);

// Stops charging once the battery reaches `percent` (80..100; 100 means no
// limit). Whether this can be enforced depends on the charger driver exposing
// a control node -- power_charge_limit_supported() says whether it found one.
void power_set_charge_limit(int percent);
int power_get_charge_limit(void); // 100 when no limit is set
bool power_charge_limit_supported(void);

// True while the charger is being held off -- the battery is at the limit, or
// DAC mode has forbidden charging, or on the R1 the charge has ended at the
// lowered voltage (axpcharge.h). The cable is still in and the player still
// runs off it; nothing is going into the battery. What the status bar and the
// LED follow, so neither claims a charge that is not happening.
bool power_charging_held(void);

// Puts the charger back on and forgets the limit is holding it off. For the
// paths that end the player: the charger driver keeps the bit across a
// shutdown, so a device switched off at its charge limit would come back to a
// cable that does nothing until the next boot resets the chip.
void power_charging_release(void);

// Switches the device off the whole way: the playing position and the clock
// saved, the streaming caches emptied, the card's databases closed and the
// card unmounted, then `poweroff` through init. Does not return. The power
// menu and the automatic shutdown both end here.
void power_shutdown(void);

// Restarts the device the same way: the position flushed, the panel and LED
// dark, audio quiesced, the clock in the RTC, the card released, then `reboot`
// through init. Does not return. The power menu and the SDK both end here.
void power_reboot(void);

// Forbids or allows charging outright, on top of the percentage limit. Used by
// DAC mode, where the point of not charging is to keep the charger's noise off
// the cable. Stopping the charger takes three writes in a set order -- see
// charger_run() -- and this is the only place that knows them.
void power_set_charging_allowed(bool allowed);

// Powers the device off after `minutes` with no input and nothing playing.
void power_set_auto_off(bool enabled, uint32_t minutes);

void power_set_screen_off_enabled(bool enabled);
void power_set_screen_off_timeout(uint32_t ms);

// Suspend-to-RAM (about 60 s after the screen goes dark), driven by the switch
// in the Power settings. No effect on the simulator: /sys/power/state does not
// exist there.
void power_set_standby_enabled(bool enabled);

// The charger cable and the sleep.
//
// Plugging a cable in always brings the device out of standby: the SoC
// resumes and then stays awake for as long as the cable is in (the standby
// countdown never suspends on a charger, see suspend_if_idle() in power.c), so
// a player put away asleep charges -- and enforces its charge limit -- without
// anybody pressing the power key. How the plug reaches a suspended SoC is
// layered, because which of the board's devices can raise a wake is the
// kernel's business and differs between kernels:
//
//   1. before every `mem` the wakeup switch of each device that sees the cable
//      (the charger and PMIC power supplies, the USB controller, the Type-C
//      port, plus [power] plug_wake_nodes) is turned on, and put back after;
//   2. if a plug ever turns out not to have woken the device -- the user
//      pressed the power key and found a cable that arrived during the sleep
//      -- the player falls back to a short RTC check: while asleep it wakes
//      every [power] plug_poll_seconds (120 by default once learned, 0 never),
//      looks for the cable with the screen still dark, and goes straight back
//      to sleep when there is none. The finding is kept in device_config.ini.
//
// This switch only decides what the SCREEN does when a cable arrives with it
// dark, asleep or awake: on, it lights up as if the power key had been
// pressed; off, it stays dark and the device simply stays awake to charge.
void power_set_plug_wake_screen(bool enabled);
bool power_get_plug_wake_screen(void);

// Powers the Bluetooth radio and its daemons down, in order, through
// bluetooth_power_down_stack(). The stock init script starts the whole stack at
// every boot -- rfkill on, patchram, bluetoothd, bluealsa -- and with the
// Bluetooth switch off that is pure drain.
// Called once at startup, and only when the config says Bluetooth is off.
void power_bluetooth_off(void);

// Whether this module has switched a radio off for idleness (it switches it
// back on itself): a radio off for that reason is not the user's choice.
bool power_radios_parked(void);

// Snapshot the live configuration (reflects any runtime changes).
void power_get_config(power_config_t *out);

#endif // POWER_H
