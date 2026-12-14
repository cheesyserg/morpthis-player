#include "dacpage.h"

#include <stdio.h>
#include <string.h>

#include "src/gui/board_profile.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/settings/musicsettings.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/system/audio/alsa-controls.h"
#include "src/system/audio/eq.h"
#include "src/system/audio/usbdac.h"
#include "src/system/core/lang.h"

lv_obj_t *dacpage_screen;

// The page is the mode, laid out the way a phone shows its own USB DAC screen:
// the rate the computer chose, huge, with the format on a round badge beside
// it, and the three settings that change what comes out of the jack in one card
// underneath. Arriving turns the mode on; the charge switch keeps the corner it
// has always had, and leaving while the gadget is up still asks first.

static lv_obj_t *hero_group;	// the mixed-size rate line
static lv_span_t *rate_span;	// "48.0", or "--" until the host picks a rate
static lv_span_t *unit_span;	// " kHz" or " MHz", a size down
static lv_obj_t *format_label;	// PCM or DSD, on the round badge
static lv_obj_t *chip_label;	// "48/32", top right
static lv_obj_t *quality_icon;	// the DSD or hi-res mark beside it
static lv_obj_t *status_dot;	// the accent while the host is sending audio
static lv_obj_t *status_label;	// what the mode is doing, under the controls
static lv_obj_t *charge_btn;
static lv_obj_t *charge_glyph;
static lv_timer_t *poll_timer;
static unsigned last_serial = (unsigned)-1;

// What each part of the page last showed. Writing a value that has not moved
// still invalidates the object and repaints it, and this page is polled twice a
// second for as long as it is open.
static char hero_number[16] = "";
static char hero_unit[8] = "";
static char chip_text[16] = "";
static char status_text[160] = "";
static int painted_format = -1; // -1 nothing drawn yet, 0 PCM, 1 DSD
static int painted_dot = -1;    // bit 0 streaming, bit 1 the gadget is up
static bool status_is_error;

// The three columns of the control card, as a share of the card's own width.
// 32 % each leaves 4 % for the two gaps, which comes out within a pixel of the
// 4 px and 8 px the rows ask for on both panels, and it follows the card when
// the page's scrollbar narrows it.
#define COLUMN_PCT 32

static void refresh_charge_glyph(void) {
	if (!charge_glyph) {
		return;
	}
	// A lightning bolt when the cable is allowed to charge, the struck-through
	// one when it is not.
	lv_image_set_src(charge_glyph, usbdac_charging_enabled() ? &icon_zap : &icon_zap_off);
}

// ---------------------------------------------------------------------------
// The hero
// ---------------------------------------------------------------------------

// Two spans of different sizes. Span text is copied by LVGL, so they are only
// rewritten when the string changed: a rate that stays put must not relayout
// the line twice a second.
static void span_set_if_changed(lv_span_t *span, char *cache, size_t size, const char *text) {
	if (!span || strcmp(cache, text) == 0) {
		return;
	}
	snprintf(cache, size, "%s", text);
	lv_span_set_text(span, text);
	lv_spangroup_refresh(hero_group);
}

