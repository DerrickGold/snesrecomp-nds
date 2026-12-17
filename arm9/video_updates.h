#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

typedef struct { uint16_t first, end; } UploadSpan;

static inline void ExpandTextScroll(uint32_t (*rows)[4], unsigned first, unsigned end)
{
    const uint32_t a = rows[first][0], b = rows[first][1], c = rows[first][2];
    for (unsigned j = first + 1; j < end; ++j) {
        rows[j][0] = a;
        rows[j][1] = b;
        rows[j][2] = c;
    }
}

// Submit source runs in order, starting with pending = 0. HBlank still reads
// every row. Hidden text offsets are ignored, and the first visible line
// after a gap installs all its own offsets. Mirror adjacent visible runs in
// one copy, retaining row zero for every restart even if it is hidden.
static inline void StageMode7Scroll(uint32_t (*rows)[4], unsigned lines, unsigned copies,
                                    unsigned *pending, unsigned first, unsigned end, bool text)
{
    if (text) {
        ExpandTextScroll(rows, first, end);
        if (end != lines) return;
    }
    const unsigned stop = text ? end : (first ? first : 1);
    if (*pending < stop) {
        for (unsigned i = 1; i < copies; ++i)
            memcpy(rows + i * lines + *pending, rows + *pending, (stop - *pending) * sizeof *rows);
    }
    *pending = end;
    if (end == lines) memcpy(rows + copies * lines, rows, sizeof *rows);
}

// The staging buffer is also the last published image. BeginScanout waits
// for VBlank to consume it before it can be reused. A fade can change the
// entire palette, so bound the number of individual stores in the IRQ.
enum { kPaletteLimit = 32, kPaletteFull = kPaletteLimit + 1 };
typedef struct {
    unsigned count;
    uint8_t index[kPaletteLimit];
} PaletteChanges;

static inline void StageColor(PaletteChanges *updates, uint16_t *staged, unsigned index, uint16_t color)
{
    if (staged[index] == color) return;
    staged[index] = color;
    if (updates->count < kPaletteLimit) updates->index[updates->count++] = (uint8_t)index;
    else updates->count = kPaletteFull;
}

static inline void StageColors(PaletteChanges *updates, uint16_t *staged,
                               const uint16_t *colors, unsigned count, bool force)
{
    updates->count = force ? kPaletteFull : 0;
    for (unsigned i = 0; i < count; ++i)
        StageColor(updates, staged, i, colors[i] & 0x7fffu);
}

static inline void WriteColors(const PaletteChanges *updates, const uint16_t *staged,
                               volatile uint16_t *dst, unsigned columns, unsigned count)
{
    // Extended palettes occupy the first four or five entries of each
    // 256-colour slot. The ordinary palettes use a single contiguous row.
    const bool full = updates->count == kPaletteFull;
    for (unsigned i = 0; i < (full ? count : updates->count); ++i) {
        const unsigned n = full ? i : updates->index[i];
        dst[(n / columns) * 256 + n % columns] = staged[n];
    }
}

// Offsets are 32-bit words. Even a full 64 KiB tile plane fits in a
// 16-bit endpoint. Bound DMA setup work when the source is fragmented.
// Call in ascending order and only bridge gaps in fully staged buffers.
enum { kMaxSpans = 16, kDmaBytes = 64 };
typedef struct {
    unsigned count;
    UploadSpan spans[kMaxSpans];
} WordUpdates;

static inline void MarkWords(WordUpdates *plan, unsigned first, unsigned end)
{
    const unsigned n = plan->count;
    if (n && (first <= plan->spans[n - 1].end || n == kMaxSpans)) {
        if (end > plan->spans[n - 1].end) plan->spans[n - 1].end = end;
    } else {
        plan->spans[n] = (UploadSpan){first, end};
        plan->count = n + 1;
    }
}

