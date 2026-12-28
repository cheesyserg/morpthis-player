#define _GNU_SOURCE
#include "artcache.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

// Fixed slots bound both index size and work per replacement. Two banks
// keep scan-order thumbnail runs contiguous even when writing sleeves too.
#define LIMIT 8192
#define SIDE 36
#define STRIDE (SIDE * SIDE * 2)
#define BLOCK 32
#define BLOCK_BYTES (STRIDE * BLOCK)
#define PAGES ((4 * 1024 * 1024) / BLOCK_BYTES)
#define VERSION 2
#define RESERVE (512ULL << 20)

typedef struct {
	uint64_t key, album;
	uint32_t sum;
	uint16_t w, h;
	uint32_t stamp, check;
} record_t;

typedef struct {
	uint8_t *data;
	int block;
	uint32_t used;
} page_t;

static record_t table[2][LIMIT];
static page_t pages[PAGES];
// One-based chain links, rebuilt from the compact index at mount time.
static uint16_t buckets[2][LIMIT], links[2][LIMIT];

static uint16_t albums[2][LIMIT], next_album[2][LIMIT];
static void link_slot(int bank, int i) {
	uint64_t alias = table[bank][i].album;
	if (alias) {
		unsigned slot = alias % LIMIT;
		next_album[bank][i] = albums[bank][slot];
		albums[bank][slot] = i + 1;
	}
	unsigned b = table[bank][i].key % LIMIT;
	links[bank][i] = buckets[bank][b];
	buckets[bank][b] = i + 1;
}

static void unlink_slot(int bank, int i) {
	uint16_t *a = &albums[bank][table[bank][i].album % LIMIT];
	while (*a && *a != i + 1)
		a = &next_album[bank][*a - 1];
	if (*a)
		*a = next_album[bank][i];
	uint16_t *link = &buckets[bank][table[bank][i].key % LIMIT];
	while (*link && *link != i + 1)
		link = &links[bank][*link - 1];
	if (*link)
		*link = links[bank][i];
}
static uint32_t serial, clock_hand;
static int cursor[2];
static char root[512], base[560];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

// Ownership moves from this cache to the active LVGL descriptor and
// back after the last widget lets go. Never hold this mutex across I/O.
static pthread_mutex_t ram_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
	uint64_t key;
	cover_image_t image;
} sleeves[10];
static int count;

static void shrink(int keep) {
	while (count > keep)
		free(sleeves[--count].image.pixels);
}

void artcache_idle(void) {
	pthread_mutex_lock(&ram_lock);
	shrink(4);
	pthread_mutex_unlock(&ram_lock);
}

void artcache_return(uint64_t key, cover_image_t image) {
	if (!image.pixels)
		return;
	pthread_mutex_lock(&ram_lock);
	for (int i = 0; i < count; i++)
		if (sleeves[i].key == key)
			key = 0;
	if (key) {
		shrink(9);
		memmove(sleeves + 1, sleeves, count++ * sizeof(*sleeves));
		sleeves[0].key = key;
		sleeves[0].image = image;
	} else {
		free(image.pixels);
	}
	pthread_mutex_unlock(&ram_lock);
}

static bool take(uint64_t key, cover_image_t *out) {
	pthread_mutex_lock(&ram_lock);
	for (int i = 0; i < count; i++) {
		if (sleeves[i].key != key)
			continue;
		*out = sleeves[i].image;
		memmove(sleeves + i, sleeves + i + 1, (--count - i) * sizeof(*sleeves));
		pthread_mutex_unlock(&ram_lock);
		return true;
	}
	pthread_mutex_unlock(&ram_lock);
	return false;
}

void artcache_warm(uint64_t key, int w, int h) {
	cover_image_t image = {0};
	if (artcache_load(key, w, h, false, &image) == ART_HIT)
		artcache_return(key, image);
}

static uint32_t checksum(const void *buf, size_t len) {
	const uint8_t *p = buf;
	uint32_t hash = 2166136261u;
	while (len--)
		hash = (hash ^ *p++) * 16777619u;
	return hash;
}

static int cache_fd(const char *name, int flags) {
	char path[600];
	snprintf(path, sizeof(path), "%s/%s", base, name);
	return open(path, flags | O_CLOEXEC | O_NOFOLLOW, 0644);
}

