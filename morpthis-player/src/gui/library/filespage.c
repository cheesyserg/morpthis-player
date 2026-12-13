#include "filespage.h"

#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "lvgl/lvgl.h"

#include "src/gui/shell/confirm.h"
#include "src/gui/board_profile.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/shell/gui.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/keyboard.h"
#include "src/gui/library/pictureview.h"
#include "src/gui/library/textview.h"
#include "src/gui/nowplaying/coverflow.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/popover.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/system/core/lang.h"
#include "src/system/core/utils.h"
#include "src/system/device/system.h"
#include "src/system/playback/playlist.h"

lv_obj_t *filespage_screen;

// The tap a gesture ends with is not a tap. LVGL sends CLICKED to whatever the
// finger was on when it lifted, and for a swipe-back that is the row the swipe
// began on, so a tap handler has to ignore a click that closed a drag. Same
// guard the browser, the media lists and the grid pages use.
static bool gesture_not_tap(void) {
	return player_sheet_drag_active() || switcher_back_drag_active() || coverflow_drag_active();
}

// How deep the page will follow a path, and how many entries it will list from
// one folder. Both are limits against a pathological card rather than against
// any real one: a folder with more than this in it is already unusable as a
// list. What the cap leaves out goes in the log, because a file manager that
// drops entries without saying so is worse than one with a limit.
#define MAX_ENTRIES 2000
#define PATH_MAX_LEN 640

// The listing is a fixed pool of rows over the entries, not one widget per
// file. A folder can hold MAX_ENTRIES names, and LVGL's scroll moves every
// descendant of the scroller on every event: with a widget per file, an eight
// hundred file folder is eight hundred rows walked per frame, whether or not
// they are on screen. The pool bounds that work the same way the library lists
// bound theirs.
//
// It also bounds the stat()s. A row asks the card for a file's size only when
// it is bound, which is once per row entering the band, rather than once per
// file while opening the folder.
#define FILE_ROW_POOL 12
#define FILE_ROW_PITCH (ROW_HEIGHT + FILE_ROW_GAP)

// This page was written only for the 480-px players: at 76 px a row the V1
// showed three of them.  Every number a row is built from goes through
// bp_pick() now, to the same 44 px row the library lists use.
#define ROW_HEIGHT bp_pick(44, 76)
#define FILE_ROW_RADIUS bp_pick(10, 12)
#define FILE_ROW_PAD_HOR bp_pick(8, 16)
#define FILE_ROW_GAP bp_pick(8, 14)
#define FILE_ROW_DOTS bp_pick(28, 44)
#define FILE_NAME_FONT (bp_is_tempotec_v1() ? &font_ui_16 : &font_ui_22)
#define FILE_SIZE_FONT (bp_is_tempotec_v1() ? &font_ui_14 : &font_ui_18)

typedef struct {
	char *name;	 // in the pool
	bool dir;
	bool size_known;
	long long size;
} entry_t;

typedef struct {
	lv_obj_t *button;
	lv_obj_t *glyph;
	lv_obj_t *label;
	lv_obj_t *size_label;
	lv_obj_t *dots;
	int index;
} file_row_t;

static char root_path[PATH_MAX_LEN];  // the card, which is as far up as this goes
static char path[PATH_MAX_LEN];		  // the folder on screen

static entry_t *entries;
static int entry_count;
static int skipped;		   // entries the cap left out

// Set while rebuild() is pulling the list apart and putting it back.
//
// Emptying a scrolling list changes how much there is to scroll, and LVGL says
// so with an LV_EVENT_SCROLL -- delivered from inside lv_obj_clean(), while the
// entries still belong to the folder being left. Taken as "scrolled near the
// end, build some more", that would append rows of the outgoing folder to the
// list of the incoming one.
static bool rebuilding;

static lv_obj_t *file_list;
static lv_obj_t *file_body;
static lv_obj_t *empty_label;
static lv_obj_t *title_label;
static file_row_t file_rows[FILE_ROW_POOL];
static int file_pool_first = -1;


// The name dialog, in the shape the playlist page uses: a full-screen layer
// with the field at the top and the shared keyboard at the bottom.
static lv_obj_t *name_layer;
static lv_obj_t *name_heading;
static lv_obj_t *name_field;
static keyboard_t *name_keyboard;

// What the dialog is naming: a folder being created, or the entry below.
static bool naming_new_folder;
static char acting_on[NAME_MAX + 1];

// ---------------------------------------------------------------------------
// Moving and copying
//
// Both need a second thing the rest of the page does not: somewhere to put it.
// That is the picker layer -- the same walk as the page itself, folders only,
// with the button that says "here" at the bottom.
//
// And both can take a while. A copy is bounded by how big the file is, which on
// a music card is half a gigabyte often enough, and a move across the card is a
// rename and instant -- until it is not, and then it is a copy. So the work
// happens on a thread with the modal up, and the page hears about it through
// gui_post(): the alternative is an interface frozen for a minute, which on a
// single core is what doing it here would mean.
// ---------------------------------------------------------------------------

typedef enum {
	OP_NONE = 0,
	OP_MOVE,
	OP_COPY,
} op_t;

static op_t pending_op;
static char op_source[PATH_MAX_LEN + NAME_MAX + 2];	 // what is being moved or copied
static char op_target[PATH_MAX_LEN + NAME_MAX + 2];	 // where it is going, name and all
static bool op_ok;

// How far along it is, in bytes rather than in files: a folder holding one
// album and a hundred cover thumbnails would otherwise stand at 1% and then
// jump to the end.
//
// The total is counted by the worker and not by op_start(), because a move
// within the card is a rename and has no length worth counting -- it is only
// when the rename fails and the move becomes a copy that there is anything to
// measure. A total of zero means "no bar", which is exactly right for both the
// rename and the moment before the walk has finished.
static pthread_mutex_t op_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t op_total_bytes;
static uint64_t op_done_bytes;
static lv_timer_t *op_progress_timer;

static lv_obj_t *pick_layer;
static lv_obj_t *pick_list;
static lv_obj_t *pick_title;
static lv_obj_t *pick_here_btn;
static lv_obj_t *pick_here_label;
static char pick_path[PATH_MAX_LEN];

// The picker is a folder list of its own, and a card's root can hold as many
// folders as the file list holds entries. It gets the same treatment: one
// canvas, a fixed pool of rows over it, and the names kept in one array that a
// row reads from when it is bound, rather than a copy owned by each row.
#define PICK_ROW_POOL 12
#define PICK_ROW_GAP 8
#define PICK_ROW_PITCH (ROW_HEIGHT + PICK_ROW_GAP)

typedef struct {
	lv_obj_t *button;
	lv_obj_t *label;
	int index;
} pick_row_t;

static lv_obj_t *pick_body;
static pick_row_t pick_rows[PICK_ROW_POOL];
static int pick_pool_first = -1;
static char (*pick_names)[NAME_MAX + 1];
static int pick_name_count;

static void rebuild(void);

// ---------------------------------------------------------------------------
// what a file is
// ---------------------------------------------------------------------------

// The glyph for a name, by its extension. The same families the transfer page
// draws in a browser, so the card looks the same from both ends.
static const char *ext_of(const char *name) {
	const char *dot = strrchr(name, '.');
	return dot ? dot + 1 : "";
}

static bool ext_in(const char *ext, const char *const *list) {
	for (int i = 0; list[i]; i++) {
		if (strcasecmp(ext, list[i]) == 0) {
			return true;
		}
	}
	return false;
}