// Accumulate masks while visiting the two interleaved sprite name tables
// and applying priority overrides. Extract runs in address order only once.
static inline void MarkMask(WordUpdates *plan, uint32_t bits, unsigned offset, unsigned stride)
{
    while (bits) {
        const unsigned first = __builtin_ctz(bits);
        const uint32_t gaps = ~(bits | (bits - 1u));
        if (!gaps || plan->count == kMaxSpans) {
            MarkWords(plan, offset + first * stride, offset + (32u - __builtin_clz(bits)) * stride);
            return;
        }
        const unsigned end = __builtin_ctz(gaps);
        MarkWords(plan, offset + first * stride, offset + end * stride);
        bits &= UINT32_MAX << end;
    }
}

// A sprite has two independently writable words. Visit each changed
// word only once, even if an override also adjusted the priority.
static inline void WriteSpriteWords(volatile uint32_t *dst, const uint16_t *stage,
                                    const uint32_t *masks)
{
    for (unsigned i = 0; i < 8; ++i) {
        for (uint32_t bits = masks[i]; bits; bits &= bits - 1u) {
            const unsigned w = i * 32u + __builtin_ctz(bits);
            dst[w] = stage[2 * w] | ((uint32_t)stage[2 * w + 1] << 16);
        }
    }
}

static inline void StageMapEntry(WordUpdates *plan, uint16_t *map,
                                 unsigned i, uint16_t value, bool full)
{
    if (full || map[i] != value) {
        map[i] = value;
        if (!full) MarkWords(plan, i >> 1, (i >> 1) + 1);
    }
}

// Trim unchanged edges in ordinary RAM. Always compare the last published
// image, never the older contents of the alternating back buffer.
static inline UploadSpan ChangedWords(const uint32_t *front, const uint32_t *back, unsigned end)
{
    unsigned first = 0;
    while (first < end && front[first] == back[first]) ++first;
    while (end > first && front[end - 1] == back[end - 1]) --end;
    return (UploadSpan){first, end};
}

// Bit 15 selects the CPU that wins main RAM contention. Remember only
// this bit while an affine frame is on screen. The filesystem can change
// the slot ownership bits independently between entry and exit.
enum { kArm7RamPriority = 1u << 15 };
static inline void SetMode7RamPriority(volatile uint16_t *control, int *saved,
                                      bool affine, bool compare, unsigned vblank)
{
    if (!affine && *saved < 0) return;
    const uint16_t current = *control;
    unsigned want;
    if (affine) {
        if (*saved < 0) *saved = current & kArm7RamPriority;
        // The diagnostic alternates every eight display refreshes.
        want = compare && !(vblank & 8u) ? kArm7RamPriority : 0;
    } else {
        want = *saved;
        *saved = -1;
    }
    if ((current & kArm7RamPriority) != want)
        *control = (current & ~kArm7RamPriority) | want;
}

// A fixed-window raster starts with four affine words per DMA row.
// Only changing controls need an HBlank stream. Keep the streams adjacent
// so a single DMA can publish the used prefix to bank G.
typedef struct {
    unsigned display, words; // offset in controls, total including affine
} FixedRasterLayout;

static inline FixedRasterLayout FixedLayout(unsigned rows, bool scroll, bool display)
{
    const unsigned offset = scroll ? 4u * rows : 0;
    return (FixedRasterLayout){offset, 4u * rows + offset + (display ? rows : 0)};
}

// Reduce deltas modulo the 28-bit origin before checking signed 8.8.
// Keep each representable axis as a backup on absolute-origin DMA.
// Only an entirely exact field can omit absolute writes.
static inline bool SetMode7RowStep(uint32_t *row, const uint32_t *next)
{
    // The same buffer may have held a different header last frame.
    uint32_t pa = (uint16_t)row[0], pc = (uint16_t)row[1];
    bool exact = true;
    if (next) {
        const uint32_t dx = next[2] - row[2], dy = next[3] - row[3];
        if (((dx + 0x8000u) & 0x0fff0000u) == 0) pa |= dx << 16;
        else exact = false;
        if (((dy + 0x8000u) & 0x0fff0000u) == 0) pc |= dy << 16;
        else exact = false;
    }
    row[0] = pa;
    row[1] = pc;
    return exact;
}

