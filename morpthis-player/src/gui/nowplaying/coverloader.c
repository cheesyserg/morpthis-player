#include "coverloader.h"
#include "artcache.h"
#include "src/system/audio/audio.h"
#include <stdatomic.h>
#include <sys/resource.h>
#include <time.h>
#include "src/gui/shell/gui.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/system/device/power.h"
#include "src/system/core/utils.h"

// One slot's worth of state. `generation` is what makes abandoning safe: the
// worker records the generation it started with and throws its result away if
// the slot has been asked for something else in the meantime.
typedef struct {
	char path[512];
	int size;

	uint32_t generation; // bumped by every request and every release
	bool pending;		 // asked for, not started
	bool running;		 // the worker is on it now

	_Atomic bool done;	// a result is waiting to be collected
	bool found; // ... and whether that result is a picture or "no artwork"
	cover_image_t image;
} slot_t;

static uint64_t sequence, order[COVERLOADER_SLOTS];
static slot_t slots[COVERLOADER_SLOTS];

// One file, two pictures out of a single decode: the player's cover and its
// blurred backdrop, or the screensaver's photograph and the blurred block over
// its lower part. Same shape and same generation discipline as the slots; the
// only difference between the two is which loader turns the file into the pair.
typedef struct {
	char path[512];
	int first_w, first_h;
	int second_w, second_h;

	uint32_t generation;
	bool pending;
	bool running;

	_Atomic bool done;
	bool found;
	cover_image_t first;
	cover_image_t second;
	cover_identity_t identity;
	void (*ready)(void *);
} dual_job_t;

typedef bool (*dual_loader_t)(const char *path, int w, int h, cover_image_t *first_out, int second_w,
							  int second_h, cover_image_t *second_out);

static dual_job_t player_job;
static dual_job_t saver_job;
static dual_job_t frame_job; // one picture, the second slot stays empty

static void dual_discard(dual_job_t *job);

// The framed screensaver's loader, in the dual job's shape. The second image
// is never asked for; it is zeroed so the shared bookkeeping can free it like
// any other without looking.
static bool load_framed(const char *path, int w, int h, cover_image_t *first_out, int second_w, int second_h,
						cover_image_t *second_out) {
	(void)second_w;
	(void)second_h;
	memset(second_out, 0, sizeof(*second_out));
	return cover_load_for_file(path, w, h, COVER_FIT_CONTAIN, first_out);
}

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wakeup = PTHREAD_COND_INITIALIZER;
static bool started, dedicated, shared;
static cover_image_t backdrop_source;
static bool store_sleeve;
static pthread_cond_t player_wakeup = PTHREAD_COND_INITIALIZER;
static char warm[2][512];
static int warm_count;
static bool warming;
static pthread_cond_t foreground_done = PTHREAD_COND_INITIALIZER;

// ---------------------------------------------------------------------------
// Pixels the interface thread has finished with.
//
// It hands them over instead of freeing them. Releasing a screen-sized backdrop
// is a munmap and a TLB flush, and the one moment that must not happen is
// between two repaints of a track change -- which is exactly when the interface
// thread has this to do. The worker frees them at the top of its loop, where
// the only thing that waits is the next picture.
//
// Bounded, so a stalled or missing worker can never grow this without limit:
// with no room left the calling thread pays for its own buffer and nothing
// leaks.
// ---------------------------------------------------------------------------
#define RETIRE_MAX 8

static uint8_t *retired[RETIRE_MAX];
static int retired_count;

// Called with the lock held.
static void defer_free(uint8_t *pixels) {
	if (!pixels) {
		return;
	}
	if (!started || retired_count >= RETIRE_MAX) {
		free(pixels); // nobody to hand it to; the caller's thread pays
		return;
	}
	retired[retired_count++] = pixels;
	pthread_cond_signal(&wakeup);
}

// Frees what the interface thread has handed over, off the interface thread.
static void drain_retired(void) {
	uint8_t *junk[RETIRE_MAX];
	int n;

	pthread_mutex_lock(&lock);
	n = retired_count;
	if (n > 0) {
		memcpy(junk, retired, sizeof(junk[0]) * (size_t)n);
		memset(retired, 0, sizeof(retired[0]) * (size_t)n);
		retired_count = 0;
	}
	pthread_mutex_unlock(&lock);

	for (int i = 0; i < n; i++) {
		free(junk[i]);
	}
}

void coverloader_retire(uint8_t *first, uint8_t *second) {
	if (!first && !second) {
		return;
	}
	pthread_mutex_lock(&lock);
	defer_free(first);
	defer_free(second);
	pthread_mutex_unlock(&lock);
}

