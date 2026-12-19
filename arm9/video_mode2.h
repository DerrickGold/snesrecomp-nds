// SNES Mode 2 has two visible 4bpp backgrounds. BG3 is an offset
// table. The first row selects horizontal overrides, the next vertical.
// Keep this math independent of DS hardware registers for host checks.
#pragma once
#include <stdbool.h>
#include <stdint.h>

static inline unsigned Mode2Word(unsigned sc, unsigned x, unsigned y)
{
    unsigned addr = ((sc & 0xfc) << 8) + (x & 31u) + 32u * (y & 31u);
    if ((sc & 1u) && (x & 32u)) addr += 0x400;
    if ((sc & 2u) && (y & 32u)) addr += sc & 1u ? 0x800 : 0x400;
    return addr & 0x7fffu;
}

typedef struct {
    uint32_t key;
    uint16_t h[2], v[2]; // coarse scroll uses 31 entries, fine scroll uses 32
} Mode2Offsets;

// A DS text BG has one scroll per line. An axis with any unselected
// column or different offsets retains the ordinary scroll, except for
// a tilt (below).
// Disregard the unselected layer's enable bit and the unused fine X bits.
static inline uint16_t Mode2Common(unsigned first, unsigned differences, unsigned bits)
{
    return differences & bits ? 0 : first & ~differences;
}

// A game tilts a background by stepping the vertical offset by a few
// lines per column. A text BG cannot tilt, and its ordinary scroll can be
// unrelated to the table, so the whole layer would jump while tilted.
// Follow the middle of the screen instead: the layer stays level at the
// height the tilt turns around. Any column without the layer's enable bit,
// or a step over 8 lines, is another effect and keeps the ordinary scroll.
static inline uint16_t Mode2Tilt(const uint16_t *vram, unsigned sc, unsigned col, unsigned row,
                                 unsigned count, unsigned first, unsigned differences)
{
    const unsigned enabled = first & ~differences & 0x6000u;
    if (!enabled) return 0;
    for (unsigned n = 1, last = first; n < count; ++n) {
        const unsigned v = vram[Mode2Word(sc, col + n, row)];
        if (((v - last + 8u) & 0x3ffu) > 16u) return 0;
        last = v;
    }
    return (uint16_t)(enabled | (vram[Mode2Word(sc, col + 15, row)] & 0x3ffu));
}

static inline void Mode2ReadOffsets(Mode2Offsets *out, const uint16_t *vram,
                                    unsigned sc, unsigned table_x, unsigned table_y)
{
    const unsigned col = (table_x >> 3) & 63u;
    const unsigned row = (table_y >> 3) & 63u;
    const uint32_t key = 1u << 20 | row << 14 | col << 8 | sc;
    if (out->key == key) return;
    out->key = key;
    const unsigned h = vram[Mode2Word(sc, col, row)];
    const unsigned v = vram[Mode2Word(sc, col, row + 1)];
    unsigned dh = 0, dv = 0;
    for (unsigned n = 1; n < 32; ++n) {
        dh |= h ^ vram[Mode2Word(sc, col + n, row)];
        dv |= v ^ vram[Mode2Word(sc, col + n, row + 1)];
        if (n >= 30) {
            out->h[n - 30] = Mode2Common(h, dh, 0x3f8);
            out->v[n - 30] = dv & 0x3ffu ? Mode2Tilt(vram, sc, col, row + 1, n + 1, v, dv)
                                         : Mode2Common(v, dv, 0x3ff);
        }
    }
}

// SNES leaves the first fetch unmodified. A visible first fetch can
// therefore show a seam when the rest of the line uses an override.
static inline uint32_t Mode2Scroll(const Mode2Offsets *offsets, unsigned layer,
                                   unsigned x, unsigned y, unsigned top)
{
    const unsigned mask = 0x2000u << layer;
    const unsigned fine = x & 7u;
    const unsigned h = offsets->h[fine != 0], v = offsets->v[fine != 0];
    if (h & mask) x = (h & 0x3f8u) | fine;
    if (v & mask) y = v;
    return (x & 0x3ffu) | ((y + top + 1) & 0x3ffu) << 16;
}

// A tilted background as a DS affine layer. Games turn a background by a few
// degrees with two shears: BG3 steps the vertical offset of every column and
// HDMA steps the horizontal scroll down the screen. Screen column x of line k
// then shows BG column (x0 + shear * k + 256 * x) >> 8 and BG line
// (y0 + slope * x + 256 * k) >> 8. Origins and steps are in 1/256 pixels.
typedef struct { int32_t origin, step; } Mode2Axis;

// Fit a straight line through the 31 column offsets that begin on the screen
// (the SNES leaves the first fetch alone), by least squares. Fails if a
// column steps by over 8 lines or lies over 2 lines off the result. A unit of
// step is one line across the whole screen, and the fit turns around the
// middle, so rounding it adds at most half a line at the edges.
static inline bool Mode2FitColumns(const uint16_t *vram, unsigned sc, unsigned table_x,
                                   unsigned table_y, Mode2Axis *out)
{
    enum { kColumns = 31, kMiddle = kColumns / 2 };
    const unsigned col = (table_x >> 3) & 63u, row = ((table_y >> 3) & 63u) + 1u;
    const int first = vram[Mode2Word(sc, col, row)] & 0x3ff;
    int offset[kColumns];  // unwrapped, relative to the first column
    int sum = 0, moment = 0;
    for (int n = 0, last = 0; n < kColumns; ++n) {
        const unsigned v = vram[Mode2Word(sc, col + (unsigned)n, row)];
        const int step = (int)((v - (unsigned)(first + last) + 512u) & 0x3ffu) - 512;
        if (step < -8 || step > 8) return false;
        last += step;
        offset[n] = last;
        sum += last;
        moment += last * (n - kMiddle);
    }
    // The squared distances from the middle column sum to 2480, and a column
    // is 8 pixels: step = 256 * moment / (2480 * 8).
    const int step = (moment * 2 + (moment < 0 ? -77 : 77)) / 155;
    const int middle = first * 256 + sum * 256 / kColumns;
    for (int n = 0; n < kColumns; ++n) {
        const int off = (first + offset[n]) * 256 - middle - step * 8 * (n - kMiddle);
        if (off < -512 || off > 512) return false;
    }
    // Column n begins at pixel 8 (n + 1) less the fine scroll, which can differ
    // on every line. The middle column's centre is at pixel 128 on average.
    out->step = step;
    out->origin = middle + 128 - step * 128;
    return true;
}

