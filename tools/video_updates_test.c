// Host checks for DS tile selection, Mode 7 uploads and affine stepping.
// Run from the package root with the commands in README.md.
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define SNESDS_VIDEO_SPARSE_UPDATES 1
#include "../arm9/video_updates.h"

static uint32_t seed = 0x42;
static uint32_t sample(void)
{
    seed = seed * 1664525u + 1013904223u;
    return seed;
}

static void CheckPriority(void)
{
    for (unsigned start = 0; start < 2; ++start) {
        for (unsigned compare = 0; compare < 2; ++compare) {
            int saved = -1;
            uint16_t reg = (start << 15) | 0x0880;
            SetMode7RamPriority(&reg, &saved, false, compare, 0);
            assert(saved == -1 && reg == ((start << 15) | 0x0880));
            for (unsigned i = 0; i < 512; ++i) {
                // Alternate card ownership and simulate a changed priority
                // during a held frame. Never overwrite the original setting.
                const unsigned low = i & 1 ? 0x4800 : 0x4080;
                reg = (reg & 0x8000) | low;
                if (i == 21) reg ^= 0x8000;
                SetMode7RamPriority(&reg, &saved, true, compare, i);
                const unsigned bit = compare && (i % 16 < 8) ? 0x8000 : 0;
                assert(reg == (bit | low) && saved == (int)(start << 15));
            }
            // A marker write releases priority. Re-enter with a new setting
            // and ensure that leaving Mode 7 restores that setting instead.
            SetMode7RamPriority(&reg, &saved, false, false, 0);
            assert(reg == ((start << 15) | 0x4800) && saved == -1);
            reg ^= 0x8000;
            SetMode7RamPriority(&reg, &saved, true, compare, 15);
            assert(reg == 0x4800);
            reg = 0x4080;
            SetMode7RamPriority(&reg, &saved, false, compare, 16);
            assert(reg == (((1 - start) << 15) | 0x4080) && saved == -1);
        }
    }
}

static void CheckSteps(void)
{
    // Cross the origin wrap and signed boundaries in both directions.
    // Vary unused origin bits and seed stale PB/PD to check replacement.
    for (int d = -32769; d <= 32769; ++d) {
        const uint32_t x = (sample() & 0xf0000000u) | 0x0fffffffu;
        const uint32_t y = sample() & 0xf0000000u;
        uint32_t row[] = {0x1234ffff, 0xabcd8000, x, y, 5, 6, 7};
        const uint32_t next[] = {1, 2, (x + d) & 0x0fffffffu, (y - d) & 0x0fffffffu};
        const bool exact = SetMode7RowStep(row, next);
        const int dx = d >= INT16_MIN && d <= INT16_MAX ? d : 0;
        const int dy = -d >= INT16_MIN && -d <= INT16_MAX ? -d : 0;
        assert(row[0] == (0xffffu | ((uint32_t)dx << 16)));
        assert(row[1] == (0x8000u | ((uint32_t)dy << 16)));
        assert(exact == (dx == d && dy == -d));
        if (exact) {
            assert(((x + (int16_t)(row[0] >> 16)) & 0x0fffffffu) == next[2]);
            assert(((y + (int16_t)(row[1] >> 16)) & 0x0fffffffu) == next[3]);
        }
        // Reuse the same buffer as a masked header or the last visible row.
        assert(SetMode7RowStep(row, NULL));
        assert(row[0] == 0xffffu && row[1] == 0x8000u);
        assert(row[2] == x && row[3] == y);
        assert(row[4] == 5 && row[5] == 6 && row[6] == 7);
    }
    uint32_t row[] = {3, 4, 0, 0};
    assert(!SetMode7RowStep(row, (uint32_t[]){0, 0, 0x10001, 0x08000001}));
    assert(row[0] == 3 && row[1] == 4);
    assert(SetMode7RowStep(row, (uint32_t[]){0, 0, 32767, -32768}));
    assert(row[0] == 0x7fff0003 && row[1] == 0x80000004);
}