static const char *const EXT_AUDIO[] = {"iso", "dff", "dsf", "dts", "ape", "flac", "aif", "aiff", "wav",
										"m4a", "aac", "mp2", "mp3", "ogg", "oga", "wma", "opus", "dsd",
										"wv",  "mpc", "tak", "tta", NULL};
static const char *const EXT_AUDIOBOOK[] = {"m4b", "aa", "aax", NULL};
static const char *const EXT_PLAYLIST[] = {"m3u", "m3u8", "cue", NULL};
static const char *const EXT_IMAGE[] = {"bmp", "png", "jpg", "jpeg", "gif", "webp", NULL};
static const char *const EXT_PICTURE[] = {"png", "jpg", "jpeg", NULL};
static const char *const EXT_TEXT[] = {"lrc", "txt", "t", "ini", "nfo", NULL};
static const char *const EXT_FIRMWARE[] = {"upt", NULL};
static const char *const EXT_GAME[] = {"gb", "gbc", "sav", NULL};

static const lv_image_dsc_t *glyph_for(const entry_t *entry) {
	if (entry->dir) {
		return &icon_folder;
	}
	const char *ext = ext_of(entry->name);
	if (ext_in(ext, EXT_AUDIO)) {
		return &icon_files_music;
	}
	if (ext_in(ext, EXT_AUDIOBOOK)) {
		return &icon_files_audiobook;
	}
	if (ext_in(ext, EXT_PLAYLIST)) {
		return &icon_files_playlist;
	}
	if (ext_in(ext, EXT_IMAGE)) {
		return &icon_files_image;
	}
	if (ext_in(ext, EXT_TEXT)) {
		return &icon_files_text;
	}
	if (ext_in(ext, EXT_FIRMWARE)) {
		return &icon_files_update;
	}
	if (ext_in(ext, EXT_GAME)) {
		return &icon_files_game;
	}
	return &icon_file;
}

// A name with any of the extensions above is a file and there is nothing to ask
// the card about. Only names that could go either way are worth a stat -- which
// on exFAT, where readdir fills in no type at all, is what keeps opening a
// folder of eight hundred tracks from being eight hundred stats.
static bool ext_is_known(const char *name) {
	const char *ext = ext_of(name);
	return ext[0] && (ext_in(ext, EXT_AUDIO) || ext_in(ext, EXT_AUDIOBOOK) || ext_in(ext, EXT_PLAYLIST) ||
					  ext_in(ext, EXT_IMAGE) || ext_in(ext, EXT_TEXT) || ext_in(ext, EXT_FIRMWARE) ||
					  ext_in(ext, EXT_GAME));
}

// The player's own way of putting a size on screen, the same one the transfer
// page uses. Integer arithmetic on purpose: this runs when a row is bound, in
// the middle of a scroll, and a printf floating-point conversion is a detour
// through the C library for two digits nobody needs more precisely than this.
static void human_size(long long bytes, char *out, size_t size) {
	if (bytes < 0) {
		bytes = 0;
	}
	if (bytes >= 1073741824LL) {
		long long whole = bytes / 1073741824LL;
		long long rem = bytes % 1073741824LL;
		long long frac = (rem * 100 + 536870912LL) / 1073741824LL;
		if (frac >= 100) {
			whole++;
			frac -= 100;
		}
		snprintf(out, size, "%lld.%02lld GB", whole, frac);
	} else if (bytes >= 1048576LL) {
		long long whole = bytes / 1048576LL;
		long long rem = bytes % 1048576LL;
		long long frac = (rem * 10 + 524288LL) / 1048576LL;
		if (frac >= 10) {
			whole++;
			frac -= 10;
		}
		snprintf(out, size, "%lld.%lld MB", whole, frac);
	} else if (bytes >= 1024LL) {
		snprintf(out, size, "%lld KB", bytes / 1024);
	} else {
		snprintf(out, size, "%lld B", bytes);
	}
}

// Joins the folder on screen with one of its entries. False when the result
// would not fit, and then it is a refusal and not a shortened path: everything
// here acts on what this builds, and a truncated path names a different file --
// which for the delete below would be a different file deleted.
static bool child_path(const char *name, char *out, size_t size) {
	int wrote = snprintf(out, size, "%s/%s", path, name);
	if (wrote < 0 || (size_t)wrote >= size) {
		out[0] = '\0';
		return false;
	}
	return true;
}

// ---------------------------------------------------------------------------
// reading a folder
// ---------------------------------------------------------------------------

static void entries_free(void) {
	for (int i = 0; i < entry_count; i++) {
		free(entries[i].name);
	}
	free(entries);
	entries = NULL;
	entry_count = 0;
	skipped = 0;
}

// Folders first, then by name, the way every list on this device is ordered.
static int entry_cmp(const void *a, const void *b) {
	const entry_t *x = a, *y = b;
	if (x->dir != y->dir) {
		return x->dir ? -1 : 1;
	}
	return strcasecmp(x->name, y->name);
}

static void read_folder(void) {
	entries_free();

	DIR *dir = opendir(path);
	if (!dir) {
		return;
	}

	entries = calloc(MAX_ENTRIES, sizeof(*entries));
	if (!entries) {
		closedir(dir);
		return;
	}

	struct dirent *de;
	while ((de = readdir(dir)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
			continue;
		}
		// Unlike the music browser, a dot file is shown: a file manager that
		// hides files is not one, and .local is exactly the kind of folder
		// somebody opens this page to look inside. What stays out is the junk a
		// desktop leaves behind, which is not the user's and never was.
		if (playlist_is_junk_name(de->d_name)) {
			continue;
		}

		if (entry_count >= MAX_ENTRIES) {
			skipped++;
			continue;
		}

		bool is_dir;
		if (de->d_type == DT_DIR) {
			is_dir = true;
		} else if (de->d_type == DT_REG || de->d_type == DT_LNK) {
			is_dir = false;
		} else if (ext_is_known(de->d_name)) {
			is_dir = false;
		} else {
			char full[PATH_MAX_LEN + NAME_MAX + 2];
			struct stat st;
			is_dir = child_path(de->d_name, full, sizeof(full)) && stat(full, &st) == 0 && S_ISDIR(st.st_mode);
		}

		entries[entry_count].name = strdup(de->d_name);
		if (!entries[entry_count].name) {
			break;
		}
		entries[entry_count].dir = is_dir;
		entry_count++;
	}
	closedir(dir);

	if (skipped > 0) {
		fprintf(stderr, "files: '%s' holds more than %d entries, %d not listed\n", path, MAX_ENTRIES, skipped);
	}

	qsort(entries, (size_t)entry_count, sizeof(*entries), entry_cmp);
}

// ---------------------------------------------------------------------------
// the actions
// ---------------------------------------------------------------------------

// Deletes a folder and everything in it. Written out rather than shelling out
// to `rm -rf`: there is no shell on the device worth trusting with a path the
// user typed, and this way a name with a quote in it is just a name.
static bool remove_tree(const char *target) {
	struct stat st;
	if (lstat(target, &st) != 0) {
		return false;
	}
	if (!S_ISDIR(st.st_mode)) {
		return unlink(target) == 0;
	}

	DIR *dir = opendir(target);
	if (!dir) {
		return false;
	}
	bool ok = true;
	struct dirent *de;
	while ((de = readdir(dir)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
			continue;
		}
		char child[PATH_MAX_LEN + NAME_MAX + 2];
		snprintf(child, sizeof(child), "%s/%s", target, de->d_name);
		if (!remove_tree(child)) {
			ok = false;
		}
	}
	closedir(dir);
	return rmdir(target) == 0 && ok;
}

