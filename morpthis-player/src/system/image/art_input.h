#ifndef ART_INPUT_H
#define ART_INPUT_H
#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/types.h>
#include <string.h>

// One bounded image range. The FILE has its own 32 KiB stdio buffer.
// Consumers can rewind for a header probe without reopening the audio file.
typedef struct {
	FILE *file;
	char *buffer;
	off_t start;
	size_t size, pos;
	bool (*available)(void);
} art_input_t;

static inline void art_close(art_input_t *in) {
	fclose(in->file);
	free(in->buffer);
}

static inline bool art_read(art_input_t *in, const uint8_t *memory, size_t off, void *out, size_t n) {
	if (!in) {
		memcpy(out, memory + off, n);
		return true;
	}
	if (off > in->size || n > in->size - off || (in->available && !in->available()))
		return false;
	if (off != in->pos && fseeko(in->file, in->start + (off_t)off, SEEK_SET))
		return false;
	size_t got = fread(out, 1, n, in->file);
	in->pos = off + got;
	return got == n;
}
#endif