// The same through the horizontal scroll (the low 10 bits) of lines 0 to
// lines - 1, at most 192. src[k] is the line whose scroll line k repeats.
// Fails if a line lies over 2 pixels off the result (a wave, a split), and
// for too few lines or too large a shear to be a small turn.
static inline bool Mode2FitLines(const uint8_t *src, const uint32_t (*scroll)[4], unsigned layer,
                                 int lines, Mode2Axis *out)
{
    const int first = (int)(scroll[src[0]][layer] & 0x3ffu);
    int sum = 0, moment = 0, last = 0;  // moment counts half lines from the middle
    if (lines < 16) return false;
    for (int k = 0, end; k < lines; k = end) {
        for (end = k + 1; end < lines && src[end] == src[k]; ++end) {}
        const unsigned v = scroll[src[k]][layer];
        last += (int)((v - (unsigned)(first + last) + 512u) & 0x3ffu) - 512;
        if (last > 60 || last < -60) return false;
        sum += last * (end - k);
        moment += last * (end - k) * (k + end - lines);
    }
    // The squared distances from the middle sum to lines * (lines^2 - 1) / 12.
    const int squares = lines * (lines * lines - 1) / 12;
    const int step = (moment * 256 + (moment < 0 ? -squares : squares)) / (2 * squares);
    const int origin = first * 256 + sum * 256 / lines - step * (lines - 1) / 2;
    last = 0;
    for (int k = 0, end; k < lines; k = end) {
        for (end = k + 1; end < lines && src[end] == src[k]; ++end) {}
        const unsigned v = scroll[src[k]][layer];
        last += (int)((v - (unsigned)(first + last) + 512u) & 0x3ffu) - 512;
        const int a = (first + last) * 256 - origin - step * k;
        const int b = (first + last) * 256 - origin - step * (end - 1);
        if (a < -512 || a > 512 || b < -512 || b > 512) return false;
    }
    out->step = step;
    out->origin = origin + 128;
    return true;
}

// Reduce two SNES windows and their logical operation to at most
// two disjoint intervals hiding the same layers. Each window can
// change state only at its inclusive start and one past its end.
typedef struct {
    uint8_t left, right, left2, right2;
} Mode2Ranges;

static inline bool Mode2Window(unsigned flags, unsigned op, uint32_t bounds,
                               Mode2Ranges *out)
{
    const unsigned a = bounds & 255u, b = bounds >> 8 & 255u;
    const unsigned c = bounds >> 16 & 255u, d = bounds >> 24;
    unsigned x = 0, count = 0;
    bool previous = false;
    *out = (Mode2Ranges){1, 0, 1, 0};
    while (x < 256u) {
        const bool w1 = (a <= x && x <= b) ^ (flags & 1u);
        const bool w2 = (c <= x && x <= d) ^ ((flags >> 2) & 1u);
        const bool hidden = op == 0 ? w1 || w2 : op == 1 ? w1 && w2 :
                            op == 2 ? w1 != w2 : w1 == w2;
        unsigned next = 256;
        if (a > x) next = a;
        if (b >= x && b + 1 < next) next = b + 1;
        if (c > x && c < next) next = c;
        if (d >= x && d + 1 < next) next = d + 1;
        if (hidden) {
            if (!previous) {
                if (++count > 2) return false;
                if (count == 1) out->left = (uint8_t)x;
                else out->left2 = (uint8_t)x;
            }
            if (count == 1) out->right = (uint8_t)(next - 1);
            else out->right2 = (uint8_t)(next - 1);
        }
        previous = hidden;
        x = next;
    }
    return true;
}

// A tile of a 256-colour layer holds its palette, so a tile that the map draws in
// several palettes needs a copy for each of the others. The copies take tile
// numbers that the map does not use.
enum { kTileCopies = 255 };
typedef struct {
    struct { uint16_t number; uint8_t palette, next; } copy[kTileCopies];
    uint8_t first[1024];  // 1 + the first copy of each tile, 0 = none
    unsigned count, number;
} TileCopies;

// The tile number for `tile` in `palette`, -1 if no number is free. `used`: the map's
// own tiles. *added tells a new copy, which the caller draws. Start with zeros.
static inline int TileCopy(TileCopies *c, const uint32_t used[32], unsigned tile, unsigned palette, bool *added)
{
    *added = false;
    for (unsigned i = c->first[tile]; i; i = c->copy[i - 1].next)
        if (c->copy[i - 1].palette == palette) return c->copy[i - 1].number;
    while (c->number < 1024u && (used[c->number >> 5] >> (c->number & 31u) & 1u)) ++c->number;
    if (c->number == 1024u || c->count == kTileCopies) return -1;
    c->copy[c->count].number = (uint16_t)c->number;
    c->copy[c->count].palette = (uint8_t)palette;
    c->copy[c->count].next = c->first[tile];
    c->first[tile] = (uint8_t)++c->count;
    *added = true;
    return (int)c->number++;
}