// ---------------------------------------------------------------------------
// copying
// ---------------------------------------------------------------------------

#define COPY_CHUNK (64 * 1024)

// What the whole job amounts to. lstat, not stat: a symlink counts as the few
// bytes of its own name and not as whatever it points at, which is also how it
// will be copied.
static uint64_t tree_bytes(const char *target) {
	struct stat st;
	if (lstat(target, &st) != 0) {
		return 0;
	}
	if (!S_ISDIR(st.st_mode)) {
		return (uint64_t)st.st_size;
	}

	DIR *dir = opendir(target);
	if (!dir) {
		return 0;
	}
	uint64_t total = 0;
	struct dirent *de;
	while ((de = readdir(dir)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
			continue;
		}
		char child[PATH_MAX_LEN + NAME_MAX + 2];
		int wrote = snprintf(child, sizeof(child), "%s/%s", target, de->d_name);
		if (wrote < 0 || (size_t)wrote >= sizeof(child)) {
			continue; // too deep to name: copy_tree will not copy it either
		}
		total += tree_bytes(child);
	}
	closedir(dir);
	return total;
}

static void op_advance(size_t bytes) {
	pthread_mutex_lock(&op_lock);
	op_done_bytes += bytes;
	pthread_mutex_unlock(&op_lock);
}

static bool copy_file(const char *from, const char *to) {
	FILE *in = fopen(from, "rb");
	if (!in) {
		return false;
	}
	FILE *out = fopen(to, "wb");
	if (!out) {
		fclose(in);
		return false;
	}

	char *buffer = malloc(COPY_CHUNK);
	if (!buffer) {
		fclose(in);
		fclose(out);
		unlink(to);
		return false;
	}

	bool ok = true;
	size_t got;
	while ((got = fread(buffer, 1, COPY_CHUNK, in)) > 0) {
		if (fwrite(buffer, 1, got, out) != got) {
			ok = false;
			break;
		}
		op_advance(got);
	}
	if (ferror(in)) {
		ok = false;
	}

	free(buffer);
	fclose(in);
	if (fclose(out) != 0) {
		ok = false;
	}
	// A half-written copy is worse than none: it looks like a file and plays
	// like a corrupt one.
	if (!ok) {
		unlink(to);
	}
	return ok;
}

static bool copy_tree(const char *from, const char *to) {
	struct stat st;
	if (lstat(from, &st) != 0) {
		return false;
	}
	if (!S_ISDIR(st.st_mode)) {
		return copy_file(from, to);
	}

	if (mkdir(to, 0777) != 0) {
		return false;
	}

	DIR *dir = opendir(from);
	if (!dir) {
		return false;
	}
	bool ok = true;
	struct dirent *de;
	while ((de = readdir(dir)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
			continue;
		}
		char child_from[PATH_MAX_LEN + NAME_MAX + 2];
		char child_to[PATH_MAX_LEN + NAME_MAX + 2];
		int a = snprintf(child_from, sizeof(child_from), "%s/%s", from, de->d_name);
		int b = snprintf(child_to, sizeof(child_to), "%s/%s", to, de->d_name);
		if (a < 0 || (size_t)a >= sizeof(child_from) || b < 0 || (size_t)b >= sizeof(child_to)) {
			ok = false; // too deep to name, so too deep to copy
			continue;
		}
		if (!copy_tree(child_from, child_to)) {
			ok = false;
		}
	}
	closedir(dir);
	return ok;
}

// ---------------------------------------------------------------------------
// the thread that does it, and the way back
// ---------------------------------------------------------------------------

// Reads the two counters and moves the bar. It runs on the interface thread and
// the worker never touches LVGL, which is the whole reason for the counters:
// the alternative is a gui_post() per chunk, and a 64 KB chunk of a gigabyte is
// sixteen thousand of them.
#define OP_PROGRESS_MS 200

static void op_progress_cb(lv_timer_t *timer) {
	(void)timer;

	pthread_mutex_lock(&op_lock);
	uint64_t total = op_total_bytes;
	uint64_t done = op_done_bytes;
	pthread_mutex_unlock(&op_lock);

	// Nothing to show until the walk has a total: a rename never gets one, and
	// a bar at nought over a job that has already finished is a lie.
	gui_modal_progress(total > 0 ? (int)((done * 100) / total) : -1);
}

static void op_progress_stop(void) {
	if (op_progress_timer) {
		lv_timer_delete(op_progress_timer);
		op_progress_timer = NULL;
	}
}

static void op_finished(void *user) {
	(void)user;

	op_progress_stop();
	gui_modal_hide();
	if (op_ok) {
		toast_success(pending_op == OP_MOVE ? "files_moved" : "files_copied");
	} else {
		gui_notify_popup(pending_op == OP_MOVE ? "files_could_not_move_it" : "files_could_not_copy_it");
	}
	pending_op = OP_NONE;
	storage_card_files_recheck(); // a database may have been moved away
	rebuild();
}

// Runs on a thread of its own, except where op_start() could not have one: then
// it runs on the interface thread and `arg` is the marker saying so, which is
// the one case allowed to touch LVGL.
static void *op_worker(void *arg) {
	bool on_gui = arg != NULL;
	if (!on_gui) {
		// Only a thread of its own is moved out of the interface's way; the
		// interface thread is the one every tap is waiting on.
		thread_be_background("filesop");
	}

	if (pending_op == OP_MOVE) {
		// Within one card a move is a rename and costs nothing. Across a
		// boundary the kernel says EXDEV and there is no shortcut: it becomes a
		// copy and then a delete, in that order, so a failure halfway leaves the
		// original where it was.
		op_ok = rename(op_source, op_target) == 0;
		if (!op_ok) {
			// Only now is there anything to count, and the count is worth its
			// own walk of the tree: without it the bar has no scale, and a walk
			// costs one stat per file against a read and a write of every byte.
			uint64_t total = tree_bytes(op_source);
			pthread_mutex_lock(&op_lock);
			op_total_bytes = total;
			pthread_mutex_unlock(&op_lock);

			op_ok = copy_tree(op_source, op_target) && remove_tree(op_source);
		}
	} else {
		uint64_t total = tree_bytes(op_source);
		pthread_mutex_lock(&op_lock);
		op_total_bytes = total;
		pthread_mutex_unlock(&op_lock);

		op_ok = copy_tree(op_source, op_target);
	}

	if (on_gui) {
		// Nothing was posted because nothing had to be: the job ran inside
		// op_start(), on the thread that owns the modal and the timer.
		op_finished(NULL);
		return NULL;
	}

	// The ring can be full, and gui_post() is the only way back to the interface
	// thread -- which drains it every loop -- so wait for room rather than leave
	// the modal standing over a finished job, swallowing every tap. Nothing of
	// LVGL is touched from here, and pending_op belongs to the other thread.
	while (!gui_post(op_finished, NULL)) {
		usleep(20 * 1000);
	}
	return NULL;
}

static void op_start(void) {
	pthread_mutex_lock(&op_lock);
	op_total_bytes = 0;
	op_done_bytes = 0;
	pthread_mutex_unlock(&op_lock);

	gui_modal_show(NULL, theme()->accent, pending_op == OP_MOVE ? "moving" : "copying", NULL);

	pthread_t thread;
	if (pthread_create(&thread, NULL, op_worker, NULL) != 0) {
		// No thread to be had: do it here rather than not at all, and accept
		// the pause. No timer either: nothing would run it, since the interface
		// thread is the one inside the copy -- and the marker is what tells
		// op_worker() that the modal can be taken down from there when it ends.
		op_worker((void *)1);
		return;
	}
	pthread_detach(thread);

	op_progress_stop();
	op_progress_timer = lv_timer_create(op_progress_cb, OP_PROGRESS_MS, NULL);
}