// The rate is the host's choice: the gadget announces the whole range and the
// computer picks one, so the page follows it rather than showing a fixed
// number. DSD is counted in MHz and PCM in kHz, the way the two are always
// written; before the host has chosen anything both sides of the line stand
// ready with a dash and the unit.
static void refresh_hero(const usbdac_state_t *st) {
	const bool live = st->active && st->streaming && st->sample_rate > 0;

	char number[16];
	char unit[8];
	if (live && st->dsd) {
		snprintf(number, sizeof(number), "%.1f", st->sample_rate / 1000000.0);
		snprintf(unit, sizeof(unit), " MHz");
	} else if (live) {
		snprintf(number, sizeof(number), "%.1f", st->sample_rate / 1000.0);
		snprintf(unit, sizeof(unit), " kHz");
	} else {
		snprintf(number, sizeof(number), "--");
		snprintf(unit, sizeof(unit), " kHz");
	}
	span_set_if_changed(rate_span, hero_number, sizeof(hero_number), number);
	span_set_if_changed(unit_span, hero_unit, sizeof(hero_unit), unit);

	// The badge names the stream, not a hope: a PCM host stays PCM while
	// nothing is playing, and only DSD is ever called DSD.
	const int format = st->dsd ? 1 : 0;
	if (format != painted_format) {
		painted_format = format;
		lv_label_set_text(format_label, st->dsd ? "DSD" : "PCM");
		lv_image_set_src(quality_icon, st->dsd ? &icon_quality_dsd : &icon_quality_hifi);
	}

	// The depth beside the rate, as the track lists write it. The driver always
	// delivers 32-bit words for PCM; DSD is one bit per sample, which is what
	// the state says and what makes the two chips read differently.
	char chip[16];
	if (live) {
		if (st->dsd) {
			snprintf(chip, sizeof(chip), "%.1f/%d", st->sample_rate / 1000000.0, st->bits);
		} else if (st->sample_rate % 1000 == 0) {
			snprintf(chip, sizeof(chip), "%d/%d", st->sample_rate / 1000, st->bits);
		} else {
			snprintf(chip, sizeof(chip), "%.1f/%d", st->sample_rate / 1000.0, st->bits);
		}
	} else {
		snprintf(chip, sizeof(chip), "--");
	}
	if (strcmp(chip, chip_text) != 0) {
		snprintf(chip_text, sizeof(chip_text), "%s", chip);
		lv_label_set_text(chip_label, chip);
	}

	// The dot at the top right: the accent while audio is actually arriving,
	// half-lit while the gadget is up and waiting, nearly out when it is off.
	const int dot = (live ? 1 : 0) | (st->active ? 2 : 0);
	if (dot != painted_dot) {
		painted_dot = dot;
		lv_obj_set_style_bg_color(status_dot, live ? theme()->accent : theme()->text_secondary, 0);
		lv_obj_set_style_bg_opa(status_dot, live ? LV_OPA_COVER : (st->active ? LV_OPA_50 : LV_OPA_20), 0);
	}
}

// ---------------------------------------------------------------------------
// The card of three settings
// ---------------------------------------------------------------------------

// One of the three buttons under the hero: a rounded rectangle that names the
// state of its setting rather than offering two of them. `painted` is what is
// on screen, so the poll writes only when something moved; the text is
// remembered as the key it came from, since every label here is a fixed key.
typedef struct {
	lv_obj_t *button;
	lv_obj_t *label;
	int8_t painted; // bit 0 selected, bit 1 dimmed
	const char *text;
} value_pill_t;

static value_pill_t eq_pill;
static value_pill_t out_pill;
static value_pill_t gain_pill;

// After a theme or accent change nothing in the cached state is true any more:
// the colours the buttons carry are hand-set, so nothing else moves them.
static void forget_pills(void) {
	eq_pill.painted = -1;
	out_pill.painted = -1;
	gain_pill.painted = -1;
	eq_pill.text = NULL;
	out_pill.text = NULL;
	gain_pill.text = NULL;
}

static void paint_pill(value_pill_t *pill, bool selected, const char *text, bool dim) {
	if (!pill->button) {
		return;
	}
	const int8_t look = (int8_t)((selected ? 1 : 0) | (dim ? 2 : 0));
	if (look != pill->painted) {
		pill->painted = look;
		lv_obj_set_style_bg_color(pill->button, selected ? theme()->accent : theme()->surface_pressed, 0);
		lv_obj_set_style_text_color(pill->label, selected ? theme_on_accent() : theme()->text_primary, 0);
		// Dimmed, never LV_STATE_DISABLED: a disabled pill stops taking presses
		// altogether, and the tap is what has to explain itself.
		lv_obj_set_style_opa(pill->button, dim ? LV_OPA_50 : LV_OPA_COVER, 0);
	}
	if (text != pill->text) {
		pill->text = text;
		lv_label_set_text(pill->label, tr(text));
	}
}

// The three buttons read the settings they switch rather than remembering what
// the last tap did: the quick panel switches the same things, and a page that
// kept its own copy would go out of step with it.
static void refresh_controls(void) {
	// With the mode off there is nothing behind these three: the buttons are
	// dimmed to say so, and a tap explains itself rather than changing a setting
	// the DAC is not using.
	const bool dim = !usbdac_is_active();

	const bool eq_on = eq_get_enabled();
	paint_pill(&eq_pill, eq_on, eq_on ? "on" : "off", dim);

	const bool line_out = lineout_is_active();
	paint_pill(&out_pill, line_out, line_out ? "quickpanel_line_out" : "dac", dim);

	const bool high = musicsettings_high_gain();
	paint_pill(&gain_pill, high, high ? "dac_high" : "dac_low", dim);
}

