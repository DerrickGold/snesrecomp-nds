#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    uint32_t base_word;  // SNES word address of tile 0
    uint8_t bpp;         // 2 or 4, 0 = not converted yet
    bool opaque_zero;    // BG3 addend uses a palette entry for empty texels
} TileWindow;

typedef struct { uint16_t first, end; } UploadSpan;

// Four-plane windows begin on a tile boundary. A 16-word tile cannot
// straddle the 32768-word wrap, including the very last VRAM tile.
static inline void PackTile4(volatile uint32_t *dst, const uint16_t *vram,
                             unsigned word, const uint32_t *lut)
{
    const uint16_t *tile = vram + (word & 0x7fffu);
    for (unsigned r = 0; r < 8; ++r) {
        const uint16_t a = tile[r], b = tile[8 + r];
        dst[r] = lut[a & 255u] | (lut[a >> 8] << 1) |
                 (lut[b & 255u] << 2) | (lut[b >> 8] << 3);
    }
}

static inline void ExpandTextScroll(uint32_t (*rows)[4], unsigned first, unsigned end)
{
    const uint32_t a = rows[first][0], b = rows[first][1], c = rows[first][2];
    for (unsigned j = first + 1; j < end; ++j) {
        rows[j][0] = a;
        rows[j][1] = b;
        rows[j][2] = c;
    }
}

// Without affine rows or priority bands, only the starts of captured
// runs can change the text offsets and layer controls. Resolve split
// layers at each start, in the same BG2 then BG3 order as a full frame.
// BG3 aliases one of the first three offsets when split. Otherwise its
// independent values must stay intact whenever it is displayed.
typedef struct { bool scroll, bgcnt, dispcnt; } TextRaster;

