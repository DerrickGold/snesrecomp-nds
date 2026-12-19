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
