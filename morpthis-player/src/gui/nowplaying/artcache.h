#ifndef ART_CACHE_H
#define ART_CACHE_H

#include "cover.h"

// Zero keys disable caching for unmounted cards and transient sources.
void artcache_open(const char *root);
void artcache_trim(void);
uint64_t artcache_key(const char *path, int64_t size, int64_t mtime, int w, int h, bool thumb);
typedef enum { ART_MISS, ART_EMPTY, ART_HIT } art_result_t;
art_result_t artcache_load(uint64_t key, int w, int h, bool thumb, cover_image_t *out);
void artcache_store(uint64_t key, bool thumb, const cover_image_t *image, const char *album);
uint64_t artcache_album(const char *album, int w, int h, bool thumb);
void artcache_forget_albums(void);
// A manual rescan checks the index without reading every pixel blob.
// The consumer verifies the payload on demand and repairs a bad entry.
bool artcache_indexed(uint64_t key, bool thumb, const char *path, int w, int h);
void artcache_batch_flush(void);
void artcache_preload(void);
void artcache_return(uint64_t key, cover_image_t image);
void artcache_idle(void);
void artcache_warm(uint64_t key, int w, int h);

#endif