// Picks up the next slot waiting to be decoded. Called with the lock held.
static int next_pending(void) {
	int newest = -1;
	for (int i = 0; i < COVERLOADER_SLOTS; i++)
		if (slots[i].pending && !slots[i].running && (newest < 0 || order[i] > order[newest]))
			newest = i;
	return newest;
}

// During prebuild, give interactive decodes and neighbor reads first
// access to the card. Bound the wait so cancellation still makes progress.
void coverloader_yield_to_ui(void) {
	pthread_mutex_lock(&lock);
	bool busy = player_job.pending || player_job.running || warm_count || warming;
	for (int i = 0; !busy && i < COVERLOADER_SLOTS; i++)
		busy = slots[i].pending || slots[i].running;
	if (busy) {
		struct timespec until;
		clock_gettime(CLOCK_REALTIME, &until);
		until.tv_nsec += 20000000;
		if (until.tv_nsec >= 1000000000) {
			until.tv_nsec -= 1000000000;
			until.tv_sec++;
		}
		pthread_cond_timedwait(&foreground_done, &lock, &until);
	}
	pthread_mutex_unlock(&lock);
}

// Runs one dual job. Called with the lock held; drops it for the decode and
// returns WITHOUT it, so the caller must not unlock again. Unlocking a mutex
// this thread no longer owns is undefined behaviour, and on glibc it clears
// the futex word: whatever the other thread was holding is released under it,
// and from that moment the mutex excludes nothing.
static void run_dual_job(dual_job_t *job, dual_loader_t load) {
	char path[sizeof(job->path)];
	memcpy(path, job->path, sizeof(path));
	int fw = job->first_w, fh = job->first_h;
	int sw = job->second_w, sh = job->second_h;
	uint32_t generation = job->generation;
	cover_identity_t identity = job->identity;
	void (*ready)(void *) = job->ready;

	job->pending = false;
	job->running = true;
	pthread_mutex_unlock(&lock);

	cover_image_t first = {0}, second = {0}, copy = {0};
	bool store = false;
	bool found;
	if (job == &player_job) {
		found = cover_load_player_sleeve(path, fw, fh, &first, &identity, &store);
		if (found && first.pixels) {
			// Never lend the UI buffer to a worker. A skip may retire it
			// while the job is reading it. Keep just one pending snapshot.
			if (shared && (store || (sw > 0 && sh > 0))) {
				copy = first;
				copy.pixels = malloc(first.dsc.data_size);
				if (copy.pixels) {
					memcpy(copy.pixels, first.pixels, first.dsc.data_size);
					copy.dsc.data = copy.pixels;
				}
			}
			if (!copy.pixels) {
				cover_player_backdrop(&first, sw, sh, &second);
				if (store)
					artcache_store(identity.cache_key, false, &first, NULL);
			}
		}
	} else {
		found = load(path, fw, fh, &first, sw, sh, &second);
	}

	pthread_mutex_lock(&lock);
	job->running = false;
	pthread_cond_signal(&foreground_done);

	if (job->generation != generation) {
		ready = NULL;
		cover_free(&copy);
		// Another track (or another picture) was asked for while this one
		// decoded. Nobody wants it. Freed whatever the verdict was: the loaders
		// fill the second image even when they report failure, so gating this on
		// `found` would leak a full-screen buffer per coverless track.
		cover_free(&first);
		cover_free(&second);
	} else {
		if (copy.pixels) {
			backdrop_source = copy;
			store_sleeve = store;
			pthread_cond_signal(&wakeup);
		}
		job->identity = identity;
		job->done = true;
		job->found = found;
		job->first = first;
		job->second = second;
		if (found) {
			job->first.dsc.data = job->first.pixels;
			if (job->second.pixels) {
				job->second.dsc.data = job->second.pixels;
			}
		}
	}
	pthread_mutex_unlock(&lock);
	// Post a wakeup only. The GUI takes the latest generation under lock.
	if (ready)
		gui_post(ready, NULL);
}

// Takes the latest sleeve under lock and returns unlocked. If the GUI
// already took the first image, the second notification carries only blur.
static void finish_player_backdrop(void) {
	cover_image_t source = backdrop_source, result = {0};
	backdrop_source = (cover_image_t){0};
	uint32_t generation = player_job.generation;
	int w = player_job.second_w, h = player_job.second_h;
	uint64_t key = store_sleeve ? player_job.identity.cache_key : 0;
	pthread_mutex_unlock(&lock);
	cover_player_backdrop(&source, w, h, &result);

	void (*ready)(void *) = NULL;
	pthread_mutex_lock(&lock);
	if (generation == player_job.generation) {
		if (result.pixels) {
			player_job.second = result;
			player_job.found = true;
			player_job.done = true;
			ready = player_job.ready;
		}
	} else {
		cover_free(&result);
		key = 0;
	}
	pthread_mutex_unlock(&lock);
	if (ready)
		gui_post(ready, NULL);
	if (key)
		artcache_store(key, false, &source, NULL);
	cover_free(&source);
}