// ---------------------------------------------------------------------------
// The whole page, as the mode reports it
// ---------------------------------------------------------------------------

// A small line under the controls, in the theme's dim ink -- red for a failure,
// where the local colour is dropped again rather than written back from a
// snapshot: a theme switch would otherwise leave the old palette's grey behind.
static void paint_status(const char *text, bool error) {
	if (strcmp(status_text, text) != 0) {
		snprintf(status_text, sizeof(status_text), "%s", text);
		lv_label_set_text(status_label, text);
	}
	if (error != status_is_error) {
		status_is_error = error;
		if (error) {
			lv_obj_set_style_text_color(status_label, lv_color_make(224, 27, 36), 0);
		} else {
			lv_obj_remove_local_style_prop(status_label, LV_STYLE_TEXT_COLOR, 0);
		}
	}
}

// The state machine the page has always had, fitted to the new layout: the hero
// carries the rate while the host is streaming and a dash at every other time,
// and the sentence that explains what is happening sits under the controls.
static void refresh(void) {
	usbdac_state_t st;
	usbdac_get_state(&st);

	// Dimmed when the mode is off, but never LV_STATE_DISABLED: the button
	// stays clickable and explains itself instead of silently doing nothing.
	lv_obj_set_style_opa(charge_glyph, st.active ? LV_OPA_COVER : LV_OPA_40, 0);
	refresh_charge_glyph();

	refresh_hero(&st);

	if (st.error[0]) {
		paint_status(st.error, true);
	} else if (st.starting) {
		paint_status(tr("dac_turning_on_2"), false);
	} else if (!st.active) {
		paint_status(tr("dac_note"), false);
	} else if (!st.streaming) {
		paint_status(tr("dac_waiting"), false);
	} else {
		paint_status(tr("dac_playing"), false);
	}

	refresh_controls();
}

// ---------------------------------------------------------------------------
// Starting, and retrying a start that failed
// ---------------------------------------------------------------------------

// The rate line and the round badge are the way back from an error: both are
// large, both are where the eye already is when the red sentence explains that
// the mode did not come up.
static void retry_cb(lv_event_t *e) {
	(void)e;
	if (switcher_back_drag_active()) {
		return; // the release of a swipe-back, not a tap on the rate
	}
	usbdac_state_t st;
	usbdac_get_state(&st);
	if (st.active || st.starting) {
		return; // already up, or on its way
	}
	usbdac_start(); // a failure lands in the state, and refresh() shows it
	last_serial = (unsigned)-1;
	refresh();
}

// ---------------------------------------------------------------------------
// The three settings
// ---------------------------------------------------------------------------

// Every control in the card belongs to the mode: while it is off a tap says so
// rather than changing a setting the DAC is not using.
static bool mode_is_up(void) {
	if (usbdac_is_active()) {
		return true;
	}
	gui_notify_popup("dac_turn_dac_mode_on_first");
	return false;
}

static void eq_cb(lv_event_t *e) {
	(void)e;
	if (switcher_back_drag_active() || !mode_is_up()) {
		return;
	}
	eq_set_enabled(!eq_get_enabled());
	refresh_controls();
}

// A hold on the EQ value is the way out to the whole DSP hub: the three-value
// card is for the settings worth having one tap away, not the only ones.
static void dsp_long_press_cb(lv_event_t *e) {
	(void)e;
	lv_indev_t *indev = lv_indev_active();
	if (indev) {
		lv_indev_wait_release(indev);
	}
	switch_screen(musicsettings_dsp_screen());
}

// Line out moves the level to full scale the instant it is switched on, and
// there may be headphones in the socket. The same question the quick panel asks
// (it drives the same setting), and the same answer.
static void lineout_confirmed(void *user) {
	(void)user;
	lineout_set(true);
	if (!lineout_is_active()) {
		// The analogue switch refused: no jack, or nothing it can drive. The
		// button keeps saying DAC, and the sentence says why.
		gui_notify_popup("quickpanel_line_out_needs_the_jack");
	}
	refresh_controls();
}

static void output_cb(lv_event_t *e) {
	(void)e;
	if (switcher_back_drag_active() || !mode_is_up()) {
		return;
	}
	if (lineout_is_active()) {
		lineout_set(false);
		refresh_controls();
		return;
	}
	confirm_show("quickpanel_line_out", "quickpanel_the_volume_will_go_to_100", "quickpanel_activate",
				 lineout_confirmed, NULL);
}

