// Host-only stress driver. tools/stress_player.py owns the disposable card.
#include "src/gui/library/medialist.h"
#include "src/gui/nowplaying/artcache.h"
#include "src/system/library/library.h"
#include <sys/resource.h>
#include <utime.h>

int medialist_stress_scroll(int row, void (*inspect)(const char *, const lv_image_dsc_t *));

static enum { ST_SCAN, ST_SCROLL, ST_SKIP, ST_IDLE } stress_phase;
static int stress_stop_at, stress_fd;
static bool stress_scan_only, stress_buttons;
static uint32_t button_start, ready_times[1001], display_times[1001];
static int button_pos, button_track;
static bool await_refresh, stress_burst;
static unsigned burst_initial, burst_starts, stop_initial;

static void measure_button(uint32_t *times) {
	uint32_t elapsed = lv_tick_elaps(button_start);
	times[elapsed < 1000 ? elapsed : 1000]++;
}

static void report_buttons(const char *name, uint32_t *times) {
	unsigned count = 0, n = 0, p50 = 0, p95 = 0, max = 0;
	for (unsigned i = 0; i <= 1000; i++)
		count += times[i];
	for (unsigned i = 0; i <= 1000; i++) {
		if (times[i])
			max = i;
		if (n * 100 < count * 50)
			p50 = i;
		if (n * 100 < count * 95)
			p95 = i;
		n += times[i];
	}
	dprintf(stress_fd, "STRESS %s samples=%u p50=%ums p95=%ums max=%ums\n", name, count, p50, p95, max);
}
static int stress_albums, stress_tracks, stress_cycles, stress_cycle, stress_errors;
static int stress_step_no, stress_rows, stress_covers, stress_scan;
static uint32_t stress_due, stress_start, stress_art, stress_serial;
static bool stress_checked;
static const char *stress_card;
static char stress_path[1024];

static bool stress_begin(int fd, char **args, const char *card) {
	stress_card = card;
	stress_fd = fd;
	stress_albums = atoi(args[2]);
	stress_tracks = atoi(args[3]);
	stress_cycles = atoi(args[4]);
	if (!card || strncmp(card, "/tmp/", 5) || stress_albums < 32 || stress_tracks < 1 ||
		!getenv("MORPTHIS_STRESS_CARD") || strcmp(card, getenv("MORPTHIS_STRESS_CARD")))
		return false;
	if (!player_test_duration_labels()) {
		dprintf(fd, "STRESS duration label check failed\n");
		return false;
	}
	stress_start = lv_tick_get();
	stress_burst = getenv("MORPTHIS_BURST") != NULL;
	stress_buttons = getenv("MORPTHIS_BUTTONS") != NULL;
	stress_scan_only = getenv("MORPTHIS_SCAN_ONLY") != NULL;
	if (stress_scan_only && getenv("MORPTHIS_STOP_AT"))
		stress_stop_at = atoi(getenv("MORPTHIS_STOP_AT"));
	if (stress_scan_only && getenv("MORPTHIS_REBUILD"))
		return library_scan_rebuild(card);
	return library_scan_start(card);
}

static void stress_check(const char *path, const lv_image_dsc_t *image) {
	int album = -1;
	const char *p = strstr(path, "/Album");
	if (p)
		sscanf(p, "/Album%d/", &album);
	int got = -1;
	if (image && image->data) {
		int sum[3] = {0};
		for (int y = 0; y < 8; ++y)
			for (int x = 0; x < 8; ++x) {
				uint16_t c = ((const uint16_t *)(image->data + y * image->header.stride))[x];
				sum[0] += (c >> 11) * 255 / 31;
				sum[1] += ((c >> 5) & 63) * 255 / 63;
				sum[2] += (c & 31) * 255 / 31;
			}
		got = ((sum[0] / 1024) << 8) | ((sum[1] / 1024) << 4) | (sum[2] / 1024);
	}
	if (album < 0 || got != (album % 41 ? album : -1)) {
		if (++stress_errors <= 6)
			dprintf(stress_fd, "STRESS mismatch phase=%d file=%s got=%d\n", stress_phase, path, got);
	}
	if (stress_phase == ST_SCROLL)
		stress_rows++;
	else
		stress_covers++;
}

static uint32_t stress_hist[2][1001], stress_max[2];
static unsigned stress_gaps, stress_frames, stress_gap_max;
static uint32_t stress_last;

static void stress_flush(lv_event_t *event) {
	(void)event;
	if (await_refresh && !player_artwork_pending() && (stress_checked || stress_serial != player_cover_serial())) {
		measure_button(display_times);
		await_refresh = false;
	}
	if (stress_phase != ST_SCROLL || !stress_step_no || stress_step_no >= 180)
		return;
	uint32_t now = lv_tick_get();
	if (stress_last) {
		uint32_t gap = now - stress_last;
		stress_frames++;
		stress_gaps += gap > 33;
		if (gap > stress_gap_max)
			stress_gap_max = gap;
	}
	stress_last = now;
}