// A large, already-running list decode cannot hold up a station icon
// or a track change. Retain the shared-worker path on thread exhaustion.
static void *player_worker(void *unused) {
	(void)unused;
	thread_signal_stack();
	bool first = true;
	for (;;) {
		pthread_mutex_lock(&lock);
		while (!player_job.pending)
			pthread_cond_wait(&player_wakeup, &lock);
		run_dual_job(&player_job, NULL);
		if (first) {
			// Ahead of list thumbnails (nice 10), below playback and UI.
			setpriority(PRIO_PROCESS, 0, 5);
			first = false;
		}
	}
	return NULL;
}

void coverloader_warm(const char *prev, const char *next) {
	pthread_mutex_lock(&lock);
	warm_count = 0;
	if (prev && *prev)
		snprintf(warm[warm_count++], sizeof(warm[0]), "%s", prev);
	if (next && *next)
		snprintf(warm[warm_count++], sizeof(warm[0]), "%s", next);
	pthread_cond_signal(&wakeup);
	pthread_mutex_unlock(&lock);
}

static void *worker(void *arg) {
	(void)arg;

	// One core, so it stays below the interface -- but how far below depends on
	// whether anybody is looking. See the note above the loop.
	thread_be_low_priority("coverloader");
	artcache_preload();

	for (;;) {
		// Whatever the interface thread has finished with goes first, and off
		// this thread: see defer_free().
		drain_retired();

		// Where in the background this thread sits, decided again before every
		// job.
		//
		// SCHED_IDLE gets almost nothing from a core the interface is keeping
		// busy, so pictures only arrive once the finger stops; a plain nice
		// value gives it enough to keep up with a scroll.
		//
		// That share is not free with the screen off, where the only thing this
		// thread can be racing is playback -- and over Bluetooth playback is the
		// one stream with no clock behind it: a block written late is a block
		// lost, and after two seconds without progress the link is taken for
		// gone. A picture for a screen nobody can see is not worth that, so with
		// the screen off the thread goes back to the bottom of the pile.
		thread_set_background_level(power_screen_is_on());

		pthread_mutex_lock(&lock);

		while (!retired_count && !warm_count && !backdrop_source.pixels && next_pending() < 0 &&
			   !(!dedicated && player_job.pending && !player_job.running) && !(saver_job.pending && !saver_job.running) &&
			   !(frame_job.pending && !frame_job.running)) {
			pthread_cond_wait(&wakeup, &lock);
		}

		// The player's artwork is the picture the user is actually looking
		// at; it goes before any list thumbnail.
		if (!dedicated && player_job.pending && !player_job.running) {
			run_dual_job(&player_job, NULL); // returns unlocked
			continue;
		}

		// The visible sleeve is already delivered. Leave the snapshot in
		// its replaceable slot while skips are arriving, so a newer request
		// can discard it before we spend a frame blurring it.
		unsigned wait = backdrop_source.pixels ? audio_skip_wait_ms() : 0;
		if (wait && !retired_count && next_pending() < 0 && !frame_job.pending && !saver_job.pending) {
			struct timespec until;
			clock_gettime(CLOCK_REALTIME, &until);
			until.tv_nsec += (long)wait * 1000000L;
			until.tv_sec += until.tv_nsec / 1000000000L;
			until.tv_nsec %= 1000000000L;
			pthread_cond_timedwait(&wakeup, &lock, &until);
			pthread_mutex_unlock(&lock);
			continue;
		}
		if (!wait && backdrop_source.pixels) {
			finish_player_backdrop();
			continue;
		}

		// Then the framed screensaver's copy of that same picture. It is asked
		// for either as the panel goes dark or while the screensaver is up, and
		// in both cases what it replaces is on (or about to be on) the only
		// screen there is; a list thumbnail queued before the screen went dark
		// is for a page nobody can see until it is dismissed.
		if (frame_job.pending && !frame_job.running) {
			run_dual_job(&frame_job, load_framed); // returns unlocked
			continue;
		}

		int index = next_pending();
		if (index < 0 && saver_job.pending && !saver_job.running) {
			// Last: it is a picture for a screen that is off, and nothing on
			// screen is waiting for it.
			run_dual_job(&saver_job, cover_load_screensaver_images); // returns unlocked
			continue;
		}
		if (index < 0) {
			char path[512] = {0};
			int w = player_job.first_w, h = player_job.first_h;
			if (warm_count)
				memcpy(path, warm[--warm_count], sizeof(path));
			warming = true;
			pthread_mutex_unlock(&lock);
			if (path[0] && power_screen_is_on())
				cover_warm_path(path, w, h);
			pthread_mutex_lock(&lock);
			warming = false;
			pthread_cond_signal(&foreground_done);
			pthread_mutex_unlock(&lock);
			continue;
		}

		// Copy what the job needs, then let go of the lock: the decode is the
		// slow part and the interface must not wait behind it for anything.
		slot_t *slot = &slots[index];
		char path[sizeof(slot->path)];
		memcpy(path, slot->path, sizeof(path));
		int size = slot->size;
		uint32_t generation = slot->generation;

		slot->pending = false;
		slot->running = true;
		pthread_mutex_unlock(&lock);

		cover_image_t image;
		bool found = cover_thumb_load(path, false, size, &image);

		pthread_mutex_lock(&lock);
		slot->running = false;
		pthread_cond_signal(&foreground_done);

		if (slot->generation != generation) {
			// The row moved on during the decode. Nobody wants this.
			if (found) {
				cover_free(&image);
			}
		} else {
			slot->done = true;
			slot->found = found;
			slot->image = image;
			if (found) {
				// The descriptor points into its own pixel buffer, which has
				// not moved; only the struct describing it was copied.
				slot->image.dsc.data = slot->image.pixels;
			}
		}
		pthread_mutex_unlock(&lock);
	}

	return NULL;
}