static void gain_cb(lv_event_t *e) {
	(void)e;
	if (switcher_back_drag_active() || !mode_is_up()) {
		return;
	}
	musicsettings_set_high_gain(!musicsettings_high_gain());
	refresh_controls();
}

static void charge_cb(lv_event_t *e) {
	(void)e;
	if (!usbdac_is_active()) {
		gui_notify_popup("dac_turn_dac_mode_on_first");
		return;
	}
	// The choice is written to the config, so a player set never to charge in
	// DAC mode stays that way across reboots.
	bool now_on = !usbdac_charging_enabled();
	usbdac_set_charging(now_on);
	refresh_charge_glyph();

	// The two glyphs differ by one thin diagonal stroke, which at 34 px is not
	// enough to tell a state change from a button that did nothing. Say it in
	// words as well.
	gui_notify_popup(now_on ? "dac_usb_charging_on" : "dac_usb_charging_off");
}

// ---------------------------------------------------------------------------
// Polling
// ---------------------------------------------------------------------------

// The serial gate covers what the mode itself reports -- the rate, the format,
// the sentence. The three settings of the card are switched from elsewhere as
// well (the quick panel, the settings pages) and bump no serial of this page's,
// so they are painted on every tick: it is three comparisons and, usually,
// nothing at all.
static void poll_cb(lv_timer_t *timer) {
	(void)timer;
	if (lv_screen_active() != dacpage_screen) {
		return;
	}
	unsigned now = usbdac_serial();
	if (now != last_serial) {
		last_serial = now;
		refresh();
		return;
	}
	refresh_controls();
}

// ---------------------------------------------------------------------------
// Leaving
// ---------------------------------------------------------------------------

static bool leaving;

// Leaves for real; the guard below lets the chevron through once `leaving` is
// set. Deferred by one turn of the event loop because really_leave() runs from
// inside the confirmation dialog's own handler, and navigating out from under a
// dialog that is still closing leaves the screen change undone.
static void leave_async(void *user) {
	(void)user;
	back_btn_cb(NULL);
	leaving = false;
}

static void really_leave(void *user) {
	(void)user;
	usbdac_stop();
	last_serial = (unsigned)-1;
	refresh();
	leaving = true;
	lv_async_call(leave_async, NULL);
}

// The back chevron and the swipe both come through here. Returning true means
// "handled, stay put": DAC mode is not something to wander out of by accident
// with a computer streaming through the cable. Once it is off the guard steps
// aside and back works as it does anywhere else.
static bool back_guard(void) {
	usbdac_state_t st;
	usbdac_get_state(&st);
	if (leaving || (!st.active && !st.starting)) {
		return false;
	}
	confirm_show("dac_leave_dac_mode", "dac_leave_confirm_note", "leave", really_leave, NULL);
	return true;
}

bool dacpage_is_holding(void) {
	usbdac_state_t st;
	usbdac_get_state(&st);
	return (st.active || st.starting) && lv_screen_active() == dacpage_screen;
}

// ---------------------------------------------------------------------------
// Building the page
// ---------------------------------------------------------------------------

