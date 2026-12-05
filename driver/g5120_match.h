// g5120_match.h — dense alignment + NCC matching on enhanced frames.
#pragma once
#include "g5120_image.h"

typedef struct {
    float ncc;   /* best overlap NCC, -1 if no alignment */
    int dx, dy;  /* translation of B relative to A */
    int deg;     /* rotation of B */
    int overlap; /* overlapping pixels */
} G5120Match;

/* Match two raw 64x80 frames (enhancement applied internally). */
G5120Match g5120_match(const G5120Image *a, const G5120Image *b);