void coverloader_start(void) {
	pthread_mutex_lock(&lock);

	if (started) {
		pthread_mutex_unlock(&lock);
		return;
	}
	started = true;

	pthread_t thread;
	if (pthread_create(&thread, NULL, player_worker, NULL) == 0) {
		pthread_detach(thread);
		dedicated = true;
	}
	if (pthread_create(&thread, NULL, worker, NULL) != 0) {
		fprintf(stderr, "coverloader: could not start the worker; artwork will not load\n");
		started = dedicated;
		pthread_mutex_unlock(&lock);
		return;
	}
	shared = true;
	pthread_detach(thread);
	pthread_mutex_unlock(&lock);
}

// Drops whatever the slot is holding. Called with the lock held.
static void discard(slot_t *slot) {
	slot->generation++;
	slot->pending = false;

	if (slot->done && slot->found) {
		defer_free(slot->image.pixels);
	}
	slot->done = false;
	slot->found = false;
	memset(&slot->image, 0, sizeof(slot->image));
}

void coverloader_request(int slot_index, const char *path, int size) {
	if (slot_index < 0 || slot_index >= COVERLOADER_SLOTS || !path) {
		return;
	}

	pthread_mutex_lock(&lock);

	slot_t *slot = &slots[slot_index];
	discard(slot);

	snprintf(slot->path, sizeof(slot->path), "%s", path);
	order[slot_index] = ++sequence;
	slot->size = size;
	slot->pending = true;

	pthread_cond_signal(&wakeup);
	pthread_mutex_unlock(&lock);
}

void coverloader_release(int slot_index) {
	if (slot_index < 0 || slot_index >= COVERLOADER_SLOTS) {
		return;
	}

	pthread_mutex_lock(&lock);
	discard(&slots[slot_index]);
	pthread_mutex_unlock(&lock);
}

void coverloader_release_player(void) {
	pthread_mutex_lock(&lock);
	dual_discard(&player_job);
	warm_count = 0;
	pthread_mutex_unlock(&lock);
}

void coverloader_release_all(void) {
	for (int i = 0; i < COVERLOADER_SLOTS; i++) {
		coverloader_release(i);
	}
	coverloader_release_player();
	coverloader_release_screensaver();
	coverloader_release_frame();
}

bool coverloader_take(int slot_index, cover_image_t *out, bool *finished) {
	if (finished) {
		*finished = false;
	}

	if (slot_index < 0 || slot_index >= COVERLOADER_SLOTS || !out) {
		return false;
	}

	slot_t *slot = &slots[slot_index];
	if (!atomic_load_explicit(&slot->done, memory_order_relaxed))
		return false;
	pthread_mutex_lock(&lock);
	if (!slot->done) {
		pthread_mutex_unlock(&lock);
		return false;
	}

	if (finished) {
		*finished = true;
	}

	bool found = slot->found;
	if (found) {
		*out = slot->image;
		out->dsc.data = out->pixels;
	}

	// Handed over: the slot keeps nothing, so releasing it later cannot free
	// pixels the caller is drawing from.
	slot->done = false;
	slot->found = false;
	memset(&slot->image, 0, sizeof(slot->image));

	pthread_mutex_unlock(&lock);
	return found;
}