static void delete_confirmed(void *user) {
	(void)user;
	if (!acting_on[0]) {
		return;
	}

	char full[PATH_MAX_LEN + NAME_MAX + 2];
	bool ok = child_path(acting_on, full, sizeof(full)) && remove_tree(full);
	acting_on[0] = '\0';

	if (ok) {
		toast_success("files_deleted");
	} else {
		gui_notify_popup("files_could_not_delete_it");
	}
	// Whatever was deleted, if it was one of the player's databases -- or the
	// folder holding them -- the open copy has to let go of it.
	storage_card_files_recheck();
	rebuild();
}

static void menu_delete_action(void *user) {
	(void)user;
	if (!acting_on[0]) {
		return;
	}
	// The name goes in the question, because on a list of forty rows the one the
	// menu belongs to is not obvious by the time the dialog is up. Formatted
	// here and passed as the title: confirm_show() puts its message through
	// tr(), and a file name is not a translation key.
	char question[NAME_MAX + 64];
	snprintf(question, sizeof(question), tr("files_delete_x_question"), acting_on);
	confirm_show(question, NULL, "delete", delete_confirmed, NULL);
}

static void name_layer_show(const char *heading, const char *initial) {
	lv_label_set_text(name_heading, tr(heading));
	lv_textarea_set_text(name_field, initial ? initial : "");
	keyboard_reset(name_keyboard);
	keyboard_set_field(name_keyboard, name_field);
	lv_obj_set_hidden(name_layer, false);
	lv_obj_move_foreground(name_layer);
}

static void name_layer_hide(void) {
	lv_obj_set_hidden(name_layer, true);
	acting_on[0] = '\0';
	naming_new_folder = false;
}

// ---------------------------------------------------------------------------
// choosing where
// ---------------------------------------------------------------------------

static void pick_rebuild(void);

static void pick_row_cb(lv_event_t *e) {
	if (gesture_not_tap()) {
		return;
	}
	pick_row_t *row = lv_event_get_user_data(e);
	if (!row || row->index < 0 || row->index >= pick_name_count) {
		return;
	}
	const char *name = pick_names[row->index];
	char next[PATH_MAX_LEN];
	int wrote = snprintf(next, sizeof(next), "%s/%s", pick_path, name);
	if (wrote < 0 || (size_t)wrote >= sizeof(next)) {
		gui_notify_popup("files_too_deep");
		return;
	}
	snprintf(pick_path, sizeof(pick_path), "%s", next);
	pick_rebuild();
	lv_obj_scroll_to_y(pick_list, 0, LV_ANIM_OFF);
}

// Folders only: nothing else can be a destination, and a list of every track on
// the card would bury the three folders that can.
static int pick_name_cmp(const void *a, const void *b) { return strcasecmp((const char *)a, (const char *)b); }

static void pick_row_bind(pick_row_t *row, int index) {
	if (row->index == index) {
		return;
	}
	if (index < 0 || index >= pick_name_count) {
		row->index = -1;
		lv_obj_set_hidden(row->button, true);
		return;
	}
	row->index = index;
	lv_obj_set_hidden(row->button, false);
	lv_obj_set_y(row->button, index * PICK_ROW_PITCH);
	lv_label_set_text(row->label, pick_names[index]);
}

static int pick_pool_first_for(void) {
	if (pick_name_count <= 0) {
		return 0;
	}
	int scroll = lv_obj_get_scroll_y(pick_list);
	if (scroll < 0) {
		scroll = 0;
	}
	int first = scroll / PICK_ROW_PITCH - 1;
	if (first + PICK_ROW_POOL > pick_name_count) {
		first = pick_name_count - PICK_ROW_POOL;
	}
	if (first < 0) {
		first = 0;
	}
	return first;
}

static void pick_window_update(void) {
	int first = pick_pool_first_for();
	for (int i = 0; i < PICK_ROW_POOL; i++) {
		int index = first + i;
		pick_row_bind(&pick_rows[index % PICK_ROW_POOL], index < pick_name_count ? index : -1);
	}
	pick_pool_first = first;
}

static void pick_scroll_cb(lv_event_t *e) {
	(void)e;
	if (pick_pool_first_for() != pick_pool_first) {
		pick_window_update();
	}
}

static void pick_rows_reset(void) {
	for (int i = 0; i < PICK_ROW_POOL; i++) {
		pick_rows[i].index = -2; // the folder under this row is a different one now
		lv_obj_set_hidden(pick_rows[i].button, true);
	}
	pick_pool_first = -1;
}

static void pick_rebuild(void) {
	free(pick_names);
	pick_names = NULL;
	pick_name_count = 0;

	const char *slash = strrchr(pick_path, '/');
	lv_label_set_text(pick_title, strcmp(pick_path, root_path) == 0 ? tr("file_explorer") : (slash ? slash + 1 : pick_path));
	lv_label_set_text(pick_here_label, tr(pending_op == OP_MOVE ? "files_move_here" : "files_copy_here"));

	DIR *dir = opendir(pick_path);
	if (!dir) {
		pick_rows_reset();
		lv_obj_set_height(pick_body, 0);
		lv_obj_scroll_to_y(pick_list, 0, LV_ANIM_OFF);
		return;
	}

	// Names first, then rows, so they come out in order without a second walk.
	char (*names)[NAME_MAX + 1] = calloc(MAX_ENTRIES, NAME_MAX + 1);
	int count = 0;
	if (names) {
		struct dirent *de;
		while ((de = readdir(dir)) != NULL && count < MAX_ENTRIES) {
			if (de->d_name[0] == '.' || playlist_is_junk_name(de->d_name)) {
				continue;
			}
			char full[PATH_MAX_LEN + NAME_MAX + 2];
			int wrote = snprintf(full, sizeof(full), "%s/%s", pick_path, de->d_name);
			if (wrote < 0 || (size_t)wrote >= sizeof(full)) {
				continue;
			}
			struct stat st;
			if (de->d_type != DT_DIR && !(de->d_type == DT_UNKNOWN && stat(full, &st) == 0 && S_ISDIR(st.st_mode))) {
				continue;
			}
			snprintf(names[count], NAME_MAX + 1, "%s", de->d_name);
			count++;
		}
	}
	closedir(dir);

	if (!names) {
		pick_rows_reset();
		lv_obj_set_height(pick_body, 0);
		lv_obj_scroll_to_y(pick_list, 0, LV_ANIM_OFF);
		return;
	}

	// qsort rather than the pairwise pass this used to run: a card root holding
	// hundreds of folders made opening the picker quadratic.
	if (count > 1) {
		qsort(names, (size_t)count, NAME_MAX + 1, pick_name_cmp);
	}

	pick_names = names;
	pick_name_count = count;
	pick_rows_reset();
	lv_obj_set_height(pick_body, count > 0 ? count * PICK_ROW_PITCH - PICK_ROW_GAP : 0);
	// Back to the top before binding, so the pool holds the first screenful of
	// this folder rather than whatever was under the scroll position of the last.
	lv_obj_scroll_to_y(pick_list, 0, LV_ANIM_OFF);
	pick_window_update();
}

static void pick_hide(void) {
	lv_obj_set_hidden(pick_layer, true);
	pending_op = OP_NONE;
	acting_on[0] = '\0';
}