static void trim_locked(void) {
	pthread_mutex_lock(&ram_lock);
	shrink(0);
	pthread_mutex_unlock(&ram_lock);
	for (int i = 0; i < PAGES; ++i) {
		free(pages[i].data);
		pages[i] = (page_t){0};
	}
}

void artcache_trim(void) {
	pthread_mutex_lock(&lock);
	trim_locked();
	pthread_mutex_unlock(&lock);
}

void artcache_open(const char *card) {
	pthread_mutex_lock(&lock);
	trim_locked();
	memset(table, 0, sizeof(table));
	memset(buckets, 0, sizeof(buckets));
	memset(albums, 0, sizeof(albums));
	serial = cursor[0] = cursor[1] = 0;
	root[0] = base[0] = 0;
	if (card && *card && strlen(card) < sizeof(root)) {
		strcpy(root, card);
		snprintf(base, sizeof(base), "%s/.local", root);
		int fd = cache_fd("covers.idx", O_RDONLY);
		if (fd >= 0) {
			ssize_t got = pread(fd, table, sizeof(table), 0);
			close(fd);
			for (int bank = 0; bank < 2; ++bank) {
				for (int i = 0; i < LIMIT; ++i) {
					record_t *r = &table[bank][i];
					if (!r->key || got < (ssize_t)((bank * LIMIT + i + 1) * sizeof(*r)) ||
						r->check != checksum(r, offsetof(record_t, check))) {
						*r = (record_t){0};
						continue;
					}
					if (r->stamp > serial)
						serial = r->stamp;
					link_slot(bank, i);
					cursor[bank] = i + 1;
				}
			}
		}
	}
	pthread_mutex_unlock(&lock);
}

uint64_t artcache_key(const char *path, int64_t size, int64_t mtime, int w, int h, bool thumb) {
	pthread_mutex_lock(&lock);
	size_t n = strlen(root);
	bool local = n && !strncmp(path, root, n) && path[n] == '/';
	// AirPlay names artwork by content. Separate its namespace from
	// card-relative music and never persist an arbitrary external path.
	bool stream = n && !local && !strncmp(path, "/tmp/cover-", 11);
	if (stream)
		n = 0;
	pthread_mutex_unlock(&lock);
	if ((!local && !stream) || size < 0 || w < 1 || h < 1 || w > 240 || h > 320 || (thumb && (w != SIDE || h != SIDE)))
		return 0;
	char suffix[96];
	snprintf(suffix, sizeof(suffix), "|%lld|%lld|%dx%d|%d|%d", (long long)size, (long long)mtime, w, h, thumb, VERSION);
	uint64_t value = 1469598103934665603ULL ^ stream;
	const char *parts[] = {path + n, suffix};
	for (int i = 0; i < 2; ++i)
		for (const unsigned char *p = (const unsigned char *)parts[i]; *p; ++p)
			value = (value ^ *p) * 1099511628211ULL;
	return value;
}

// The album row already supplies its representative path. This second
// lookup avoids opening library.db or touching directory entries on scroll.
uint64_t artcache_album(const char *path, int w, int h, bool thumb) {
	uint64_t alias = artcache_key(path, 0, 0, w, h, thumb);
	if (!alias)
		return 0;
	pthread_mutex_lock(&lock);
	record_t newest = {0};
	for (int x = albums[thumb][alias % LIMIT]; x; x = next_album[thumb][x - 1]) {
		record_t r = table[thumb][x - 1];
		if (r.album == alias && r.stamp > newest.stamp)
			newest = r;
	}
	pthread_mutex_unlock(&lock);
	return newest.key;
}

void artcache_forget_albums(void) {
	pthread_mutex_lock(&lock);
	memset(albums, 0, sizeof(albums));
	for (int bank = 0; bank < 2; ++bank)
		for (int i = 0; i < cursor[bank]; ++i) {
			record_t *r = &table[bank][i];
			r->album = 0;
			r->check = checksum(r, offsetof(record_t, check));
		}
	int fd = base[0] ? cache_fd("covers.idx", O_WRONLY) : -1;
	if (fd >= 0) {
		pwrite(fd, table, sizeof(table), 0);
		close(fd);
	}
	pthread_mutex_unlock(&lock);
}

static int lookup(int bank, uint64_t key) {
	for (int x = buckets[bank][key % LIMIT]; x; x = links[bank][x - 1])
		if (table[bank][x - 1].key == key)
			return x - 1;
	return -1;
}

