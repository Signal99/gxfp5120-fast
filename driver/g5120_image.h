// g5120_image.h — 64x80 grayscale frames, decode, enhance.
#pragma once
#include <stddef.h>
#include <stdint.h>

#define G5120_IMG_W 64
#define G5120_IMG_H 80
#define G5120_IMG_PIX (G5120_IMG_W * G5120_IMG_H)
#define G5120_PACKED_LEN (G5120_IMG_PIX / 4 * 6)   /* 7680 */
#define G5120_WRAPPED_LEN (G5120_PACKED_LEN + 8 + 5) /* 7693 */

typedef struct {
    int width, height;
    uint8_t pix[G5120_IMG_W * G5120_IMG_H];
} G5120Image;

/* Decode the 12-bit packed samples (6 bytes -> 4 samples, >>4 to 8 bit). */
void g5120_decode12(const uint8_t *packed, G5120Image *out);

/* Remove the per-row/column fixed patterns and stretch to 0..255. */
void g5120_enhance(const G5120Image *in, G5120Image *out);

/* Read a binary PGM (P5). Returns 0 on success. */
int g5120_read_pgm(const char *path, G5120Image *out);