static void stress_report(void) {
	for (int i = 0; i < 2; ++i) {
		unsigned total = 0, slow = 0;
		for (int j = 0; j <= 1000; ++j) {
			total += stress_hist[i][j];
			if (j > 16)
				slow += stress_hist[i][j];
		}
		int p99 = 0;
		unsigned n = stress_hist[i][0];
		while (n * 100 < total * 99)
			n += stress_hist[i][++p99];
		dprintf(stress_fd, "STRESS %s passes=%u p99=%dms max=%ums over16=%u\n",
				i ? "skip" : "scroll", total, p99, stress_max[i], slow);
	}
	dprintf(stress_fd, "STRESS scroll refreshes=%u gaps_over33=%u max_gap=%ums\n",
			stress_frames, stress_gaps, stress_gap_max);
	if (stress_buttons) {
		if (stress_burst) {
			dprintf(stress_fd, "STRESS decoder_starts=%u presses=%u\n", burst_starts, 144 * stress_cycles);
			if (burst_starts > 36u * stress_cycles)
				stress_errors++;
		}
		report_buttons("button_to_art", ready_times);
		report_buttons("button_to_refresh", display_times);
		if (!stress_burst && stress_covers != 144 * stress_cycles)
			stress_errors++;
	}
	if (!stress_rows || stress_covers < stress_cycles * 12 || !stress_frames)
		stress_errors++;
	dprintf(stress_fd, "STRESS %s row_checks=%d player_checks=%d errors=%d\n",
			stress_errors ? "FAIL" : "PASS", stress_rows, stress_covers, stress_errors);
}