enum { kMode7PlaneBytes = 16 * 1024 };
#if SNESDS_VIDEO_SPARSE_UPDATES
enum { kPlaneSpans = 128, kSmallUpload = 64 };
typedef struct {
    unsigned count;
    UploadSpan ranges[kPlaneSpans];
} PlaneUpdates;

// Amortize DMA setup across small gaps. If the list fills, extend its last
// entry. The shadow holds the entire plane, so bridged bytes are valid.
static inline void AddPlaneRange(PlaneUpdates *p, unsigned offset)
{
    unsigned n = p->count;
    if (n && (n == kPlaneSpans || offset <= p->ranges[n - 1].end + 16u)) {
        p->ranges[n - 1].end = offset + 8;
    } else {
        p->ranges[n] = (UploadSpan){offset, offset + 8};
        p->count = n + 1;
    }
}

// Low and high bytes of the same VRAM word belong to separate DS planes.
// A full synchronization also restores VRAM after a change of display mode,
// even if a byte happens to match the previous contents of staging RAM.
static inline unsigned CollectMode7(PlaneUpdates upload[2], const uint16_t *vram,
                                    const uint32_t *changed, uint32_t *map,
                                    uint32_t *tiles, bool full)
{
    unsigned chunks = 0;
    upload[0].count = upload[1].count = 0;
    for (unsigned group = 0; group < 64; ++group) {
        for (uint32_t dirty = full ? UINT32_MAX : changed[group];
             dirty; dirty &= dirty - 1u) {
            const unsigned offset = group * 256 + 8u * __builtin_ctz(dirty);
            const uint16_t *v = vram + offset;
            unsigned low = 0, high = 0;
            for (unsigned i = offset >> 2; i < (offset >> 2) + 2; ++i, v += 4) {
                const unsigned a = v[0] | ((unsigned)v[2] << 16);
                const unsigned b = v[1] | ((unsigned)v[3] << 16);
                const unsigned lo = (a & 0x00ff00ffu) | ((b & 0x00ff00ffu) << 8);
                const unsigned hi = ((a & 0xff00ff00u) >> 8) | (b & 0xff00ff00u);
                if (full || map[i] != lo) { low = 1; map[i] = lo; }
                if (full || tiles[i] != hi) { high = 1; tiles[i] = hi; }
            }
            if (low) AddPlaneRange(&upload[0], offset);
            if (high) AddPlaneRange(&upload[1], offset);
            ++chunks;
        }
    }
    return chunks;
}

// A group is 32 tile IDs. One dirty bit covers eight VRAM words, so a
// 4bpp tile needs either of two adjacent bits. The source wraps at 32K words.
static inline uint32_t PendingTiles(const uint32_t *dirty, unsigned start, unsigned bpp,
                                    uint32_t needed, uint32_t synced)
{
    if (!needed) return 0;
    uint32_t pending = needed & ~synced;
    const unsigned block = (start >> 8) & 127u;
    if (bpp == 2) return pending | (dirty[block] & needed);
    for (unsigned half = 0; half < 2; ++half) {
        uint32_t bits = dirty[(block + half) & 127u];
        if (!bits) continue;
        bits = (bits | bits >> 1) & 0x55555555;
        bits = (bits | bits >> 1) & 0x33333333;
        bits = (bits | bits >> 2) & 0x0f0f0f0f;
        bits = (bits | bits >> 4) & 0x00ff00ff;
        bits = (bits | bits >> 8) & 0x0000ffff;
        pending |= (bits << (16 * half)) & needed;
    }
    return pending;
}
#endif