static void pick_cancel_cb(lv_event_t *e) {
	(void)e;
	pick_hide();
}

// True when `inner` is `outer` or lies under it. What it is for: a folder
// cannot be moved or copied into itself or into one of its own children --
// a move would make it unreachable, a copy would not end.
static bool path_is_within(const char *inner, const char *outer) {
	size_t n = strlen(outer);
	if (strncmp(inner, outer, n) != 0) {
		return false;
	}
	return inner[n] == '\0' || inner[n] == '/';
}

static void pick_here_cb(lv_event_t *e) {
	(void)e;
	if (pending_op == OP_NONE || !acting_on[0]) {
		return;
	}

	char source[PATH_MAX_LEN + NAME_MAX + 2];
	char target[PATH_MAX_LEN + NAME_MAX + 2];
	int wrote = snprintf(target, sizeof(target), "%s/%s", pick_path, acting_on);
	if (!child_path(acting_on, source, sizeof(source)) || wrote < 0 || (size_t)wrote >= sizeof(target)) {
		gui_notify_popup("files_too_deep");
		return;
	}

	if (strcmp(pick_path, path) == 0) {
		gui_notify_popup("files_it_is_already_there");
		return;
	}
	if (path_is_within(pick_path, source)) {
		gui_notify_popup("files_move_into_itself");
		return;
	}
	struct stat st;
	if (lstat(target, &st) == 0) {
		gui_notify_popup("files_name_taken");
		return;
	}

	snprintf(op_source, sizeof(op_source), "%s", source);
	snprintf(op_target, sizeof(op_target), "%s", target);

	lv_obj_set_hidden(pick_layer, true);
	acting_on[0] = '\0';
	op_start();
}

static void pick_show(op_t op) {
	pending_op = op;
	snprintf(pick_path, sizeof(pick_path), "%s", root_path);
	pick_rebuild();
	lv_obj_scroll_to_y(pick_list, 0, LV_ANIM_OFF);
	lv_obj_set_hidden(pick_layer, false);
	lv_obj_move_foreground(pick_layer);
}

static void menu_move_action(void *user) {
	(void)user;
	if (acting_on[0]) {
		pick_show(OP_MOVE);
	}
}

static void menu_copy_action(void *user) {
	(void)user;
	if (acting_on[0]) {
		pick_show(OP_COPY);
	}
}

static void menu_rename_action(void *user) {
	(void)user;
	if (!acting_on[0]) {
		return;
	}
	naming_new_folder = false;
	name_layer_show("rename", acting_on);
}

static void newdir_btn_cb(lv_event_t *e) {
	(void)e;
	acting_on[0] = '\0';
	naming_new_folder = true;
	name_layer_show("files_new_folder", NULL);
}

// A name that would step outside the folder on screen, or overwrite the parent,
// is not a name: everything here joins `path` with a slash, and a '/' in the
// middle of that is a path and not a file name.
static bool name_is_usable(const char *name) {
	return name[0] && strcmp(name, ".") != 0 && strcmp(name, "..") != 0 && strchr(name, '/') == NULL;
}

static void name_accept_cb(lv_event_t *e) {
	(void)e;

	const char *name = lv_textarea_get_text(name_field);
	if (!name_is_usable(name)) {
		gui_notify_popup("files_name_invalid");
		return;
	}

	char target[PATH_MAX_LEN + NAME_MAX + 2];
	if (!child_path(name, target, sizeof(target))) {
		gui_notify_popup("files_name_invalid");
		return;
	}

	// Neither a rename nor a new folder may quietly take the place of something
	// that is already there, which for a rename would be a file deleted by
	// typing.
	struct stat st;
	if (lstat(target, &st) == 0) {
		gui_notify_popup("files_name_taken");
		return;
	}

	bool ok;
	if (naming_new_folder) {
		ok = mkdir(target, 0777) == 0;
		if (!ok) {
			gui_notify_popup("files_create_failed");
		}
	} else {
		char from[PATH_MAX_LEN + NAME_MAX + 2];
		ok = child_path(acting_on, from, sizeof(from)) && rename(from, target) == 0;
		if (!ok) {
			gui_notify_popup("files_could_not_rename_it");
		}
	}

	name_layer_hide();
	if (ok) {
		storage_card_files_recheck(); // a renamed database is a missing one
		rebuild();
	}
}

static void name_cancel_cb(lv_event_t *e) {
	(void)e;
	name_layer_hide();
}

// ---------------------------------------------------------------------------
// the rows
// ---------------------------------------------------------------------------

static void entry_menu_cb(lv_event_t *e) {
	if (gesture_not_tap()) {
		return;
	}
	file_row_t *row = lv_event_get_user_data(e);
	int index = row ? row->index : -1;
	if (index < 0 || index >= entry_count) {
		return;
	}
	snprintf(acting_on, sizeof(acting_on), "%s", entries[index].name);

	static const popover_item_t items[] = {
		{"rename", menu_rename_action, NULL, false},
		{"files_move_to", menu_move_action, NULL, false},
		{"files_copy_to", menu_copy_action, NULL, false},
		{"delete", menu_delete_action, NULL, false},
	};
	popover_show(lv_event_get_target(e), items, 4);
}

static void row_clicked_cb(lv_event_t *e) {
	if (gesture_not_tap()) {
		return;
	}
	file_row_t *row = lv_event_get_user_data(e);
	int index = row ? row->index : -1;
	if (index < 0 || index >= entry_count) {
		return;
	}

	// A text file opens to be read; a JPEG or PNG opens on the picture page.
	// Any other file has nothing to open into, and the tap does nothing: the
	// menu is what the three dots are for, and a row that opens a menu when
	// pressed anywhere is a row that opens one every time a scroll ends on it.
	if (!entries[index].dir) {
		char file[PATH_MAX_LEN];
		const char *ext = ext_of(entries[index].name);
		if (ext_in(ext, EXT_TEXT) && child_path(entries[index].name, file, sizeof(file)) &&
			!textview_open(file)) {
			gui_notify_popup("files_text_unreadable");
		} else if (ext_in(ext, EXT_PICTURE) && child_path(entries[index].name, file, sizeof(file)) &&
				   !pictureview_open(file)) {
			gui_notify_popup("files_text_unreadable");
		}
		return;
	}

	char next[PATH_MAX_LEN];
	if (!child_path(entries[index].name, next, sizeof(next))) {
		gui_notify_popup("files_too_deep");
		return;
	}
	snprintf(path, sizeof(path), "%s", next);
	rebuild();
	lv_obj_scroll_to_y(file_list, 0, LV_ANIM_OFF);
}

static void file_row_show_size(file_row_t *row) {
	entry_t *entry = &entries[row->index];
	if (entry->dir) {
		lv_obj_set_hidden(row->size_label, true);
		return;
	}

	// A stat on the card is the one part of binding a row that can block; ask
	// once per file and keep the answer, so a row scrolled out and back does not
	// ask again.
	if (!entry->size_known) {
		char full[PATH_MAX_LEN + NAME_MAX + 2];
		struct stat st;
		entry->size = (child_path(entry->name, full, sizeof(full)) && stat(full, &st) == 0) ? (long long)st.st_size : -1;
		entry->size_known = true;
	}

	if (entry->size < 0) {
		lv_obj_set_hidden(row->size_label, true);
		return;
	}

	char text[24];
	human_size(entry->size, text, sizeof(text));
	lv_label_set_text(row->size_label, text);
	lv_obj_set_hidden(row->size_label, false);
}