static bool stress_step(uint32_t now) {
	if (stress_phase == ST_SCAN) {
		if (!stress_art && library_scan_artwork_state(NULL, NULL))
			stress_art = now;
		bool overlap = getenv("MORPTHIS_OVERLAP") && !stress_scan_only;
		if (library_scan_running() && !(overlap && stress_art)) {
			if (stress_stop_at && library_scan_found() >= stress_stop_at)
				library_scan_stop();
			return false;
		}
		int count = library_track_count();
		dprintf(stress_fd, "STRESS scan=%d tracks=%d total=%ums before_art=%ums\n",
				stress_scan + 1, count, now - stress_start, stress_art ? stress_art - stress_start : 0);
		if (stress_scan_only)
			return true;
		if (count != stress_albums * stress_tracks) {
			stress_errors++;
			return true;
		}
		if (!stress_buttons && !overlap && ++stress_scan < 4) {
			// Force a reproducible 1% retag workload even on coarse FAT clocks.
			if (stress_scan == 2) {
				int n = (count + 99) / 100;
				for (int i = 0; i < n; ++i) {
					char file[1024];
					snprintf(file, sizeof(file), "%s/Album%04d/%d.wav", stress_card,
							 i % stress_albums, i / stress_albums);
					struct stat st;
					if (stat(file, &st) || utime(file, &(struct utimbuf){st.st_atime, st.st_mtime + 10})) {
						stress_errors++;
						return true;
					}
				}
			}
			stress_start = lv_tick_get();
			stress_art = 0;
			if (!(stress_scan == 3 ? library_scan_rebuild(stress_card) : library_scan_start(stress_card))) {
				stress_errors++;
				return true;
			}
			return false;
		}
		lv_display_add_event_cb(lv_display_get_default(), stress_flush, LV_EVENT_REFR_READY, NULL);
		medialist_open("Albums", LIBRARY_LIST_ALBUMS, LIBRARY_FILTER_NONE, NULL);
		stress_phase = ST_SCROLL;
		stress_due = now + 350;
	}
	if ((int32_t)(now - stress_due) < 0)
		return false;
	power_notify_activity();
	if (stress_phase == ST_SCROLL) {
		if (stress_step_no < 180) {
			int pos = stress_step_no < 90 ? stress_step_no : 179 - stress_step_no;
			int row = pos * (stress_albums - 10) / 90;
			if (medialist_stress_scroll(row, NULL) != stress_albums) {
				stress_errors++;
				return true;
			}
			stress_due = now + (++stress_step_no == 180 ? 200 : 16);
		} else {
			stress_phase = ST_SKIP;
			stress_serial = player_cover_serial();
			stress_step_no = 0;
			stress_last = 0;
			player_sheet_open();
			if (stress_buttons) {
				button_track = stress_cycle % stress_tracks;
				char paths[16][512];
				const char *queue[16];
				for (int i = 0; i < 16; i++) {
					snprintf(paths[i], sizeof(paths[i]), "%s/Album%04d/%d.wav", stress_card, i + 1, button_track);
					queue[i] = paths[i];
				}
				button_pos = 0;
				player_restore_list(queue, 16, 0, true, queue[0], 0);
				stress_due = now + 650;
			}
		}
	} else if (stress_phase == ST_SKIP) {
		if (stress_buttons && stress_step_no && lv_tick_elaps(button_start) > 2000) {
			dprintf(stress_fd, "STRESS timeout at button %d, expected %s\n", stress_step_no, stress_path);
			stress_errors++;
			return true;
		}
		bool boundary = stress_step_no % 12 == 0;
		if (stress_burst && boundary) {
			char path[512];
			unsigned starts = audio_test_starts(path, sizeof(path));
			if (!stress_step_no)
				burst_initial = starts;
			else if (strcmp(path, stress_path))
				return false;
		}
		if (stress_buttons && (!stress_burst || boundary) &&
			(player_artwork_pending() || await_refresh ||
			 (stress_step_no && (!stress_checked || !player_backdrop_image()))))
			return false;
		if (stress_step_no && stress_step_no % 12 == 0) {
			if (player_artwork_pending())
				return false;
			if (!stress_checked)
				stress_check(stress_path, player_cover_image());
		}
		if (stress_step_no == 144) {
			if (stress_burst) {
				char path[512];
				burst_starts += audio_test_starts(path, sizeof(path)) - burst_initial;
				// Cancel a queued start before its deadline. No decoder
				// may start after stop, including on the next idle tick.
				audio_play_skip(path);
				audio_play_skip(path);
				if (!audio_skip_wait_ms())
					stress_errors++;
				audio_stop();
				if (audio_skip_wait_ms())
					stress_errors++;
				stop_initial = audio_test_starts(path, sizeof(path));
			}
			player_sheet_close();
			stress_phase = ST_IDLE;
			stress_due = now + 750;
		} else if (stress_buttons) {
			bool next = stress_step_no % 24 < 12;
			button_pos += next ? 1 : -1;
			snprintf(stress_path, sizeof(stress_path), "%s/Album%04d/%d.wav", stress_card, button_pos + 1, button_track);
			stress_serial = player_cover_serial();
			stress_checked = false;
			await_refresh = true;
			button_start = lv_tick_get();
			if (next)
				player_screen_next();
			else
				player_screen_prev();
			if (stress_burst && boundary && audio_skip_wait_ms())
				stress_errors++; // First press of a burst must be immediate.
			stress_step_no++;
			stress_due = now + (stress_burst && stress_step_no % 12 == 0 ? 350 : 65);
		} else {
			int id = (stress_step_no * 137 + 1) % stress_albums;
			if (stress_step_no == 23)
				id = 0;
			snprintf(stress_path, sizeof(stress_path), "%s/Album%04d/%d.wav", stress_card, id,
					 stress_step_no % stress_tracks);
			stress_checked = false;
			player_restore_track(stress_path, 0);
			stress_due = now + (++stress_step_no % 12 ? 5 : 65);
		}
	} else if (stress_phase == ST_IDLE) {
		if (stress_burst) {
			char path[512];
			if (audio_test_starts(path, sizeof(path)) != stop_initial || audio_get_status() != AUDIO_STATUS_STOPPED)
				stress_errors++;
		}
		size_t heap = 0, mapped = 0;
#if defined(__GLIBC__) && defined(__GLIBC_PREREQ)
#if __GLIBC_PREREQ(2, 33)
		struct mallinfo2 mi = mallinfo2();
		heap = mi.uordblks;
		mapped = mi.hblkhd;
#endif
#endif
		struct rusage ru;
		getrusage(RUSAGE_SELF, &ru);
		dprintf(stress_fd, "STRESS cycle=%d heap=%zu mmap=%zu peakRSS=%ldKiB checks=%d/%d\n",
				++stress_cycle, heap, mapped, ru.ru_maxrss, stress_rows, stress_covers);
		if (stress_cycle >= stress_cycles) {
			if (library_scan_running())
				library_scan_stop();
			stress_report();
			return true;
		}
		stress_phase = ST_SCROLL;
		stress_step_no = 0;
		stress_due = now + 100;
	}
	return false;
}

static void stress_observe(uint32_t begin, uint32_t *wait) {
	if (stress_phase == ST_SCROLL || stress_phase == ST_SKIP) {
		int i = stress_phase == ST_SKIP;
		uint32_t ms = lv_tick_elaps(begin);
		stress_hist[i][ms < 1000 ? ms : 1000]++;
		if (ms > stress_max[i])
			stress_max[i] = ms;
		if (!i)
			medialist_stress_scroll(-1, stress_check);
		else if (stress_step_no && !player_artwork_pending() && stress_serial != player_cover_serial()) {
			stress_serial = player_cover_serial();
			if (stress_buttons)
				measure_button(ready_times);
			stress_checked = true;
			stress_check(stress_path, player_cover_image());
		}
	}
	uint32_t now = lv_tick_get();
	uint32_t limit = stress_phase == ST_SCAN ? 10 : (int32_t)(stress_due - now) > 0 ? stress_due - now : 1;
	if (*wait > limit)
		*wait = limit;
}
