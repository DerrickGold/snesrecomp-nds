#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct { uint16_t first, end; } UploadSpan;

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
