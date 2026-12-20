#pragma once
#include "snesds_split.h"

enum { kLcdHeight = 192, kSourceRows = 224 };

// Affine double-size OBJ can stretch to at most twice the original height.
static inline bool ValidProjection(SnesDsView v)
{
    return !v.extend ? !v.top && !v.lead && !v.overlay :
           v.top + v.rows <= kLcdHeight && v.lead <= v.top;
}

static inline bool ValidViews(SnesDsViews v)
{
    return ValidProjection(v.main) && ValidProjection(v.sub) &&
           v.main.rows >= kLcdHeight / 2 && v.sub.rows >= kLcdHeight / 2 &&
           v.main.first + v.main.rows <= v.sub.first &&
           v.sub.first + v.sub.rows <= kSourceRows;
}

// The tail after the shorter affine DMA stream holds a packed copy of
// each source transform. Compare the four actual words, ignoring the
// scratch word. A single changed transform invalidates the entire scan.
static inline bool ViewSameTransforms(uint32_t *saved, const uint32_t rows[][5],
                                      unsigned count, bool valid)
{
    for (unsigned i = 0; i < count; ++i, saved += 4) {
        const uint32_t *a = rows[i];
        if (valid && saved[0] == a[0] && saved[1] == a[1] &&
            saved[2] == a[2] && saved[3] == a[3]) continue;
        valid = false;
        for (int j = 0; j < 4; ++j) saved[j] = a[j];
    }
    return valid;
}

// A native prefix samples the first source row until the captured
// band. Only the pinned overlay and lead boundaries can change its mask.
static inline unsigned ViewTextEnd(SnesDsView v, unsigned y, unsigned field)
{
    unsigned end = v.top - v.lead;
    if (y >= end) return v.top;
    if (y < v.overlay_y && v.overlay_y < end) return v.overlay_y;
    if (field) {
        unsigned after = v.overlay_y + field - 1 - v.first;
        if (y < after && after < end) end = after;
    }
    return end;
}

// Each cached entry describes exactly the text rows last written to this
// back buffer. Changing interval boundaries must invalidate the entry too.
enum { kViewTextRuns = 10 };
typedef struct {
    uint32_t first, end, mask, header[4];
} ViewTextRun;

static inline bool ViewSameText(ViewTextRun *saved, const ViewTextRun *run, bool valid)
{
    if (valid && saved->first == run->first && saved->end == run->end &&
        saved->mask == run->mask && saved->header[0] == run->header[0] &&
        saved->header[1] == run->header[1] && saved->header[2] == run->header[2] &&
        saved->header[3] == run->header[3]) return true;
    *saved = *run;
    return false;
}

// Normal objects are clipped to the source band. For selected slots
// consider the preceding part of the 8-bit Y cycle in the top margin.
static inline bool ViewNativeOrigin(const SnesDsView *v, unsigned slot, int size,
                                    int *y, unsigned pos, unsigned name)
{
    *y -= v->first;
    if (*y + size > 0 && *y < v->rows) return true;
    if (slot >= v->above_count || !v->above) return false;
    if (*y >= v->rows) *y -= 256;
    return *y + size > -(int)v->top && *y < 0 && v->above(slot, pos, size, name);
}

// Split displays keep text layers enabled in DISPCNT while changing
// modes. A clipping window must never turn those layers back on.
static inline uint32_t ViewFillMasks(uint32_t field, uint32_t clipped)
{
    return clipped & (field | 0x00040404u);
}

// Each source quadrant is a 16-by-16 name table with a 32-tile pitch.
// Bank I has room for just two, even though the OBJ address space is
// larger. Never bridge the other half-row when coalescing dirty tiles.
typedef struct { unsigned src, dst, bytes; } ViewTileSpan;

static inline ViewTileSpan ViewTiles(unsigned row, unsigned source, unsigned slot, uint32_t changed)
{
    const unsigned shift = (source & 1) * 16;
    const unsigned bits = (changed >> shift) & 0xffffu;
    if (!bits) return (ViewTileSpan){0};
    const unsigned first = __builtin_ctz(bits), end = 32u - __builtin_clz(bits);
    return (ViewTileSpan){(row * 32 + shift + first) * 32,
                          (row * 32 + slot * 16 + first) * 32, (end - first) * 32};
}

// Bresenham-style expansion of one source row. Start with rows-1 to
// implement ceil((source+1)*192/rows) without a division in the loop.
static inline unsigned ViewLineCount(unsigned rows, unsigned *error)
{
    *error += kLcdHeight - rows;
    if (*error < rows) return 1;
    *error -= rows;
    return 2;
}

// A BG3 origin and its windows occupy seven contiguous register words.
// ARM9 has no write allocation. Store each packet in one burst, including
// the second scan for a deferred publish. BG2 uses the same origin when
// part of this row samples the exterior tile.
static inline void ViewField(uint32_t *dst, unsigned stride, const uint32_t *a,
                             uint32_t window, uint32_t masks)
{
    const unsigned vertical = kLcdHeight | (kLcdHeight << 16);
#if defined(__arm__) && !defined(__thumb__)
    register unsigned pa __asm__("r4") = a[0], pc __asm__("r5") = a[1];
    register unsigned x __asm__("r6") = a[2], z __asm__("r7") = a[3];
    register unsigned h __asm__("r8") = window, v __asm__("r9") = vertical, m __asm__("r10") = masks;
    __asm__ volatile (
        "tst r10, #0x40000\n\t"
        "stmnedb %[first], {r4-r7}\n\t"
        "stmnedb %[repeat], {r4-r7}\n\t"
        "stmia %[first], {r4-r10}\n\t"
        "stmia %[repeat], {r4-r10}"
        : : [first] "r"(dst), [repeat] "r"(dst + stride),
            "r"(pa), "r"(pc), "r"(x), "r"(z), "r"(h), "r"(v), "r"(m)
        : "cc", "memory");
#else
    for (unsigned frame = 0; frame < 2; ++frame) {
        if (frame) dst += stride;
        for (int i = 0; i < 4; ++i) {
            if (masks & 0x40000u) dst[i-4] = a[i];
            dst[i] = a[i];
        }
        dst[4] = window;
        dst[5] = vertical;
        dst[6] = masks;
    }
#endif
}

// Compute the doubled OBJ bounding box from its centre. DS affine flips
// are about the centre texel, hence the one-texel phase correction.
static inline bool ViewSprite(SnesDsView v, int *x, int *y, int size, unsigned flip,
                              unsigned scale)
{
    int origin = *y - v.first;
    if (origin >= v.rows || origin + size <= 0 || *x + size <= 0) return false;
    *x -= size / 2 + (flip & 1);
    *y = (((origin + size / 2) * (int)scale + 4095) >> 12) - size - ((flip & 2) != 0);
    return true;
}