// Called with the lock held: forgets whatever the job holds.
static void dual_discard(dual_job_t *job) {
	job->generation++;
	if (job == &player_job) {
		defer_free(backdrop_source.pixels);
		backdrop_source = (cover_image_t){0};
	}
	job->pending = false;

	if (job->done) {
		// Not gated on `found`: the second image is filled even when the decode
		// reports failure, so a coverless track would leave one behind.
		defer_free(job->first.pixels);
		defer_free(job->second.pixels);
	}
	job->done = false;
	job->found = false;
	memset(&job->first, 0, sizeof(job->first));
	memset(&job->second, 0, sizeof(job->second));
}

static void dual_request(dual_job_t *job, const char *path, int first_w, int first_h, int second_w,
						 int second_h, cover_identity_t shown, void (*ready)(void *)) {
	if (!path) {
		return;
	}

	pthread_mutex_lock(&lock);
	dual_discard(job);

	snprintf(job->path, sizeof(job->path), "%s", path);
	job->identity = shown;
	job->ready = ready;
	job->first_w = first_w;
	job->first_h = first_h;
	job->second_w = second_w;
	job->second_h = second_h;
	job->pending = true;
	if (job == &player_job)
		warm_count = 0;
	pthread_cond_signal(job == &player_job && dedicated ? &player_wakeup : &wakeup);
	pthread_mutex_unlock(&lock);
}

static bool dual_take(dual_job_t *job, cover_image_t *first, cover_image_t *second, bool *finished, cover_identity_t *id) {
	if (finished) {
		*finished = false;
	}
	if (!first || !second || !atomic_load_explicit(&job->done, memory_order_relaxed)) {
		return false;
	}

	pthread_mutex_lock(&lock);

	if (!job->done) {
		pthread_mutex_unlock(&lock);
		return false;
	}

	if (finished) {
		*finished = true;
	}

	bool found = job->found;
	if (found) {
		if (id)
			*id = job->identity;
		*first = job->first;
		first->dsc.data = first->pixels;
		*second = job->second;
		if (second->pixels) {
			second->dsc.data = second->pixels;
		}
	}

	// Handed over: the job keeps nothing. Freed rather than merely zeroed when
	// nothing was handed over, the same way dual_discard() does it -- a job that
	// reported failure can still have filled the second image, which at
	// full-screen size is most of a megabyte per track.
	if (!found) {
		defer_free(job->first.pixels);
		defer_free(job->second.pixels);
	}
	job->done = false;
	job->found = false;
	memset(&job->first, 0, sizeof(job->first));
	memset(&job->second, 0, sizeof(job->second));

	pthread_mutex_unlock(&lock);
	return found;
}

void coverloader_request_player(const char *path, int cover_w, int cover_h, int backdrop_w, int backdrop_h,
								cover_identity_t shown, void (*ready)(void *)) {
	dual_request(&player_job, path, cover_w, cover_h, backdrop_w, backdrop_h, shown, ready);
}

bool coverloader_take_player(cover_image_t *cover, cover_image_t *backdrop, bool *finished, cover_identity_t *id) {
	return dual_take(&player_job, cover, backdrop, finished, id);
}

void coverloader_request_screensaver(const char *path, int w, int h, int strip_w, int strip_h) {
	dual_request(&saver_job, path, w, h, strip_w, strip_h, (cover_identity_t){0}, NULL);
}

bool coverloader_take_screensaver(cover_image_t *image, cover_image_t *strip, bool *finished) {
	return dual_take(&saver_job, image, strip, finished, NULL);
}

void coverloader_release_screensaver(void) {
	pthread_mutex_lock(&lock);
	dual_discard(&saver_job);
	pthread_mutex_unlock(&lock);
}

void coverloader_request_frame(const char *path, int w, int h) {
	dual_request(&frame_job, path, w, h, 0, 0, (cover_identity_t){0}, NULL);
}

bool coverloader_take_frame(cover_image_t *image, bool *finished) {
	cover_image_t unused = {0};
	bool found = dual_take(&frame_job, image, &unused, finished, NULL);
	// Empty by construction (see load_framed), and freed regardless: the job
	// keeps nothing once a result has been handed over, and neither may this.
	if (found) {
		cover_free(&unused);
	}
	return found;
}

void coverloader_release_frame(void) {
	pthread_mutex_lock(&lock);
	dual_discard(&frame_job);
	pthread_mutex_unlock(&lock);
}
