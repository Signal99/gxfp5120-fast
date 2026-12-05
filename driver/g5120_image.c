#include "g5120_image.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void sort_u8(uint8_t *v, int n) {
    /* insertion sort is fine for n<=80 */
    for (int i = 1; i < n; i++) {
        uint8_t x = v[i];
        int j = i - 1;
        while (j >= 0 && v[j] > x) {
            v[j + 1] = v[j];
            j--;
        }
        v[j + 1] = x;
    }
}

static int median_u8(const uint8_t *v, int n, uint8_t *scratch) {
    memcpy(scratch, v, (size_t)n);
    sort_u8(scratch, n);
    return n % 2 ? scratch[n / 2] : (scratch[n / 2 - 1] + scratch[n / 2]) / 2;
}

void g5120_enhance(const G5120Image *in, G5120Image *out) {
    uint8_t rowmed[G5120_IMG_H], colmed[G5120_IMG_W], scratch[G5120_IMG_W > G5120_IMG_H ? G5120_IMG_W : G5120_IMG_H];
    int w = in->width, h = in->height;
    uint8_t *f = malloc((size_t)w * h);
    memcpy(f, in->pix, (size_t)w * h);
    uint8_t global = 0;
    {
        uint8_t all[G5120_IMG_PIX];
        memcpy(all, f, (size_t)w * h);
        global = (uint8_t)median_u8(all, w * h, scratch);
    }
    for (int y = 0; y < h; y++) rowmed[y] = (uint8_t)median_u8(f + (size_t)y * w, w, scratch);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int v = f[(size_t)y * w + x] - rowmed[y] + global;
            f[(size_t)y * w + x] = v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v;
        }
    uint8_t colbuf[G5120_IMG_H];
    for (int x = 0; x < w; x++) {
        for (int y = 0; y < h; y++) colbuf[y] = f[(size_t)y * w + x];
        colmed[x] = (uint8_t)median_u8(colbuf, h, scratch);
    }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int v = f[(size_t)y * w + x] - colmed[x] + global;
            f[(size_t)y * w + x] = v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v;
        }
    /* 2..98 percentile stretch */
    uint8_t hist[256] = {0};
    for (int i = 0; i < w * h; i++) hist[f[i]]++;
    int lo = 0, hi = 255, acc = 0, total = w * h;
    for (int v = 0; v < 256; v++) {
        acc += hist[v];
        if (acc >= total * 2 / 100) { lo = v; break; }
    }
    acc = 0;
    for (int v = 255; v >= 0; v--) {
        acc += hist[v];
        if (acc >= total * 2 / 100) { hi = v; break; }
    }
    if (hi <= lo) hi = lo + 1;
    out->width = w;
    out->height = h;
    for (int i = 0; i < w * h; i++) {
        int v = (f[i] - lo) * 255 / (hi - lo);
        out->pix[i] = v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v;
    }
    free(f);
}

void g5120_decode12(const uint8_t *c, G5120Image *out) {
    out->width = G5120_IMG_W;
    out->height = G5120_IMG_H;
    int n = 0;
    for (int i = 0; i < G5120_PACKED_LEN; i += 6) {
        const uint8_t *b = c + i;
        out->pix[n++] = (uint8_t)(((((b[0] & 0x0f) << 8) | b[1]) >> 4));
        out->pix[n++] = (uint8_t)((((b[3] << 4) | (b[0] >> 4)) >> 4));
        out->pix[n++] = (uint8_t)(((((b[5] & 0x0f) << 8) | b[2]) >> 4));
        out->pix[n++] = (uint8_t)((((b[4] << 4) | (b[5] >> 4)) >> 4));
    }
}

int g5120_read_pgm(const char *path, G5120Image *out) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    char magic[3] = {0};
    int w, h, maxv;
    if (fscanf(f, "%2s", magic) != 1 || strcmp(magic, "P5") != 0) { fclose(f); return -1; }
    /* skip comments/whitespace before each token */
    char line[128];
    if (fscanf(f, "%d %d %d", &w, &h, &maxv) != 3) { fclose(f); return -1; }
    (void)line;
    /* PGM header ends after single whitespace; consume it */
    int ch = fgetc(f);
    if (ch == '\r') ch = fgetc(f);
    if (ch != '\n' && ch != ' ') { fclose(f); return -1; }
    if (w != G5120_IMG_W || h != G5120_IMG_H || maxv != 255) { fclose(f); return -1; }
    size_t got = fread(out->pix, 1, G5120_IMG_PIX, f);
    fclose(f);
    if (got != G5120_IMG_PIX) return -1;
    out->width = w;
    out->height = h;
    return 0;
}
