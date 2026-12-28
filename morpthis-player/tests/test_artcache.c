// Build from the player directory with the host LVGL headers.
#include "src/gui/nowplaying/artcache.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void) {
	char dir[] = "/tmp/morpthis-art-XXXXXX";
	assert(mkdtemp(dir));
	assert(!chdir(dir));
	assert(!mkdir(".local", 0700));
	artcache_open(".");
	uint64_t first = artcache_key("./album.wav", 4000, 123, 36, 36, true);
	assert(first && !artcache_key("../other.wav", 4000, 123, 36, 36, true));
	assert(first != artcache_key("./album.wav", 4000, 124, 36, 36, true));
	artcache_open(dir);
	char path[128];
	snprintf(path, sizeof(path), "%s/album.wav", dir);
	assert(first == artcache_key(path, 4000, 123, 36, 36, true));
	cover_image_t in = {0}, out = {0};
	uint16_t pixels[36 * 36];
	in.pixels = (uint8_t *)pixels;
	in.dsc.header.w = in.dsc.header.h = 36;
	in.dsc.data_size = sizeof(pixels);
	for (unsigned i = 0; i < 70; ++i) {
		memset(pixels, i + 1, sizeof(pixels));
		artcache_store(first + i, true, &in, i ? NULL : path);
	}
	artcache_store(123, true, NULL, NULL);
	artcache_open(dir);
	assert(artcache_album(path, 36, 36, true) == first);
	assert(artcache_load(123, 36, 36, true, &out) == ART_EMPTY);
	assert(!artcache_indexed(321, true, path, 36, 36));
	assert(artcache_indexed(123, true, path, 36, 36));
	assert(artcache_album(path, 36, 36, true) == 123);
	assert(artcache_indexed(first, true, path, 36, 36));
	artcache_open(dir);
	assert(artcache_album(path, 36, 36, true) == first);
	artcache_preload();
	assert(!rename(".local/covers.thm", ".local/saved"));
	for (unsigned i = 0; i < 70; ++i) {
		assert(artcache_load(first + i, 36, 36, true, &out) == ART_HIT);
		assert(out.pixels[0] == i + 1 && out.dsc.data_size == sizeof(pixels));
		free(out.pixels);
	}
	assert(!rename(".local/saved", ".local/covers.thm"));
	artcache_trim();
	FILE *f = fopen(".local/covers.thm", "r+b");
	assert(f && fputc(55, f) == 55 && !fclose(f));
	assert(artcache_load(first, 36, 36, true, &out) == ART_MISS);
	artcache_forget_albums();
	artcache_open(dir);
	assert(!artcache_album(path, 36, 36, true));
	for (unsigned i = 1; i <= 10; ++i) {
		in.pixels = malloc(sizeof(pixels));
		assert(in.pixels);
		artcache_return(i, in);
	}
	artcache_idle();
	for (unsigned i = 1; i <= 10; ++i) {
		art_result_t r = artcache_load(i, 36, 36, false, &out);
		assert(r == (i > 6 ? ART_HIT : ART_MISS));
		if (r == ART_HIT)
			free(out.pixels);
	}
	artcache_open(NULL);
	unlink(".local/covers.idx");
	unlink(".local/covers.thm");
	rmdir(".local");
	chdir("/");
	rmdir(dir);
	puts("artcache tests passed");
}