bool artcache_indexed(uint64_t key, bool thumb, const char *path, int w, int h) {
	if (!key)
		return false;
	uint64_t alias = artcache_key(path, 0, 0, w, h, thumb);
	pthread_mutex_lock(&lock);
	int i = lookup(thumb, key);
	if (i >= 0 && alias) {
		record_t *r = &table[thumb][i];
		// Returning to a previous picture (or no picture) must also
		// supersede any newer mapping for this album.
		bool bind = r->album != alias;
		for (int x = albums[thumb][alias % LIMIT]; x && !bind; x = next_album[thumb][x - 1]) {
			record_t *other = &table[thumb][x - 1];
			bind = other->album == alias && other->stamp > r->stamp;
		}
		if (bind) {
			unlink_slot(thumb, i);
			r->album = alias;
			r->stamp = ++serial;
			r->check = checksum(r, offsetof(record_t, check));
			link_slot(thumb, i);
			int fd = cache_fd("covers.idx", O_WRONLY);
			if (fd >= 0) {
				ssize_t written = pwrite(fd, r, sizeof(*r), (thumb * LIMIT + i) * sizeof(*r));
				(void)written;
				close(fd);
			}
		}
	}
	pthread_mutex_unlock(&lock);
	return i >= 0;
}

static void filename(char path[640], uint64_t key) {
	snprintf(path, 640, "%s/covers/%02x/%016llx.cov", base, (unsigned)(key >> 56), (unsigned long long)key);
}

static uint8_t *page_get(int block) {
	page_t *p = &pages[0];
	for (int i = 0; i < PAGES; ++i) {
		if (pages[i].data && pages[i].block == block) {
			pages[i].used = ++clock_hand;
			return pages[i].data;
		}
		if (pages[i].used < p->used)
			p = &pages[i];
	}
	int fd = cache_fd("covers.thm", O_RDONLY);
	if (fd < 0)
		return NULL;
	if (!p->data)
		p->data = malloc(BLOCK_BYTES);
	ssize_t got = p->data ? pread(fd, p->data, BLOCK_BYTES, block * BLOCK_BYTES) : -1;
	close(fd);
	p->block = -1;
	if (got <= 0)
		return NULL;
	memset(p->data + got, 0, BLOCK_BYTES - got);
	p->block = block;
	p->used = ++clock_hand;
	return p->data;
}

void artcache_preload(void) {
	// Leave space for demand reads. Release the lock after every SD read.
	for (int b = 0; b < 19; ++b) {
		pthread_mutex_lock(&lock);
		bool ok = b * BLOCK < cursor[1] && page_get(b);
		pthread_mutex_unlock(&lock);
		if (!ok)
			break;
	}
}

art_result_t artcache_load(uint64_t key, int w, int h, bool thumb, cover_image_t *out) {
	if (!key)
		return ART_MISS;
	if (!thumb && take(key, out))
		return ART_HIT;
	pthread_mutex_lock(&lock);
	int slot = lookup(thumb, key);
	if (slot < 0) {
		pthread_mutex_unlock(&lock);
		return ART_MISS;
	}
	record_t r = table[thumb][slot];
	if (!r.w && !r.h) {
		pthread_mutex_unlock(&lock);
		return ART_EMPTY;
	}
	if (!r.w || !r.h || (thumb ? (r.w > SIDE || r.h > SIDE) : (r.w != w || r.h != h))) {
		pthread_mutex_unlock(&lock);
		return ART_MISS;
	}
	size_t bytes = (size_t)r.w * r.h * 2;
	uint8_t *pixels = malloc(bytes);
	bool ok = false;
	if (pixels && thumb) {
		uint8_t *page = page_get(slot / BLOCK);
		if (page) {
			memcpy(pixels, page + (slot % BLOCK) * STRIDE, bytes);
			ok = true;
		}
	} else if (pixels) {
		char path[640];
		filename(path, key);
		int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
		if (fd >= 0) {
			ok = read(fd, pixels, bytes) == (ssize_t)bytes;
			close(fd);
		}
	}
	pthread_mutex_unlock(&lock);
	if (!ok || checksum(pixels, bytes) != r.sum) {
		free(pixels);
		return ART_MISS;
	}
	*out = (cover_image_t){.pixels = pixels};
	out->dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
	out->dsc.header.cf = LV_COLOR_FORMAT_RGB565;
	out->dsc.header.w = r.w;
	out->dsc.header.h = r.h;
	out->dsc.header.stride = r.w * 2;
	out->dsc.data = pixels;
	out->dsc.data_size = bytes;
	return ART_HIT;
}

