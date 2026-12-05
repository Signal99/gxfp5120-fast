#include "g5120_match.h"
#include <math.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#include <string.h>

static float ncc_overlap(const float *a, int w, int h,
                         int dx, int dy, const float *brot, int *ov) {
    int y0 = dy > 0 ? dy : 0, y1 = h + dy < h ? h + dy : h;
    int x0 = dx > 0 ? dx : 0, x1 = w + dx < w ? w + dx : w;
    int n = (y1 - y0) * (x1 - x0);
    if (n <= 0) return -1;
    *ov = n;
    double sa = 0, sb = 0;
    for (int y = y0; y < y1; y++) {
        const float *pa = a + (size_t)y * w + x0;
        const float *pb = brot + (size_t)(y - dy) * w + (x0 - dx);
        for (int x = 0; x < x1 - x0; x++) { sa += pa[x]; sb += pb[x]; }
    }
    double ma = sa / n, mb = sb / n, num = 0, da = 0, db = 0;
    for (int y = y0; y < y1; y++) {
        const float *pa = a + (size_t)y * w + x0;
        const float *pb = brot + (size_t)(y - dy) * w + (x0 - dx);
        for (int x = 0; x < x1 - x0; x++) {
            double va = pa[x] - ma, vb = pb[x] - mb;
            num += va * vb; da += va * va; db += vb * vb;
        }
    }
    if (da <= 0 || db <= 0) return -1;
    return (float)(num / sqrt(da * db));
}

static void rotate(const float *in, float *out, int w, int h, int deg) {
    double rad = deg * M_PI / 180.0;
    double c = cos(rad), s = sin(rad);
    double cx = (w - 1) / 2.0, cy = (h - 1) / 2.0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            double sx = c * (x - cx) + s * (y - cy) + cx;
            double sy = -s * (x - cx) + c * (y - cy) + cy;
            int x0 = (int)floor(sx), y0 = (int)floor(sy);
            double fx = sx - x0, fy = sy - y0;
            double v = 0;
            if (x0 >= 0 && y0 >= 0 && x0 + 1 < w && y0 + 1 < h) {
                v = in[(size_t)y0 * w + x0] * (1 - fx) * (1 - fy) +
                    in[(size_t)y0 * w + x0 + 1] * fx * (1 - fy) +
                    in[(size_t)(y0 + 1) * w + x0] * (1 - fx) * fy +
                    in[(size_t)(y0 + 1) * w + x0 + 1] * fx * fy;
            }
            out[(size_t)y * w + x] = (float)v;
        }
}

G5120Match g5120_match(const G5120Image *ra, const G5120Image *rb) {
    G5120Match best = {-1, 0, 0, 0, 0};
    G5120Image ea, eb;
    g5120_enhance(ra, &ea);
    g5120_enhance(rb, &eb);
    int w = G5120_IMG_W, h = G5120_IMG_H;
    float a[G5120_IMG_PIX], b[G5120_IMG_PIX], br[G5120_IMG_PIX];
    for (int i = 0; i < w * h; i++) { a[i] = ea.pix[i]; b[i] = eb.pix[i]; }
    int minov = w * h * 2 / 5;

    for (int deg = -6; deg <= 6; deg += 2) {
        rotate(b, br, w, h, deg);
        for (int dy = -20; dy <= 20; dy += 2)
            for (int dx = -20; dx <= 20; dx += 2) {
                int ov;
                float s = ncc_overlap(a, w, h, dx, dy, br, &ov);
                if (s > best.ncc && ov >= minov) best = (G5120Match){s, dx, dy, deg, ov};
            }
    }
    if (best.ncc < 0) return best;
    for (int deg = best.deg - 2; deg <= best.deg + 2; deg++) {
        rotate(b, br, w, h, deg);
        for (int dy = best.dy - 2; dy <= best.dy + 2; dy++)
            for (int dx = best.dx - 2; dx <= best.dx + 2; dx++) {
                int ov;
                float s = ncc_overlap(a, w, h, dx, dy, br, &ov);
                if (s > best.ncc && ov >= minov) best = (G5120Match){s, dx, dy, deg, ov};
            }
    }
    return best;
}