// Same shape as the corner buttons on the music page.
static lv_obj_t *corner_button(gui_config_t *cfg, int slot, const lv_image_dsc_t *glyph, lv_obj_t **glyph_out) {
	lv_obj_t *button = lv_btn_create(dacpage_screen);
	settingsrow_place_corner_button(button, cfg, slot);
	lv_obj_set_style_bg_opa(button, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(button, 0, 0);
	lv_obj_set_style_shadow_width(button, 0, 0);
	lv_obj_set_style_pad_all(button, 0, 0);

	lv_obj_t *icon = lv_image_create(button);
	lv_image_set_src(icon, glyph);
	lv_obj_add_style(icon, &theme_style_icon, 0);
	settingsrow_scale_corner_icon(icon, cfg);
	lv_obj_center(icon);
	if (glyph_out) {
		*glyph_out = icon;
	}
	return button;
}

// A transparent row inside the page's column: no fill of its own, no padding,
// and the gap every child of it shares.
static lv_obj_t *plain_row(lv_obj_t *parent, int gap) {
	lv_obj_t *row = lv_obj_create(parent);
	lv_obj_set_width(row, lv_pct(100));
	lv_obj_set_height(row, LV_SIZE_CONTENT);
	lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(row, 0, 0);
	lv_obj_set_style_pad_all(row, 0, 0);
	lv_obj_set_style_pad_gap(row, gap, 0);
	lv_obj_set_scrollable(row, false);
	lv_obj_set_event_bubble(row, true);
	lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	return row;
}

// A column heading: a third of the row less the gap, so the three of them sit
// exactly over the three buttons below. A percentage rather than a grow share
// because it is worked out from the card's width as it stands -- a scrollbar on
// the page narrows the card, and the columns come with it. Wrapped rather than
// ellipsized, because "Output Mode" is two words in a 68 px column on the V1.
static lv_obj_t *column_label(lv_obj_t *row, const char *text, bool compact) {
	lv_obj_t *label = lv_label_create(row);
	lv_obj_set_width(label, lv_pct(COLUMN_PCT));
	lv_obj_add_style(label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(label, compact ? &font_ui_14 : &font_ui_20, 0);
	lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
	lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
	lv_label_set_text(label, tr(text));
	return label;
}

// One value button. The same third as the headings, so the two rows cannot
// drift apart in any language.
static lv_obj_t *value_button(lv_obj_t *row, int height, bool compact, lv_event_cb_t cb, value_pill_t *out) {
	lv_obj_t *btn = lv_btn_create(row);
	lv_obj_set_width(btn, lv_pct(COLUMN_PCT));
	lv_obj_set_height(btn, height);
	lv_obj_add_style(btn, &theme_style_card_pressed, 0);
	lv_obj_set_style_radius(btn, bp_tile_radius(), 0); // a rounded rectangle, not a pill
	lv_obj_set_style_border_width(btn, 0, 0);
	lv_obj_set_style_shadow_width(btn, 0, 0);
	lv_obj_set_style_pad_all(btn, 0, 0);
	lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
	// A 36 px button on the V1 is half a fingertip. Two pixels each way -- half
	// the gap between the columns -- grows the target without the neighbouring
	// button reaching over it.
	if (compact) {
		lv_obj_set_ext_click_area(btn, 2);
	}

	lv_obj_t *label = lv_label_create(btn);
	lv_obj_set_width(label, lv_pct(100));
	lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
	lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_text_font(label, compact ? &font_ui_16 : &font_ui_22, 0);
	lv_obj_center(label);

	out->button = btn;
	out->label = label;
	out->painted = -1;
	out->text = NULL;
	return btn;
}

// A theme, accent or tint change walks the widgets that use the shared styles by
// itself. What it cannot reach is what this page wrote by hand: the three
// buttons' fills, the two colours of the rate line, and the dot.
static void refresh_theme(void) {
	if (!status_label) {
		return;
	}
	forget_pills();
	painted_dot = -1;
	lv_style_set_text_color(lv_span_get_style(rate_span), theme()->text_primary);
	lv_style_set_text_color(lv_span_get_style(unit_span), theme()->text_secondary);
	lv_spangroup_refresh(hero_group);
	refresh();
}

static void loaded_cb(lv_event_t *e) {
	(void)e;
	// Arriving is the switch: there is nothing else this page does, so opening
	// it takes the mode rather than making the user find a toggle. Coming back
	// to a page that is already up -- or that is still starting -- asks for
	// nothing.
	usbdac_state_t st;
	usbdac_get_state(&st);
	if (!st.active && !st.starting) {
		usbdac_start(); // a failure lands in the state, and refresh() shows it
	}
	last_serial = (unsigned)-1;
	forget_pills();
	refresh();
}

// The quick panel switches EQ, line out and gain too, and tells the page under
// it with a REFRESH. Reading them again there and then keeps the pills honest
// without waiting for the poll.
static void page_refresh_cb(lv_event_t *e) {
	(void)e;
	forget_pills();
	refresh_controls();
}

void dacpage_init(gui_config_t *cfg) {
	const bool compact = cfg->screen_width < 320;
	const int hero_h = compact ? 56 : 96;
	const int circle_side = compact ? 56 : 96;
	const int value_h = compact ? 36 : 56;

	// The page scaffolding, so the chevron, the heading and the swipe-back are
	// exactly the ones every other page has.
	lv_obj_t *container = settingsrow_page(dacpage_screen, cfg, "dac_phone_dac");

	// -----------------------------------------------------------------------
	// The badges, across the top right
	// -----------------------------------------------------------------------
	lv_obj_t *badges = plain_row(container, compact ? 4 : 8);
	lv_obj_set_flex_align(badges, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

	// The rate and the depth the host settled on, in the shape the track lists
	// use. A container rather than a painted label so the fill hugs the text
	// whatever it turns out to be.
	lv_obj_t *chip = lv_obj_create(badges);
	lv_obj_set_size(chip, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
	lv_obj_add_style(chip, &theme_style_card_pressed, 0);
	lv_obj_set_style_radius(chip, bp_tile_radius(), 0);
	lv_obj_set_style_border_width(chip, 0, 0);
	lv_obj_set_style_shadow_width(chip, 0, 0);
	lv_obj_set_style_pad_hor(chip, compact ? 6 : 10, 0);
	lv_obj_set_style_pad_ver(chip, compact ? 2 : 5, 0);
	lv_obj_set_scrollable(chip, false);
	lv_obj_set_clickable(chip, false);

	chip_label = lv_label_create(chip);
	lv_obj_add_style(chip_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(chip_label, compact ? &font_ui_14 : &font_ui_20, 0);
	lv_label_set_text(chip_label, "--");
	lv_obj_center(chip_label);

	// No theme_style_icon: the quality marks carry their own colours, and a
	// recolour to the text colour would flatten DSD into the same grey as the
	// rest of the page. That is how the track lists draw them too.
	quality_icon = lv_image_create(badges);
	lv_image_set_src(quality_icon, &icon_quality_hifi);
	lv_obj_set_clickable(quality_icon, false);

	status_dot = lv_obj_create(badges);
	lv_obj_remove_style_all(status_dot);
	lv_obj_set_size(status_dot, compact ? 8 : 10, compact ? 8 : 10);
	lv_obj_set_style_radius(status_dot, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_bg_opa(status_dot, LV_OPA_20, 0);
	lv_obj_set_style_bg_color(status_dot, theme()->text_secondary, 0);
	lv_obj_set_clickable(status_dot, false);

	// -----------------------------------------------------------------------
	// The hero: the rate, and the format on a round badge
	// -----------------------------------------------------------------------
	lv_obj_t *hero = plain_row(container, compact ? 6 : 12);
	lv_obj_set_height(hero, hero_h);

	// The rate sits in a box of its own, and the box is the retry target: the
	// whole left half of the hero answers a tap, not just the pixels the digits
	// happen to cover. The line is centred inside it, so the number reads as
	// centred in the hero whatever its width.
	lv_obj_t *hero_text = plain_row(hero, 0);
	lv_obj_set_width(hero_text, 0);
	lv_obj_set_height(hero_text, lv_pct(100));
	lv_obj_set_flex_grow(hero_text, 1);
	lv_obj_set_flex_align(hero_text, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_clickable(hero_text, true);
	lv_obj_add_event_cb(hero_text, retry_cb, LV_EVENT_CLICKED, NULL);

	// A spangroup because the number and its unit are two sizes on one line:
	// font_ui_72 is the screensaver clock's size, which is what the rate is
	// worth, and the unit is set beside it two steps down instead of being
	// left to look like part of the number. Sized to what it holds -- an
	// expanded group stays on one line -- so the box above can centre it.
	hero_group = lv_spangroup_create(hero_text);
	lv_obj_set_size(hero_group, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
	lv_spangroup_set_mode(hero_group, LV_SPAN_MODE_EXPAND);
	lv_obj_add_style(hero_group, &theme_style_text, 0);
	lv_obj_set_style_text_font(hero_group, &font_ui_72, 0);
	lv_spangroup_set_align(hero_group, LV_TEXT_ALIGN_CENTER);

	rate_span = lv_spangroup_add_span(hero_group);
	lv_span_set_text(rate_span, "--");
	lv_style_set_text_font(lv_span_get_style(rate_span), &font_ui_72);
	lv_style_set_text_color(lv_span_get_style(rate_span), theme()->text_primary);

	unit_span = lv_spangroup_add_span(hero_group);
	lv_span_set_text(unit_span, " kHz");
	lv_style_set_text_font(lv_span_get_style(unit_span), &font_ui_22);
	lv_style_set_text_color(lv_span_get_style(unit_span), theme()->text_secondary);
	lv_spangroup_refresh(hero_group);

	// The round PCM/DSD badge, and the second half of the retry target.
	lv_obj_t *format_badge = lv_btn_create(hero);
	lv_obj_set_size(format_badge, circle_side, circle_side);
	lv_obj_add_style(format_badge, &theme_style_card_pressed, 0);
	lv_obj_set_style_radius(format_badge, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_border_width(format_badge, 0, 0);
	lv_obj_set_style_shadow_width(format_badge, 0, 0);
	lv_obj_set_style_pad_all(format_badge, 0, 0);
	lv_obj_add_event_cb(format_badge, retry_cb, LV_EVENT_CLICKED, NULL);

	format_label = lv_label_create(format_badge);
	lv_obj_add_style(format_label, &theme_style_text, 0);
	lv_obj_set_style_text_font(format_label, compact ? &font_ui_20_bold : &font_ui_32, 0);
	lv_label_set_text(format_label, "PCM");
	lv_obj_center(format_label);

	// -----------------------------------------------------------------------
	// The card of three settings
	// -----------------------------------------------------------------------
	lv_obj_t *card = lv_obj_create(container);
	lv_obj_set_width(card, lv_pct(100));
	lv_obj_set_height(card, LV_SIZE_CONTENT);
	lv_obj_add_style(card, &theme_style_card, 0);
	lv_obj_set_style_radius(card, bp_tile_radius(), 0);
	lv_obj_set_style_border_width(card, 0, 0);
	lv_obj_set_style_shadow_width(card, 0, 0);
	lv_obj_set_style_pad_all(card, compact ? 8 : 20, 0);
	lv_obj_set_style_pad_row(card, compact ? 6 : 12, 0);
	lv_obj_set_style_margin_top(card, compact ? 2 : 6, 0);
	lv_obj_set_scrollable(card, false);
	lv_obj_set_event_bubble(card, true);
	lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

	lv_obj_t *names = plain_row(card, compact ? 4 : 8);
	// Tops rather than centres, so a heading that has wrapped to two lines --
	// the middle one on the V1 -- does not push its shorter neighbours down;
	// and spread, so the slack the percentages leave lands between the columns
	// rather than all of it at the right edge.
	lv_obj_set_flex_align(names, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
	column_label(names, "dac_eq", compact);
	column_label(names, "dac_output_mode", compact);
	column_label(names, "gain", compact); // the settings pages' own word for it

	lv_obj_t *values = plain_row(card, compact ? 4 : 8);
	lv_obj_set_flex_align(values, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	value_button(values, value_h, compact, eq_cb, &eq_pill);
	lv_obj_add_event_cb(eq_pill.button, dsp_long_press_cb, LV_EVENT_LONG_PRESSED, NULL);
	value_button(values, value_h, compact, output_cb, &out_pill);
	value_button(values, value_h, compact, gain_cb, &gain_pill);

	// -----------------------------------------------------------------------
	// What the mode is doing
	// -----------------------------------------------------------------------
	status_label = lv_label_create(container);
	lv_obj_set_width(status_label, lv_pct(100));
	lv_label_set_long_mode(status_label, LV_LABEL_LONG_WRAP);
	lv_obj_set_style_text_align(status_label, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_add_style(status_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(status_label, compact ? &font_ui_14 : &font_ui_22, 0);
	lv_obj_set_style_margin_top(status_label, compact ? 2 : 8, 0);
	lv_label_set_text(status_label, "");

	// -----------------------------------------------------------------------
	// The corners, the events and the poll
	// -----------------------------------------------------------------------
	charge_btn = corner_button(cfg, 0, &icon_zap, &charge_glyph);
	lv_obj_add_event_cb(charge_btn, charge_cb, LV_EVENT_CLICKED, NULL);
	// settingsrow_title reserves CORNER_BTN_SIZE on the right, but the settings
	// container spans the whole screen and is built after this button, so the
	// button must come to the front to stay reachable.
	lv_obj_move_foreground(charge_btn);
	lv_obj_set_style_opa(charge_glyph, LV_OPA_40, 0);
	refresh_charge_glyph();

	lv_obj_add_event_cb(dacpage_screen, loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_add_event_cb(dacpage_screen, page_refresh_cb, LV_EVENT_REFRESH, NULL);
	switcher_set_back_guard(dacpage_screen, back_guard);
	// The buttons' fills and the rate line's two colours are written by hand, so
	// a change of accent has to come back through here.
	theme_register_refresh(refresh_theme);

	forget_pills();
	refresh();

	poll_timer = lv_timer_create(poll_cb, 500, NULL);
	(void)poll_timer;
}
