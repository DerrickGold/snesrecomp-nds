#pragma once

#include <stdbool.h>
#include <stdint.h>

enum { kM7Limit = 1024 * 256, kFillWords = 9, kFullFillWords = 11 };

// Intersect [left, right) with the screen pixels that sample this map axis.
static bool ClipMode7Axis(int start, int step, int *left, int *right)
{
    if (step < 0) {
        start = kM7Limit - 1 - start;
        step = -step;
    }
    const int end = start + 255 * step;
    if (end < 0 || start >= kM7Limit) return false;
    if (start < 0) {
        const int first = (step - 1 - start) / step;
        if (first > *left) *left = first;
    }
    if (end >= kM7Limit) {
        const int last = (kM7Limit - start + step - 1) / step;
        if (last < *right) *right = last;
    }
    return *left < *right;
}

// An active window constrains only its own byte of WININ. WINOUT and
// the vertical edges stay fixed. A conflict requires per-line masks.
typedef struct { unsigned required, forbidden; } Mode7MaskPlan;

static inline void Mode7RequireMasks(Mode7MaskPlan *plan, uint32_t edges, uint32_t masks)
{
    const unsigned live = ((uint16_t)edges ? 0xffu : 0) | (edges >> 16 ? 0xff00u : 0);
    plan->required |= masks & live;
    plan->forbidden |= ~masks & live;
}

// BG2 enable is delayed two lines. Keep existing text rows intact. On
// unused mode 1 rows before an affine BG2 run, enable it early but sample
// beyond its non-wrapping 128 x 128 map so the layer remains transparent.
static inline bool Mode7PrimeFill(const uint32_t *display, unsigned remaining)
{
    const unsigned bg2 = 1u << 10;
    const unsigned mask = bg2 | 7u;
    if ((display[0] & mask) != 1u) return false;
    return (remaining > 1 && (display[1] & mask) == (bg2 | 2u)) ||
           (remaining > 2 && (display[2] & mask) == (bg2 | 2u));
}