static bool write_sleeve(uint64_t key, const void *data, size_t bytes) {
	char path[640], tmp[660];
	snprintf(path, sizeof(path), "%s/covers", base);
	if (mkdir(path, 0755) && errno != EEXIST)
		return false;
	snprintf(path, sizeof(path), "%s/covers/%02x", base, (unsigned)(key >> 56));
	if (mkdir(path, 0755) && errno != EEXIST)
		return false;
	filename(path, key);
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	int fd = open(tmp, O_CREAT | O_TRUNC | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0644);
	if (fd < 0)
		return false;
	bool ok = write(fd, data, bytes) == (ssize_t)bytes;
	if (ok)
		sync_file_range(fd, 0, bytes, SYNC_FILE_RANGE_WRITE);
	if (close(fd) || !ok || rename(tmp, path)) {
		unlink(tmp);
		return false;
	}
	return true;
}

void artcache_store(uint64_t key, bool thumb, const cover_image_t *image, const char *album) {
	if (!key)
		return;
	record_t r = {.key = key};
	if (!image && album && thumb)
		r.album = artcache_key(album, 0, 0, SIDE, SIDE, true);
	size_t bytes = 0;
	if (image) {
		r.w = image->dsc.header.w;
		r.h = image->dsc.header.h;
		bytes = (size_t)r.w * r.h * 2;
		if (!bytes || bytes != image->dsc.data_size || (thumb && bytes > STRIDE))
			return;
		r.sum = checksum(image->pixels, bytes);
		if (album)
			r.album = artcache_key(album, 0, 0, thumb ? SIDE : r.w, thumb ? SIDE : r.h, thumb);
	}
	pthread_mutex_lock(&lock);
	struct statvfs fs;
	if (!base[0] || statvfs(base, &fs) || (uint64_t)fs.f_bavail * fs.f_frsize < RESERVE + bytes + 65536)
		goto done;
	int idx = cache_fd("covers.idx", O_CREAT | O_RDWR);
	if (idx < 0)
		goto done;
	int slot = lookup(thumb, key);
	if (slot < 0) {
		if (cursor[thumb] < LIMIT)
			slot = cursor[thumb];
		else {
			slot = 0;
			for (int i = 1; i < LIMIT; ++i)
				if (table[thumb][i].stamp < table[thumb][slot].stamp)
					slot = i;
		}
	}
	record_t old = table[thumb][slot];
	bool ok = true;
	if (image && thumb) {
		int fd = cache_fd("covers.thm", O_CREAT | O_RDWR);
		ok = fd >= 0 && pwrite(fd, image->pixels, bytes, slot * STRIDE) == (ssize_t)bytes;
		if (fd >= 0)
			close(fd);
		for (int i = 0; ok && i < PAGES; ++i)
			if (pages[i].data && pages[i].block == slot / BLOCK)
				memcpy(pages[i].data + (slot % BLOCK) * STRIDE, image->pixels, bytes);
	} else if (image) {
		ok = write_sleeve(key, image->pixels, bytes);
	}
	r.stamp = ++serial;
	r.check = checksum(&r, offsetof(record_t, check));
	if (ok && pwrite(idx, &r, sizeof(r), (thumb * LIMIT + slot) * sizeof(r)) == sizeof(r)) {
		if (old.key)
			unlink_slot(thumb, slot);
		table[thumb][slot] = r;
		link_slot(thumb, slot);
		if (slot == cursor[thumb])
			cursor[thumb]++;
		if (!thumb && old.key && old.w && (old.key != key || !image)) {
			char path[640];
			filename(path, old.key);
			unlink(path);
		}
	} else if (ok && !thumb && image && key != old.key) {
		char path[640];
		filename(path, key);
		unlink(path);
	}
	close(idx);
done:
	pthread_mutex_unlock(&lock);
}

void artcache_batch_flush(void) {
	pthread_mutex_lock(&lock);
	int fd = base[0] ? cache_fd("covers.idx", O_RDONLY) : -1;
	pthread_mutex_unlock(&lock);
	if (fd >= 0) {
		syncfs(fd);
		close(fd);
	}
}