static void CheckTiles(void)
{
    uint32_t dirty[128] = {0};
    // Losing visibility relinquishes the saved copy. On its first frame
    // back the tile must be decoded even with an empty global dirty map.
    assert(PendingTiles(dirty, 0, 4, 0, 1) == 0);
    assert(PendingTiles(dirty, 0, 4, 1, 0) == 1);
    for (unsigned bpp = 2; bpp <= 4; bpp += 2) {
        for (unsigned i = 0; i < 4096; ++i) {
            unsigned block = sample() & 255;
            dirty[block & 127] = sample();
            dirty[(block + 1) & 127] = sample();
            uint32_t needed = sample(), synced = sample(), expected = 0;
            for (unsigned tile = 0; tile < 32; ++tile) {
                uint32_t bit = 1u << tile;
                if (!(needed & bit)) continue;
                if (!(synced & bit)) expected |= bit;
                for (unsigned part = 0; part < bpp / 2; ++part) {
                    unsigned chunk = (block * 32 + tile * (bpp / 2) + part) & 4095;
                    if ((dirty[chunk >> 5] >> (chunk & 31)) & 1u) expected |= bit;
                }
            }
            assert(PendingTiles(dirty, block * 256, bpp, needed, synced) == expected);
        }
    }
}

static void CheckPlanes(void)
{
    static uint16_t vram[kMode7PlaneBytes];
    static uint32_t staging[2][kMode7PlaneBytes / 4];
    static uint8_t displayed[2][kMode7PlaneBytes];
    PlaneUpdates plans[2];
    for (unsigned frame = 0; frame < 400; ++frame) {
        uint32_t dirty[64] = {0};
        bool full = frame == 0 || frame == 200;
        if (full) memset(displayed, 0xab, sizeof displayed);
        if (frame == 1) {
            // More isolated map changes than the bounded list holds.
            for (unsigned i = 0; i < kMode7PlaneBytes; i += 64) {
                vram[i] ^= 1;
                dirty[i >> 8] |= 1u << ((i >> 3) & 31);
            }
        } else if (frame == 2) {
            vram[kMode7PlaneBytes - 1] ^= 0xff00;
            dirty[63] |= 1u << 31;
        } else if (frame > 3) {
            for (unsigned j = 0; j < 80; ++j) {
                unsigned i = (sample() >> 8) % kMode7PlaneBytes;
                vram[i] = sample();
                dirty[i >> 8] |= 1u << ((i >> 3) & 31);
            }
        }
        CollectMode7(plans, vram, dirty, staging[0], staging[1], full);
        if (frame == 1) assert(plans[0].count == kPlaneSpans && !plans[1].count);
        if (frame == 2) assert(plans[1].count == 1 && !plans[0].count);
        if (frame == 3) assert(!plans[0].count && !plans[1].count);
        for (unsigned p = 0; p < 2; ++p) {
            assert(plans[p].count <= kPlaneSpans);
            unsigned last = 0;
            for (unsigned i = 0; i < plans[p].count; ++i) {
                UploadSpan s = plans[p].ranges[i];
                assert(last <= s.first && s.first < s.end && s.end <= kMode7PlaneBytes);
                assert(!(s.first & 7) && !(s.end & 7));
                last = s.end;
                memcpy(displayed[p] + s.first, (uint8_t *)staging[p] + s.first, s.end - s.first);
            }
            for (unsigned i = 0; i < kMode7PlaneBytes; ++i)
                assert(displayed[p][i] == (uint8_t)(vram[i] >> (8 * p)));
        }
    }
}

int main(void)
{
    CheckTiles();
    CheckPlanes();
    CheckSteps();
    CheckPriority();
    puts("PASS  8192 tile masks, 400 Mode 7 frames, 65539 affine step pairs and RAM priority transitions");
    return 0;
}
