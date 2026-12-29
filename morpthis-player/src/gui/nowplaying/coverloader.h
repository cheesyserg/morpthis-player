#ifndef COVERLOADER_H
#define COVERLOADER_H

#include <stdbool.h>

#include "src/gui/nowplaying/cover.h"

// Artwork loading, off the UI thread.
//
// Decoding a cover takes anything from a fraction of a second to several on
// this hardware, so it must never happen on the interface thread: LVGL would
// sit there until the JPEG came back, and scrolling only makes it worse
// because every newly visible row queues another decode.
//
// Requests go to a worker thread, the interface carries on drawing, and the
// finished picture is collected on the next timer tick.
//
// Requests are addressed by slot rather than by handle. A list has a fixed
// number of rows, each row is one slot, and asking a slot for something new
// abandons whatever it was waiting for -- which is exactly what scrolling does.

// Browser rows use slots 0..9; the library index pages (medialist.c) use
// 12..23 for the name lists and 24..35 for the track lists; the search page
// takes 36..59 -- its twelve track hits and twelve album hits; the audiobook
// list takes 60..71 for its twelve rows; one artist's records take 72..83 -- so
// the pools never trample each other's requests.
#define COVERLOADER_SLOTS 90
#define COVERLOADER_SEARCH_BASE 36
#define COVERLOADER_SEARCH_COUNT 24
#define COVERLOADER_AUDIOBOOKS_BASE 60

// Starts the worker. Safe to call more than once.
void coverloader_start(void);
void coverloader_yield_to_ui(void);
void coverloader_warm(const char *prev, const char *next);

// Asks for the artwork of `path` at `size` pixels, for `slot`. Returns
// immediately. Any earlier request on this slot is abandoned.
void coverloader_request(int slot, const char *path, int size);

// Forgets the slot: anything pending is abandoned and anything already decoded
// for it is freed.
void coverloader_release(int slot);

// Drops every decoded list thumbnail and the player's artwork job. The heavy
// app tier uses it before loading; the pages ask again when they are drawn.
void coverloader_release_all(void);

// Drops only the player's cover job (the big cover and its blurred backdrop).
void coverloader_release_player(void);

// Hands decoded pixels back once no widget points at them any more.
//
// Releasing a full-screen backdrop is a munmap and a TLB flush on this board,
// and the interface thread is exactly where that must not happen: a track
// change would then stall between two repaints. The buffers are freed here, on
// the worker, which has nothing else to do between pictures. The caller gives up
// ownership and must have detached them from every widget first.
//
// Either argument may be NULL. Safe before coverloader_start(), which is the one
// case where the calling thread frees them itself.
void coverloader_retire(uint8_t *first, uint8_t *second);

// Collects a finished image. Returns false while the worker is still busy, or
// if there was no artwork. `found` says which of the two it was, so a caller
// can stop asking.
bool coverloader_take(int slot, cover_image_t *out, bool *finished);

// ---------------------------------------------------------------------------
// The player's artwork -- the big cover and its blurred backdrop.
//
// A track change means megabytes read off the card, a full JPEG decode and two
// blur passes, which on the X1600E is seconds of work -- and track changes also
// happen on their own when a song ends, so it can never be done on the UI
// thread.
//
// One job, newest wins: asking again abandons whatever was in flight.
// ---------------------------------------------------------------------------

// Reuse matching artwork. The callback runs on the GUI thread. Polling
// remains available if the UI queue fills. A finished success with no
// pixels means the existing pair should stay on screen. The sleeve may
// arrive first, followed by a second success with just backdrop pixels.
void coverloader_request_player(const char *path, int cover_w, int cover_h, int backdrop_w, int backdrop_h,
								cover_identity_t shown, void (*ready)(void *));
bool coverloader_take_player(cover_image_t *cover, cover_image_t *backdrop, bool *finished, cover_identity_t *id);

// ---------------------------------------------------------------------------
// The screensaver's photograph -- the full-screen picture and the blurred block
// over its lower part.
//
// Same job, same reason. The wake hook runs with the panel still blank and the
// interface thread waiting, so nothing may be decoded there: the picture is
// asked for while the screen is dark and collected at the wake, leaving the
// wake itself a pointer swap.
// ---------------------------------------------------------------------------

// Asks for `path` at w x h and its blurred strip at strip_w x strip_h. Returns
// immediately; any earlier screensaver request is abandoned.
void coverloader_request_screensaver(const char *path, int w, int h, int strip_w, int strip_h);

// Collects the finished pair. `finished` goes true exactly once per request.
bool coverloader_take_screensaver(cover_image_t *image, cover_image_t *strip, bool *finished);

// Abandons anything in flight and frees anything already decoded for it.
void coverloader_release_screensaver(void);

// ---------------------------------------------------------------------------
// The screensaver's framed artwork -- the playing track's picture, decoded once
// more at exactly the size the Framed style draws it.
//
// The player's own copy is made for the player: cropped to the sleeve, or to
// the whole screen in Immersive, and enlarged to fill it when the file only
// carries a small picture. Framing that copy would mean either enlarging it
// again or showing the player's crop. This decodes the same sources in the
// same order (embedded first, then a cover file beside the track) straight to
// the frame: the whole picture, fitted inside w x h and never enlarged
// (COVER_FIT_CONTAIN), so it is drawn one pixel to one.
//
// Its own job rather than a mode of the photograph's: the two belong to
// different sources, and a request of one kind must never be collected as the
// other. Same newest-wins discipline as everything else here.
// ---------------------------------------------------------------------------

// Asks for the artwork of `path` fitted inside w x h. Returns immediately; any
// earlier framed request is abandoned.
void coverloader_request_frame(const char *path, int w, int h);

// Collects the finished picture. `finished` goes true exactly once per
// request; the return value says whether there was artwork.
bool coverloader_take_frame(cover_image_t *image, bool *finished);

// Abandons anything in flight and frees anything already decoded for it.
void coverloader_release_frame(void);

#endif /* COVERLOADER_H */
