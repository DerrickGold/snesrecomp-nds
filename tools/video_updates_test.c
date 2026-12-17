// Host checks for DS tile selection, Mode 7 uploads and affine stepping.
// Run from the package root with the commands in README.md.
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define SNESDS_VIDEO_SPARSE_UPDATES 1
#include "../arm9/video_updates.h"
#include "../arm9/video_m7_fill.h"

static uint32_t seed = 0x42;
static uint32_t sample(void)
{
    seed = seed * 1664525u + 1013904223u;
    return seed;
}

static void CheckScroll(void)
{
    enum { lines = 192, max_copies = 3, capacity = lines * max_copies + 2 };
    static uint32_t buffers[2][capacity][4], expected[capacity][4];
    memset(buffers, 0xcd, sizeof buffers);
    for (unsigned frame = 0; frame < 1024; ++frame) {
        uint32_t (*rows)[4] = buffers[frame & 1];
        const unsigned copies = 1 + (frame / 2) % max_copies;
        memcpy(expected, rows, sizeof expected);
        unsigned pending = 0;
        for (unsigned k = 0, end; k < lines; k = end) {
            // Exercise hidden starts/ends, single-row transitions and long
            // runs. Poisoned words from the previous frame may stay hidden.
            const unsigned pattern = frame % 8;
            end = k + (pattern == 2 ? 1 : 1 + (sample() >> 27));
            if (end > lines) end = lines;
            const bool text = pattern == 0 ? false : pattern == 1 ? true :
                              pattern == 2 ? (k & 1) : (sample() >> 31);
            for (unsigned l = 0; l < 4; ++l)
                expected[k][l] = rows[k][l] = sample();
            if (text) {
                for (unsigned j = k + 1; j < end; ++j)
                    memcpy(expected[j], expected[k], 3 * sizeof(uint32_t));
            }
            for (unsigned i = 1; i < copies; ++i) {
                for (unsigned j = k; j < end; ++j)
                    if (text || !j) memcpy(expected[i * lines + j], expected[j], sizeof *rows);
            }
            StageMode7Scroll(rows, lines, copies, &pending, k, end, text);
        }
        memcpy(expected[copies * lines], expected[0], sizeof *rows);
        // Check guards, untouched hidden offsets and the canary after DMA.
        assert(!memcmp(rows, expected, sizeof expected));
    }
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

static void CheckPalettes(void)
{
    // Regular BG, OBJ, extended BG and two additional Mode 0 layouts.
    const unsigned widths[] = {256, 256, 5, 4};
    const unsigned sizes[] = {256, 128, 40, 32};
    for (unsigned layout = 0; layout < 4; ++layout) {
        const unsigned width = widths[layout], n = sizes[layout];
        uint16_t colors[256] = {0}, stage[256] = {0};
        uint16_t ds[2048], expected[2048];
        PaletteChanges plan;
        for (unsigned frame = 0; frame < 160; ++frame) {
            const bool force = frame == 0 || frame == 80;
            if (force) {
                memset(ds, 0xab, sizeof ds);
                memset(expected, 0xab, sizeof expected);
            }
            if (frame == 1) colors[0] = 0x8000;  // unused SNES bit
            if (frame == 2) colors[n - 1] ^= 1;
            if (frame == 3)
                for (unsigned j = 0; j < n; ++j) colors[j] ^= 0x7fff;
            if (frame > 4 && !force)
                for (unsigned j = 0; j < frame % 57; ++j) colors[(sample() >> 8) % n] = sample();
            StageColors(&plan, stage, colors, n, force);
            if (force || (frame == 3 && n > kPaletteLimit)) assert(plan.count == kPaletteFull);
            if (frame == 1 || frame == 4) assert(!plan.count);
            if (frame == 2) assert(plan.count == 1 && plan.index[0] == n - 1);
            for (unsigned j = 0; j < n; ++j)
                expected[(j / width) * 256 + j % width] = colors[j] & 0x7fff;
            WriteColors(&plan, stage, ds, width, n);
            assert(!memcmp(ds, expected, sizeof ds));
        }
    }
}

static void CheckSpriteWords(void)
{
    uint32_t masks[8], visible[256], expected[256];
    uint16_t stage[512];
    for (unsigned frame = 0; frame < 400; ++frame) {
        for (unsigned k = 0; k < 8; ++k)
            masks[k] = frame == 0 ? UINT32_MAX : frame == 1 ? 0 : sample();
        for (unsigned w = 0; w < 256; ++w) {
            const uint32_t data = sample();
            stage[2 * w] = (uint16_t)data;
            stage[2 * w + 1] = (uint16_t)(data >> 16);
            if ((masks[w >> 5] >> (w & 31)) & 1u) expected[w] = data;
        }
        WriteSpriteWords(visible, stage, masks);
        assert(!memcmp(visible, expected, sizeof visible));
    }
}

static void CheckSpans(void)
{
    static uint16_t map[4096], display[4096];
    WordUpdates plan = {0};
    for (unsigned frame = 0; frame < 128; ++frame) {
        plan.count = 0;
        const bool full = frame % 32 == 0;
        if (full) {
            memset(display, 0xcd, sizeof display);
            MarkWords(&plan, 0, 2048);
        }
        for (unsigned i = 0; i < 4096; ++i) {
            const bool change = frame == 1 ? i == 4095 : frame > 2 && (sample() >> 26) == 0;
            StageMapEntry(&plan, map, i, map[i] ^ change, full);
        }
        if (frame == 1) assert(plan.count == 1 && plan.spans[0].first == 2047);
        if (frame == 2) assert(!plan.count);
        assert(plan.count <= kMaxSpans);
        unsigned last = 0;
        for (unsigned i = 0; i < plan.count; ++i) {
            UploadSpan s = plan.spans[i];
            assert(last <= s.first && s.first < s.end && s.end <= 2048);
            memcpy(display + 2 * s.first, map + 2 * s.first, 4 * (s.end - s.first));
            last = s.end;
        }
        assert(!memcmp(display, map, sizeof display));
    }
    plan.count = 0;
    MarkWords(&plan, 0, 16383);
    MarkWords(&plan, 16383, 16384);
    assert(plan.count == 1 && plan.spans[0].end == 16384);
    // A contiguous run can cross the end of one mask into the next.
    plan.count = 0;
    MarkMask(&plan, 0xc0000000u, 0, 8);
    MarkMask(&plan, 3, 256, 8);
    assert(plan.count == 1 && plan.spans[0].first == 240 && plan.spans[0].end == 272);
    for (unsigned i = 0; i < 4096; ++i) {
        const unsigned stride = i & 1 ? 1 : 8;
        const uint32_t mask = i == 0 ? 0 : i == 1 ? UINT32_MAX : sample();
        plan.count = 0;
        MarkMask(&plan, mask, 0, stride);
        for (unsigned j = 0; j < 32; ++j) {
            bool covered = false;
            for (unsigned k = 0; k < plan.count; ++k)
                covered |= plan.spans[k].first <= j * stride && plan.spans[k].end >= (j + 1) * stride;
            assert(covered == ((mask >> j) & 1u));
        }
    }
    uint32_t old[16] = {0}, next[16] = {0};
    UploadSpan s = ChangedWords(old, next, 16);
    assert(s.first == s.end);
    next[2] = next[13] = 3;
    s = ChangedWords(old, next, 16);
    assert(s.first == 2 && s.end == 14);
    next[0] = next[15] = 1;
    s = ChangedWords(old, next, 16);
    assert(!s.first && s.end == 16);
}

static void CheckMode7Fill(void)
{
    // The lower field can start two rows after BG2 was last enabled. A
    // pre-existing text background still owns its line, even near a split.
    const uint32_t display[] = {0x801, 0x801, 0x801, 0xc02, 0x701, 0xc02, 0x801};
    for (unsigned i = 0; i < 7; ++i)
        assert(Mode7PrimeFill(display + i, 7 - i) == (i == 1 || i == 2));
    assert(!Mode7PrimeFill(display + 1, 2));
    assert(Mode7PrimeFill(display + 2, 2));

    Mode7MaskPlan plan = {0};
    Mode7RequireMasks(&plan, 0, 0x001f3f3fu);
    Mode7RequireMasks(&plan, 0x10000000u, 0x001f1b3fu);
    Mode7RequireMasks(&plan, 0x00001820u, 0x001f3f3fu);
    assert(!(plan.required & plan.forbidden));
    assert((0x001f3f3fu & ~plan.forbidden) == 0x001f1b3fu);
    // WIN1 is now used for a tint. Its mask cannot be constant.
    Mode7RequireMasks(&plan, 0x10180000u, 0x001f3f3fu);
    assert(plan.required & plan.forbidden);
    assert(kFillWords * 385 * sizeof(uint32_t) <= 16384);
    assert(kFullFillWords * 385 * sizeof(uint32_t) > 16384);

    // Check the clipped interval against independent per-pixel sampling.
    for (int n = 0; n < 25000; ++n) {
        int x = (int)(sample() % 900000u) - 300000;
        int y = (int)(sample() % 900000u) - 300000;
        int dx = n % 5 ? (int16_t)sample() : 0;
        int dy = n % 7 ? (int16_t)sample() : 0;
        int left = 0, right = 256;
        bool visible = ClipMode7Axis(x, dx, &left, &right) && ClipMode7Axis(y, dy, &left, &right);
        for (int i = 0; i < 256; ++i) {
            bool inside = (unsigned)(x + i * dx) < 1024u * 256u &&
                          (unsigned)(y + i * dy) < 1024u * 256u;
            assert(inside == (visible && left <= i && i < right));
        }
    }
}

int main(void)
{
    // Two frames and the wrap guard, with any combination of controls.
    for (unsigned mask = 0; mask < 4; ++mask) {
        const unsigned rows = 385;
        const FixedRasterLayout layout = FixedLayout(rows, mask & 1, mask & 2);
        assert(layout.display == ((mask & 1) ? 4 * rows : 0));
        assert(layout.words == rows * (4 + (mask & 1) * 4 + (mask >> 1)));
        assert(layout.words * sizeof(uint32_t) <= 16384);
    }
    CheckPalettes();
    CheckSpans();
    CheckSpriteWords();
    CheckTiles();
    CheckPlanes();
    CheckSteps();
    CheckPriority();
    CheckScroll();
    CheckMode7Fill();
    puts("PASS  Palette and sprite updates, map spans, 8192 tile masks, 400 Mode 7 frames, 6.4M exterior samples, 65539 affine step pairs, RAM priority transitions and 1024 scroll tables");
    return 0;
}