// When supplied, runs lists the source rows in order, from 0 through
// the exclusive sentinel lines. The dense path also works without an index.
static inline TextRaster StageTextControls(const uint8_t *src, const uint8_t *runs, unsigned lines,
                                            uint32_t (*scroll)[4], uint32_t (*bg)[2],
                                            uint32_t *display, uint32_t *window,
                                            uint32_t fourth_enable, const int8_t low_layer[2])
{
    const int bg2 = low_layer[0], bg3 = low_layer[1];
    TextRaster change = {0};
    for (unsigned row = 0, k = 0; k < lines; k = runs ? runs[++row] : k + 1) {
        if (!runs && src[k] != k) continue;
        if (bg2 >= 0) scroll[k][2] = scroll[k][bg2];
        if (bg3 >= 0) scroll[k][3] = scroll[k][bg3];
        change.scroll |= (bg3 < 0 && (display[k] & fourth_enable)) ||
                         scroll[k][0] != scroll[0][0] || scroll[k][1] != scroll[0][1] ||
                         scroll[k][2] != scroll[0][2];
        change.bgcnt |= bg[k][0] != bg[0][0] || bg[k][1] != bg[0][1];
        change.dispcnt |= display[k] != display[0];
    }
    if (!change.scroll && !change.bgcnt && !change.dispcnt && !window) return change;
    for (unsigned row = 0, k = 0, end; k < lines; k = end) {
        if (runs) end = runs[++row];
        else for (end = k + 1; end < lines && src[end] != end; ++end) {}
        if (change.scroll) {
            if (bg3 < 0) ExpandTextScroll(scroll, k, end);
            else {
                const uint32_t a = scroll[k][0], b = scroll[k][1], c = scroll[k][2], d = scroll[k][3];
                for (unsigned j = k + 1; j < end; ++j) {
                    scroll[j][0] = a;
                    scroll[j][1] = b;
                    scroll[j][2] = c;
                    scroll[j][3] = d;
                }
            }
        }
        if (change.bgcnt) {
            const uint32_t a = bg[k][0], b = bg[k][1];
            for (unsigned j = k + 1; j < end; ++j) {
                bg[j][0] = a;
                bg[j][1] = b;
            }
        }
        if (change.dispcnt) {
            const uint32_t d = display[k];
            for (unsigned j = k + 1; j < end; ++j) display[j] = d;
        }
        if (window) {
            const uint32_t w = window[k];
            for (unsigned j = k + 1; j < end; ++j) window[j] = w;
        }
    }
    return change;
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
    if (!force && !memcmp(staged, colors, count * sizeof *staged)) return;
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
#if SNESDS_VIDEO_MODE3
    if (bpp == 8) {
        // An 8bpp tile spans four bits. Each 256-word block holds eight tiles.
        for (unsigned quarter = 0; quarter < 4; ++quarter) {
            uint32_t bits = dirty[(block + quarter) & 127u];
            if (!bits) continue;
            bits = (bits | bits >> 1 | bits >> 2 | bits >> 3) & 0x11111111;
            bits = (bits | bits >> 3) & 0x03030303;
            bits = (bits | bits >> 6) & 0x000f000f;
            bits = (bits | bits >> 12) & 0xff;
            pending |= (bits << (8 * quarter)) & needed;
        }
        return pending;
    }
#endif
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

// When a text background alternates between two tile sets, each DS
// character page retains its own source and set of synchronized tiles.
// The current page still uses the ordinary layer's window and tile mask.
typedef struct {
    TileWindow window;
    uint32_t synced[32];
    const void *owner;
    uint64_t generation;
} InactiveTextPage;

static inline void BindTextPages(InactiveTextPage *idle, TileWindow *current,
                                 const void *owner, uint64_t generation)
{
    // A reset or rebound PPU may have replaced VRAM without dirty writes.
    if (!owner || !generation || idle->owner != owner || idle->generation != generation) {
        current->bpp = idle->window.bpp = 0;
        idle->owner = owner;
        idle->generation = generation;
    }
}

static inline void SwitchTextPage(InactiveTextPage *idle, TileWindow *current,
                                  uint32_t *synced, bool available, bool was_spare,
                                  bool spare, unsigned fixed_tile)
{
    if (!available || current->bpp != 4) {
        // Mode 7, a hidden layer, a fixed window or an unknown mapping
        // can repurpose either area. Keep the ordinary full-refresh path.
        idle->window.bpp = 0;
        if (was_spare != spare) current->bpp = 0;
        return;
    }
    if (was_spare == spare) return;
    const TileWindow old = *current;
    *current = idle->window;
    idle->window = old;
    for (unsigned g = 0; g < 32; ++g) {
        const uint32_t bits = synced[g];
        synced[g] = idle->synced[g];
        idle->synced[g] = bits;
    }
    // Publication restores one fixed-colour tile on leaving the spare.
    if (was_spare) idle->synced[fixed_tile >> 5] &= ~(1u << (fixed_tile & 31));
}

static inline void InvalidateIdleTiles(InactiveTextPage *idle, const uint32_t *dirty)
{
    if (!dirty) idle->window.bpp = 0;
    if (idle->window.bpp != 4) return;
    for (unsigned g = 0; g < 32; ++g) {
        const uint32_t bits = idle->synced[g];
        if (!bits) continue;
        const unsigned start = idle->window.base_word + g * 512u;
        const uint32_t stale = PendingTiles(dirty, start, 4, bits, bits);
        if (stale) idle->synced[g] = bits & ~stale;
    }
}

// One 4bpp layer at a time can change character pages. Reuse an active spare
// when it needs no stores. When it must be updated or returned to its
// owner, synchronize the primary before changing the display control.
static inline bool UseSpareTextPage(bool front_spare, bool available, bool valid,
                                    unsigned previous, unsigned base, const uint32_t *dirty,
                                    const uint32_t *synced, const uint32_t *referenced,
                                    const uint32_t *shared)
{
    if (!available || !valid) return false;
    if (base != previous) return !front_spare;
#if !SNESDS_TILED_RASTER_VRAM
    if (!front_spare) return false;
#endif
    // A scene can replace the tiles without moving their base address.
    // For buffered tiled output either page can be the displayed one.
    for (unsigned g = 0; g < 32; ++g) {
        uint32_t needed = referenced ? referenced[g] : UINT32_MAX;
        if (shared) needed |= shared[g];
        if (PendingTiles(dirty, base + g * 512u, 4, needed, synced[g])) return !front_spare;
    }
    return front_spare;
}

// The spare page belongs to at most one displayed layer. Keep its
// physical contents and synchronization bits together when ownership
// changes. Release to the dedicated pages before another layer can
// acquire it. Neither layer may update a spare still on screen.
typedef struct {
    unsigned base;
    const uint32_t *needed;
    bool active;
} TextSource;

static inline unsigned PrepareTextPages(InactiveTextPage *idle, TileWindow *windows,
        uint32_t synced[][32], const void *owner, uint64_t generation,
        const uint32_t *dirty, unsigned front, bool available,
        const TextSource src[2], bool shared, unsigned fixed_tile)
{
    if (!owner || !generation || idle->owner != owner || idle->generation != generation)
        windows[1].bpp = 0;
    BindTextPages(idle, windows, owner, generation);
    unsigned layer = front ? front - 1 : 0;
#if !SNESDS_TILED_RASTER_VRAM
    // Buffered raster presentation also protects same-base BG1 edits.
    // Its next update may need the spare even without a source flip.
    if (!front && available && !shared && src[1].active && windows[1].bpp == 4 &&
        src[1].base != windows[1].base_word &&
        !(src[0].active && windows[0].bpp == 4 && src[0].base != windows[0].base_word))
        layer = 1;
#endif
    TileWindow *win = &windows[layer];
    const bool allow = available && src[layer].active && !(layer && shared);
    const bool spare = UseSpareTextPage(front != 0, allow, win->bpp == 4,
        win->base_word, src[layer].base, dirty, synced[layer], src[layer].needed,
        shared ? src[1].needed : NULL);
    SwitchTextPage(idle, win, synced[layer], allow, front != 0, spare, fixed_tile);
    return spare ? layer + 1 : 0;
}

#endif // SNESDS_VIDEO_SPARSE_UPDATES

// The DS shows a background from the second line after its DISPCNT bit is set and sprites
// from the next line, but hides them at once. SNES layers that start on a line (a raster
// split, the end of forced blank) would lose their first rows. Set their bits that much
// earlier, where the same delay still hides them. Row 0 is loaded in VBlank, long before
// its line, so it stays as it is.
static inline void EnableLayersEarly(uint32_t *display, unsigned lines)
{
    const uint32_t bg = 0xf00u, obj = 0x1000u;
    uint32_t before1 = display[0], before2 = display[0];  // as sent for the lines above
    for (unsigned k = 1; k < lines; ++k) {
        const uint32_t next = (k + 1 < lines ? display[k + 1] & (bg | obj) : 0u) |
                              (k + 2 < lines ? display[k + 2] & bg : 0u);
        display[k] |= next & ((~before2 & bg) | (~before1 & obj));
        before2 = before1;
        before1 = display[k];
    }
}

// Only the last two lines of a constant display run can gain a bit
// from the following run. Read the already adjusted preceding lines
// even when two transitions are just one line apart. Never edit row 0.
static inline void EnableRunsEarly(uint32_t *display, unsigned lines, const uint8_t *runs)
{
    const uint32_t bg = 0xf00u, obj = 0x1000u;
    for (unsigned i = 1; runs[i] < lines; ++i) {
        unsigned end = runs[i], k = end > 2 ? end - 2 : 1;
        if (k < runs[i-1]) k = runs[i-1];
        for (; k < end; ++k) {
            const uint32_t next = (display[k+1] & (bg | obj)) |
                                  (k+2 < lines ? display[k+2] & bg : 0u);
            display[k] |= next & ((~display[k > 1 ? k-2 : 0] & bg) | (~display[k-1] & obj));
        }
    }
}