static void file_row_bind(file_row_t *row, int index) {
	if (row->index == index) {
		return;
	}

	row->index = index;
	if (index < 0 || index >= entry_count) {
		lv_obj_set_hidden(row->button, true);
		return;
	}

	const entry_t *entry = &entries[index];
	lv_obj_set_hidden(row->button, false);
	lv_obj_set_y(row->button, index * FILE_ROW_PITCH);

	// A row that comes back with the same name (the list was read again to the
	// same length) keeps its label and its measured layout rather than being
	// dirtied for a string LVGL would set identically.
	const char *shown = lv_label_get_text(row->label);
	if (!shown || strcmp(shown, entry->name) != 0) {
		lv_label_set_text(row->label, entry->name);
	}

	lv_image_set_src(row->glyph, glyph_for(entry));
	// A folder in the accent, everything else in the quiet text colour: the one
	// thing worth telling apart at a glance is what can be entered.
	lv_obj_set_style_image_recolor(row->glyph, entry->dir ? theme()->accent : theme()->text_secondary, 0);
	lv_obj_set_style_image_recolor_opa(row->glyph, LV_OPA_COVER, 0);

	file_row_show_size(row);
}

// The first index the pool should cover for the list's current scroll position,
// one row above the top edge so a one-pixel scroll cannot expose a blank row.
static int file_pool_first_for(void) {
	int scroll = lv_obj_get_scroll_y(file_list);
	if (scroll < 0) {
		scroll = 0;
	}

	int first = (scroll / FILE_ROW_PITCH) - 1;
	if (first + FILE_ROW_POOL > entry_count) {
		first = entry_count - FILE_ROW_POOL;
	}
	if (first < 0) {
		first = 0;
	}
	return first;
}

// index -> widget index % FILE_ROW_POOL: a one-step slide of the band rebinds
// exactly the row that left and the row that entered, and the widgets stay put.
static void file_window_update(void) {
	if (entry_count == 0) {
		for (int i = 0; i < FILE_ROW_POOL; i++) {
			file_row_bind(&file_rows[i], -1);
		}
		file_pool_first = -1;
		return;
	}

	int first = file_pool_first_for();
	if (first == file_pool_first) {
		return;
	}

	for (int i = 0; i < FILE_ROW_POOL; i++) {
		int index = first + i;
		file_row_bind(&file_rows[index % FILE_ROW_POOL], index < entry_count ? index : -1);
	}
	file_pool_first = first;
}

static void list_scrolled_cb(lv_event_t *e) {
	(void)e;
	if (!rebuilding) {
		file_window_update();
	}
}

// ---------------------------------------------------------------------------

// The heading is the folder's own name, and the card's is the card's label
// rather than the last piece of a mount point nobody chose.
static void title_refresh(void) {
	if (strcmp(path, root_path) == 0) {
		lv_label_set_text(title_label, tr("file_explorer"));
		return;
	}
	const char *slash = strrchr(path, '/');
	lv_label_set_text(title_label, slash ? slash + 1 : path);
}

static void rebuild(void) {
	rebuilding = true;
	read_folder();
	title_refresh();
	rebuilding = false;

	// The body is the whole list, the rows a fixed pool over it. Setting the
	// height is what gives the scroll bar and the fling the right range before
	// a single row has been bound.
	lv_obj_set_height(file_body, entry_count ? entry_count * FILE_ROW_PITCH : FILE_ROW_PITCH);
	lv_obj_set_hidden(file_body, entry_count == 0);
	lv_obj_set_hidden(empty_label, entry_count != 0);

	// Every row stands for a different entry now; the next window_update() binds
	// the band it should hold.
	for (int i = 0; i < FILE_ROW_POOL; i++) {
		file_rows[i].index = -2;
	}
	file_pool_first = -1;

	lv_obj_update_layout(file_list);
	lv_obj_scroll_to_y(file_list, 0, LV_ANIM_OFF);
	file_window_update();
}

static void file_row_create(file_row_t *row) {
	row->button = lv_btn_create(file_body);
	lv_obj_set_size(row->button, lv_pct(100), ROW_HEIGHT);
	lv_obj_set_x(row->button, 0);
	lv_obj_add_style(row->button, &theme_style_card, 0);
	lv_obj_add_style(row->button, &theme_style_card_pressed, LV_STATE_PRESSED);
	lv_obj_set_style_radius(row->button, FILE_ROW_RADIUS, 0);
	lv_obj_set_style_border_width(row->button, 0, 0);
	lv_obj_set_style_shadow_width(row->button, 0, 0);
	lv_obj_set_style_pad_hor(row->button, FILE_ROW_PAD_HOR, 0);
	lv_obj_set_style_pad_column(row->button, FILE_ROW_GAP, 0);
	// A button keeps a default vertical padding big enough to swallow a 44 px
	// row whole; the 480-px players keep theirs.
	if (bp_is_tempotec_v1()) {
		lv_obj_set_style_pad_ver(row->button, 2, 0);
	}
	lv_obj_set_event_bubble(row->button, true);
	lv_obj_add_event_cb(row->button, row_clicked_cb, LV_EVENT_CLICKED, row);
	lv_obj_set_flex_flow(row->button, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(row->button, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

	row->glyph = lv_image_create(row->button);
	lv_obj_add_style(row->glyph, &theme_style_icon, 0);

	row->label = lv_label_create(row->button);
	lv_label_set_long_mode(row->label, LV_LABEL_LONG_DOT);
	lv_obj_set_flex_grow(row->label, 1);
	// One line, then dots. Without a height the label wraps instead, and a long
	// name then grows past the fixed row it lives in.
	lv_obj_set_height(row->label, lv_font_get_line_height(FILE_NAME_FONT));
	lv_obj_add_style(row->label, &theme_style_text, 0);
	lv_obj_set_style_text_font(row->label, FILE_NAME_FONT, 0);

	row->size_label = lv_label_create(row->button);
	lv_obj_add_style(row->size_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(row->size_label, FILE_SIZE_FONT, 0);
	lv_obj_set_hidden(row->size_label, true);

	row->dots = lv_btn_create(row->button);
	lv_obj_set_size(row->dots, FILE_ROW_DOTS, FILE_ROW_DOTS);
	lv_obj_set_style_bg_opa(row->dots, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(row->dots, 0, 0);
	lv_obj_set_style_shadow_width(row->dots, 0, 0);
	lv_obj_set_style_pad_all(row->dots, 0, 0);
	lv_obj_add_event_cb(row->dots, entry_menu_cb, LV_EVENT_CLICKED, row);

	lv_obj_t *dots_glyph = lv_image_create(row->dots);
	lv_image_set_src(dots_glyph, &icon_ellipsis_vertical);
	lv_obj_add_style(dots_glyph, &theme_style_icon, 0);
	lv_obj_set_style_image_opa(dots_glyph, LV_OPA_60, 0);
	lv_obj_center(dots_glyph);

	lv_obj_set_hidden(row->button, true);
	row->index = -1;
}

// The chevron goes up a folder while there is one to go up to, and off the page
// from the card's root -- which is the same thing the music browser does, and
// the only way up that does not need a second control.
static bool back_guard(void) {
	if (!name_layer || !lv_obj_is_hidden(name_layer)) {
		name_layer_hide();
		return true;
	}
	if (pick_layer && !lv_obj_is_hidden(pick_layer)) {
		// Inside the picker the chevron walks back up it, and closes it from the
		// card's root -- the same rule as the page underneath.
		if (strcmp(pick_path, root_path) != 0) {
			char *slash = strrchr(pick_path, '/');
			if (slash && slash != pick_path) {
				*slash = '\0';
				pick_rebuild();
				lv_obj_scroll_to_y(pick_list, 0, LV_ANIM_OFF);
				return true;
			}
		}
		pick_hide();
		return true;
	}
	if (strcmp(path, root_path) == 0) {
		return false;
	}

	char *slash = strrchr(path, '/');
	if (!slash || slash == path) {
		return false;
	}
	*slash = '\0';
	rebuild();
	lv_obj_scroll_to_y(file_list, 0, LV_ANIM_OFF);
	return true;
}

static bool back_guard_peek(void) {
	return (name_layer && !lv_obj_is_hidden(name_layer)) ||
		   (pick_layer && !lv_obj_is_hidden(pick_layer)) || strcmp(path, root_path) != 0;
}

static void loaded_cb(lv_event_t *e) {
	(void)e;
	rebuild();
}

void filespage_open(void) {
	snprintf(path, sizeof(path), "%s", root_path);
	switch_screen(filespage_screen);
}

void filespage_init(gui_config_t *cfg) {
	snprintf(root_path, sizeof(root_path), "%s", cfg->sd_root_path ? cfg->sd_root_path : "/");
	snprintf(path, sizeof(path), "%s", root_path);

	lv_obj_add_style(filespage_screen, &theme_style_screen, 0);
	title_label = settingsrow_title(filespage_screen, cfg, "file_explorer");
	settingsrow_title_corner_slots(title_label, cfg, 1);

	// The one thing on this page that is about the folder rather than about an
	// entry in it, so it is a corner button and not a row of the menu.
	lv_obj_t *newdir_btn = lv_btn_create(filespage_screen);
	settingsrow_place_corner_button(newdir_btn, cfg, 0);
	lv_obj_set_style_bg_opa(newdir_btn, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(newdir_btn, 0, 0);
	lv_obj_set_style_shadow_width(newdir_btn, 0, 0);
	lv_obj_set_style_pad_all(newdir_btn, 0, 0);
	lv_obj_add_event_cb(newdir_btn, newdir_btn_cb, LV_EVENT_CLICKED, NULL);

	lv_obj_t *newdir_glyph = lv_image_create(newdir_btn);
	lv_image_set_src(newdir_glyph, &icon_folder_new);
	lv_obj_add_style(newdir_glyph, &theme_style_icon, 0);
	lv_obj_set_style_image_recolor_opa(newdir_glyph, LV_OPA_COVER, 0);
	settingsrow_scale_corner_icon(newdir_glyph, cfg);
	lv_obj_center(newdir_glyph);

	int content_top = settingsrow_content_top(cfg);

	file_list = lv_obj_create(filespage_screen);
	lv_obj_set_size(file_list, lv_pct(100), cfg->screen_height - content_top);
	lv_obj_align(file_list, LV_ALIGN_TOP_LEFT, 0, content_top);
	// Opaque in the page's colour, so a scroll repaints the rows and not the
	// page behind them: see the note on the library list's viewport.
	lv_obj_add_style(file_list, &theme_style_screen, 0);
	lv_obj_set_style_border_width(file_list, 0, 0);
	lv_obj_set_style_radius(file_list, 0, 0);
	lv_obj_set_style_pad_hor(file_list, cfg->padding, 0);
	lv_obj_set_style_pad_ver(file_list, 0, 0);
	lv_obj_set_style_pad_gap(file_list, 0, 0);
	lv_obj_set_scroll_dir(file_list, LV_DIR_VER);
	// Set here and not in the row builder: an empty folder creates no rows, and
	// the page still has to answer the swipe back.
	lv_obj_set_event_bubble(file_list, true);
	lv_obj_add_event_cb(file_list, list_scrolled_cb, LV_EVENT_SCROLL, NULL);

	file_body = lv_obj_create(file_list);
	lv_obj_set_width(file_body, lv_pct(100));
	lv_obj_set_height(file_body, FILE_ROW_PITCH);
	lv_obj_set_pos(file_body, 0, 0);
	lv_obj_set_style_bg_opa(file_body, 0, 0);
	lv_obj_set_style_border_width(file_body, 0, 0);
	lv_obj_set_style_radius(file_body, 0, 0);
	lv_obj_set_style_pad_all(file_body, 0, 0);
	lv_obj_set_scrollable(file_body, false);
	lv_obj_set_event_bubble(file_body, true);

	for (int i = 0; i < FILE_ROW_POOL; i++) {
		file_row_create(&file_rows[i]);
	}

	empty_label = lv_label_create(file_list);
	lv_label_set_text(empty_label, tr("files_this_folder_is_empty"));
	lv_obj_set_width(empty_label, lv_pct(100));
	lv_obj_set_style_text_align(empty_label, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_add_style(empty_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(empty_label, &font_ui_22, 0);
	lv_obj_align(empty_label, LV_ALIGN_TOP_MID, 0, 80);
	lv_obj_set_hidden(empty_label, true);

	// --- the naming dialog, in the shape the playlist page uses
	name_layer = lv_obj_create(filespage_screen);
	lv_obj_set_size(name_layer, cfg->screen_width, cfg->screen_height);
	lv_obj_align(name_layer, LV_ALIGN_TOP_LEFT, 0, 0);
	lv_obj_add_style(name_layer, &theme_style_screen, 0);
	lv_obj_set_style_bg_opa(name_layer, LV_OPA_COVER, 0);
	lv_obj_set_style_border_width(name_layer, 0, 0);
	lv_obj_set_style_radius(name_layer, 0, 0);
	lv_obj_set_style_pad_all(name_layer, 0, 0);
	lv_obj_set_scrollable(name_layer, false);
	lv_obj_set_hidden(name_layer, true);

	name_heading = lv_label_create(name_layer);
	lv_label_set_text(name_heading, tr("files_new_folder"));
	lv_obj_add_style(name_heading, &theme_style_text, 0);
	lv_obj_set_style_text_font(name_heading, &font_ui_24, 0);
	lv_obj_align(name_heading, LV_ALIGN_TOP_LEFT, cfg->padding + 56 + 14, cfg->padding + cfg->top_bar_height + 10);

	lv_obj_t *cancel = lv_btn_create(name_layer);
	settingsrow_place_corner_button(cancel, cfg, 0);
	lv_obj_set_style_bg_opa(cancel, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(cancel, 0, 0);
	lv_obj_set_style_shadow_width(cancel, 0, 0);
	lv_obj_set_style_pad_all(cancel, 0, 0);
	lv_obj_add_event_cb(cancel, name_cancel_cb, LV_EVENT_CLICKED, NULL);

	lv_obj_t *cancel_icon = lv_image_create(cancel);
	lv_image_set_src(cancel_icon, &icon_close);
	lv_obj_add_style(cancel_icon, &theme_style_icon, 0);
	settingsrow_scale_corner_icon(cancel_icon, cfg);
	lv_obj_center(cancel_icon);

	name_field = lv_textarea_create(name_layer);
	lv_textarea_set_one_line(name_field, true);
	lv_textarea_set_max_length(name_field, NAME_MAX);
	lv_textarea_set_placeholder_text(name_field, tr("name"));
	lv_obj_set_size(name_field, cfg->screen_width - 2 * cfg->padding, 62);
	lv_obj_set_scrollbar_mode(name_field, LV_SCROLLBAR_MODE_OFF);
	lv_obj_align(name_field, LV_ALIGN_TOP_LEFT, cfg->padding, cfg->padding + cfg->top_bar_height + 60);
	lv_obj_add_style(name_field, &theme_style_card, 0);
	lv_obj_set_style_radius(name_field, 12, 0);
	lv_obj_set_style_border_width(name_field, 0, 0);
	lv_obj_set_style_shadow_width(name_field, 0, 0);
	lv_obj_set_style_pad_all(name_field, 14, 0);
	lv_obj_set_style_text_font(name_field, &font_ui_24, 0);
	keyboard_style_caret(name_field);

	name_keyboard = keyboard_create(name_layer, cfg->screen_width, cfg->screen_width < 320 ? 144 : 316, name_field, NULL, "ok", name_accept_cb, NULL);

	// --- the destination picker: the same page, folders only, with the button
	// that says "here" pinned to the bottom.
	pick_layer = lv_obj_create(filespage_screen);
	lv_obj_set_size(pick_layer, cfg->screen_width, cfg->screen_height);
	lv_obj_align(pick_layer, LV_ALIGN_TOP_LEFT, 0, 0);
	lv_obj_add_style(pick_layer, &theme_style_screen, 0);
	lv_obj_set_style_bg_opa(pick_layer, LV_OPA_COVER, 0);
	lv_obj_set_style_border_width(pick_layer, 0, 0);
	lv_obj_set_style_radius(pick_layer, 0, 0);
	lv_obj_set_style_pad_all(pick_layer, 0, 0);
	lv_obj_set_scrollable(pick_layer, false);
	lv_obj_set_hidden(pick_layer, true);

	pick_title = lv_label_create(pick_layer);
	lv_label_set_text(pick_title, tr("file_explorer"));
	lv_obj_add_style(pick_title, &theme_style_text, 0);
	lv_obj_set_style_text_font(pick_title, &font_ui_24, 0);
	lv_obj_align(pick_title, LV_ALIGN_TOP_LEFT, cfg->padding + 56 + 14, cfg->padding + cfg->top_bar_height + 10);

	lv_obj_t *pick_cancel = lv_btn_create(pick_layer);
	settingsrow_place_corner_button(pick_cancel, cfg, 0);
	lv_obj_set_style_bg_opa(pick_cancel, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(pick_cancel, 0, 0);
	lv_obj_set_style_shadow_width(pick_cancel, 0, 0);
	lv_obj_set_style_pad_all(pick_cancel, 0, 0);
	lv_obj_add_event_cb(pick_cancel, pick_cancel_cb, LV_EVENT_CLICKED, NULL);

	lv_obj_t *pick_cancel_icon = lv_image_create(pick_cancel);
	lv_image_set_src(pick_cancel_icon, &icon_close);
	lv_obj_add_style(pick_cancel_icon, &theme_style_icon, 0);
	settingsrow_scale_corner_icon(pick_cancel_icon, cfg);
	lv_obj_center(pick_cancel_icon);

	// The button first, so the list can be sized against what it leaves.
	pick_here_btn = lv_btn_create(pick_layer);
	lv_obj_set_size(pick_here_btn, cfg->screen_width - 2 * cfg->padding, 64);
	lv_obj_align(pick_here_btn, LV_ALIGN_BOTTOM_MID, 0, -cfg->padding);
	lv_obj_set_style_radius(pick_here_btn, 14, 0);
	lv_obj_set_style_bg_color(pick_here_btn, theme()->accent, 0);
	lv_obj_set_style_border_width(pick_here_btn, 0, 0);
	lv_obj_set_style_shadow_width(pick_here_btn, 0, 0);
	lv_obj_add_event_cb(pick_here_btn, pick_here_cb, LV_EVENT_CLICKED, NULL);

	pick_here_label = lv_label_create(pick_here_btn);
	lv_label_set_text(pick_here_label, tr("files_move_here"));
	lv_obj_set_style_text_color(pick_here_label, theme_on_accent(), 0);
	lv_obj_set_style_text_font(pick_here_label, &font_ui_24, 0);
	lv_obj_center(pick_here_label);

	pick_list = lv_obj_create(pick_layer);
	lv_obj_set_size(pick_list, lv_pct(100), cfg->screen_height - content_top - 64 - 2 * cfg->padding);
	lv_obj_align(pick_list, LV_ALIGN_TOP_LEFT, 0, content_top);
	// Opaque in the page's colour, like the file list underneath it.
	lv_obj_add_style(pick_list, &theme_style_screen, 0);
	lv_obj_set_style_border_width(pick_list, 0, 0);
	lv_obj_set_style_radius(pick_list, 0, 0);
	lv_obj_set_style_pad_hor(pick_list, cfg->padding, 0);
	lv_obj_set_style_pad_ver(pick_list, 0, 0);
	lv_obj_set_scroll_dir(pick_list, LV_DIR_VER);
	lv_obj_add_event_cb(pick_list, pick_scroll_cb, LV_EVENT_SCROLL, NULL);

	pick_body = lv_obj_create(pick_list);
	lv_obj_remove_style_all(pick_body);
	lv_obj_set_width(pick_body, lv_pct(100));
	lv_obj_set_height(pick_body, 0);
	lv_obj_set_scrollable(pick_body, false);
	lv_obj_set_clickable(pick_body, false);

	for (int i = 0; i < PICK_ROW_POOL; i++) {
		pick_row_t *row = &pick_rows[i];
		row->index = -2;

		row->button = lv_btn_create(pick_body);
		lv_obj_set_size(row->button, lv_pct(100), ROW_HEIGHT);
		lv_obj_set_x(row->button, 0);
		lv_obj_add_style(row->button, &theme_style_card, 0);
		lv_obj_add_style(row->button, &theme_style_card_pressed, LV_STATE_PRESSED);
		lv_obj_set_style_radius(row->button, FILE_ROW_RADIUS, 0);
		lv_obj_set_style_border_width(row->button, 0, 0);
		lv_obj_set_style_shadow_width(row->button, 0, 0);
		lv_obj_set_style_pad_hor(row->button, FILE_ROW_PAD_HOR, 0);
		lv_obj_set_style_pad_column(row->button, FILE_ROW_GAP, 0);
		// A button keeps a default vertical padding big enough to swallow a
		// 44 px row whole; the 480-px players keep theirs.
		if (bp_is_tempotec_v1()) {
			lv_obj_set_style_pad_ver(row->button, 2, 0);
		}
		lv_obj_set_flex_flow(row->button, LV_FLEX_FLOW_ROW);
		lv_obj_set_flex_align(row->button, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
		lv_obj_set_hidden(row->button, true);
		lv_obj_add_event_cb(row->button, pick_row_cb, LV_EVENT_CLICKED, row);

		lv_obj_t *glyph = lv_image_create(row->button);
		lv_image_set_src(glyph, &icon_folder);
		lv_obj_add_style(glyph, &theme_style_icon, 0);
		lv_obj_set_style_image_recolor(glyph, theme()->accent, 0);
		lv_obj_set_style_image_recolor_opa(glyph, LV_OPA_COVER, 0);

		row->label = lv_label_create(row->button);
		lv_label_set_long_mode(row->label, LV_LABEL_LONG_DOT);
		lv_obj_set_flex_grow(row->label, 1);
		lv_obj_set_height(row->label, lv_font_get_line_height(FILE_NAME_FONT));
		lv_obj_add_style(row->label, &theme_style_text, 0);
		lv_obj_set_style_text_font(row->label, FILE_NAME_FONT, 0);
	}

	lv_obj_add_event_cb(filespage_screen, loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	switcher_attach_back_gesture(file_list);
	switcher_set_back_guard(filespage_screen, back_guard);
	switcher_set_back_guard_peek(filespage_screen, back_guard_peek);
}
