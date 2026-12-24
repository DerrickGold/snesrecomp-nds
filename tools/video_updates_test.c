// Host checks for DS tile selection, Mode 7 uploads and affine stepping.
// Run from the package root with the commands in README.md.
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define SNESDS_VIDEO_SPARSE_UPDATES 1
#define SNESDS_VIDEO_MODE3 1
#include "../arm9/video_updates.h"
#include "../arm9/video_mode2.h"
#include "../arm9/video_glide.h"
#include "../arm9/video_m7_fill.h"

static uint32_t seed = 0x42;
static uint32_t sample(void)
{
    seed = seed * 1664525u + 1013904223u;
    return seed;
}

static void CheckTextPages(void)
{
    uint32_t needed[32] = {1}, synced[32] = {1}, second[32] = {0};
    uint32_t dirty[128] = {0};
    for (unsigned f = 0; f < 2; ++f) {
        assert(!UseSpareTextPage(f, false, true, 0x3000, 0, dirty, synced, needed, NULL));
        assert(!UseSpareTextPage(f, true, false, 0x3000, 0, dirty, synced, needed, NULL));
        // Switch only into an inactive page. No updates keep the active page.
        assert(UseSpareTextPage(f, true, true, 0x3000, 0, dirty, synced, needed, NULL) == !f);
        assert(UseSpareTextPage(f, true, true, 0, 0, dirty, synced, needed, NULL) == !!f);
    }
    dirty[0] = 4; // tile 1 is outside the first layer's references
    assert(UseSpareTextPage(true, true, true, 0, 0, dirty, synced, needed, NULL));
    second[0] = 2;
#if SNESDS_TILED_RASTER_VRAM
    assert(UseSpareTextPage(false, true, true, 0, 0, dirty, synced, needed, second));
#endif
    assert(!UseSpareTextPage(true, true, true, 0, 0, dirty, synced, needed, second));
    synced[0] |= 2;
    assert(!UseSpareTextPage(true, true, true, 0, 0, dirty, synced, needed, second));
    dirty[0] = 0;
    assert(UseSpareTextPage(true, true, true, 0, 0, dirty, synced, needed, second));
    assert(!UseSpareTextPage(true, true, true, 0, 0, dirty, synced, NULL, NULL));
    needed[8] = synced[8] = 1;
    dirty[0] = 2; // 0x7000 + tile 256 wraps to VRAM zero
    assert(!UseSpareTextPage(true, true, true, 0x7000, 0x7000, dirty, synced, needed, NULL));

    // Check every 4bpp tile against a pixel-by-pixel read, including mirrors.
    static uint16_t vram[32768];
    uint32_t lut[256] = {0};
    for (unsigned i = 0; i < 256; ++i)
        for (unsigned x = 0; x < 8; ++x)
            lut[i] |= ((i >> (7 - x)) & 1u) << (4 * x);
    for (unsigned w = 0; w < 32768; ++w) vram[w] = sample();
    for (unsigned w = 0; w < 65536; w += 16) {
        uint32_t packed[8];
        PackTile4(packed, vram, w, lut);
        for (unsigned y = 0; y < 8; ++y) {
            for (unsigned x = 0; x < 8; ++x) {
                unsigned pixel = 0;
                for (unsigned p = 0; p < 4; ++p) {
                    unsigned bits = vram[(w + y + 8 * (p / 2)) & 32767u];
                    pixel |= ((bits >> (7 - x + 8 * (p & 1))) & 1u) << p;
                }
                assert(pixel == ((packed[y] >> (4 * x)) & 15u));
            }
        }
    }
}

static void CheckInactivePage(void)
{
    enum { fixed_tile = 512 };
    static uint16_t vram[32768], page[2][1024][16];
    InactiveTextPage idle = {0};
    TileWindow current = {0};
    uint32_t synced[32] = {0}, dirty[128] = {0};
    bool front = false;
    uint64_t generation = 1;
    unsigned base = 0x7000;
    for (unsigned w = 0; w < 32768; ++w) vram[w] = sample();
    // Retain the source words in lieu of encoded pixels. PackTile4 is
    // checked separately. Model both banks and the fixed-tile restore.
    for (unsigned frame = 0; frame < 4096; ++frame) {
        uint32_t needed[32], shared[32];
        memset(dirty, 0, sizeof dirty);
        if (frame == 1 || frame == 3 || frame == 4) base ^= 0x4000;
        if (frame == 1 || frame == 2) {
            // Both planes of the idle page, including the wrapped tile.
            const unsigned w = frame == 1 ? 0x7ff0 : 8;
            vram[w] ^= 1;
            dirty[w >> 8] |= 1u << ((w >> 3) & 31);
        }
        if (frame > 5) {
            if (frame % 4 == 0) base = (sample() >> 29) << 12;
            for (unsigned j = 0; j < frame % 71; ++j) {
                const unsigned w = sample() >> 17;
                vram[w] ^= 0x55aa;
                dirty[w >> 8] |= 1u << ((w >> 3) & 31);
            }
            if (!(frame % 97)) memset(dirty, 0xff, sizeof dirty);
            if (!(frame % 101)) {
                ++generation;
                memset(vram, 0x4a, sizeof vram);
            }
        }
        for (unsigned g = 0; g < 32; ++g) {
            needed[g] = frame < 6 || !(frame % 11) ? UINT32_MAX : sample();
            shared[g] = frame % 3 ? 0 : sample();
        }
        // A mode change may overwrite any tile in the borrowed page.
        const bool available = frame < 6 || frame % 41;
        BindTextPages(&idle, &current, vram, generation);
        const bool spare = UseSpareTextPage(front, available, current.bpp == 4, current.base_word,
                                            base, dirty, synced, needed, shared);
        SwitchTextPage(&idle, &current, synced, available, front, spare, fixed_tile);
        if (!available) memset(page[1], 0xa7, sizeof page[1]);
        if (front && !spare) memset(page[1][fixed_tile], 0x11, sizeof page[1][fixed_tile]);
        const bool full = current.bpp != 4 || current.base_word != base;
        current = (TileWindow){base, 4, false};
        unsigned converted = 0;
        for (unsigned g = 0; g < 32; ++g) {
            const uint32_t mask = needed[g] | shared[g];
            uint32_t pending = PendingTiles(dirty, base + 512u * g, 4, mask, full ? 0 : synced[g]);
            synced[g] = mask;
            for (unsigned bit = 0; bit < 32; ++bit) {
                if (!(mask & (1u << bit))) continue;
                const unsigned n = g * 32 + bit;
                const uint16_t *src = vram + ((base + n * 16) & 32767u);
                if (pending & (1u << bit)) {
                    memcpy(page[spare][n], src, 32);
                    ++converted;
                }
                assert(!memcmp(page[spare][n], src, 32));
            }
        }
#if SNESDS_TILED_RASTER_VRAM
        if (frame && available && frame % 101 && converted) assert(front != spare);
#endif
        if (frame < 6) {
            const unsigned expected[] = {1024, 1024, 0, 2, 1, 0};
            assert(converted == expected[frame]);
        }
        InvalidateIdleTiles(&idle, dirty);
        front = spare;
    }
    current.bpp = idle.window.bpp = 4;
    InvalidateIdleTiles(&idle, NULL);
    assert(!idle.window.bpp);
    idle.window.bpp = 4;
    BindTextPages(&idle, &current, page, generation);
    assert(!current.bpp && !idle.window.bpp);
    current.bpp = idle.window.bpp = 4;
    BindTextPages(&idle, &current, page, 0);
    assert(!current.bpp && !idle.window.bpp);
}

// Model three physical pages and verify the data visible to both
// backgrounds after each preparation. Use a unique value per SNES
// tile and revision so a stale reference or swapped owner is visible.
static void CheckSharedTextPages(void)
{
    uint32_t vram[2048], page[3][1024] = {0}, dirty[128], mask[2][32], synced[2][32] = {0};
    InactiveTextPage idle = {0};
    TileWindow win[2] = {0};
    unsigned front = 0, generation = 1;
    unsigned used[3] = {0};
    for (unsigned i = 0; i < 2048; ++i) vram[i] = i + 1;
    for (unsigned f = 0; f < 3000; ++f) {
        memset(dirty, 0, sizeof dirty);
        const bool reset = f && f % 127 == 0;
        if (reset) {
            ++generation;
            for (unsigned i = 0; i < 2048; ++i) vram[i] += 2048;
        }
        for (unsigned j = 0; j < f % 37; ++j) {
            unsigned tile = sample() >> 21;
            vram[tile] += 2048;
            dirty[tile >> 4] |= 1u << (2 * (tile & 15) + (j & 1));
        }
        TextSource src[2];
        const bool available = f % 83 != 82;
        for (unsigned l = 0; l < 2; ++l) {
            for (unsigned g = 0; g < 32; ++g)
                mask[l][g] = f < 6 ? UINT32_MAX : sample();
            // Start with just the second layer flipping, then compete.
            src[l].base = f < 6 ? (l ? (f & 1) * 0x3000u : 0x7000u) : (sample() >> 29) << 12;
            src[l].needed = mask[l];
            src[l].active = f < 6 || (sample() >> 29) != 0;
        }
        const bool shared = src[0].active && src[1].active && src[0].base == src[1].base;
        unsigned next = PrepareTextPages(&idle, win, synced, vram, generation, dirty,
                                         front, available, src, shared, 512);
        assert(next <= 2 && (!front || !next || front == next));
        assert(!next || (available && src[next - 1].active && !(next == 2 && shared)));
#if SNESDS_TILED_RASTER_VRAM
        assert(next != 2);
#else
        if (f < 6) assert(next == 2 * (f & 1));
#endif
        ++used[next];
        for (unsigned l = 0; l < 2; ++l) {
            if (!src[l].active || (l && shared)) {
                win[l].bpp = 0;
                continue;
            }
            const unsigned dest = next == l + 1 ? 2 : l;
            const unsigned base = src[l].base;
            const bool full = win[l].bpp != 4 || win[l].base_word != base;
            win[l] = (TileWindow){base, 4, false};
            for (unsigned g = 0; g < 32; ++g) {
                uint32_t need = mask[l][g] | (shared ? mask[1][g] : 0);
                uint32_t pending = PendingTiles(dirty, base + 512u*g, 4, need, full ? 0 : synced[l][g]);
                synced[l][g] = need;
                if (front && dest == 2) assert(!pending);
                for (; need; need &= need - 1) {
                    unsigned n = 32*g + __builtin_ctz(need);
                    uint32_t value = vram[(base / 16 + n) & 2047];
                    if (pending & (1u << (n & 31))) page[dest][n] = value;
                    assert(page[dest][n] == value);
                }
            }
        }
        InvalidateIdleTiles(&idle, dirty);
        if (!available) memset(page[2], 0, sizeof page[2]);
        if (front && !next) page[2][512] = 0;
        front = next;
    }
    assert(used[0] && used[1]);
#if !SNESDS_TILED_RASTER_VRAM
    assert(used[2]);
#endif
}

static void CheckMode2(void)
{
    static uint16_t vram[32768];
    Mode2Offsets o = {0};
    assert(Mode2Word(0x2f, 0, 28) == 0x2f80);
    assert(Mode2Word(0x2f, 32, 32) == 0x3800);
    assert(Mode2Word(0x2e, 32, 32) == 0x3000);
    assert(Mode2Word(0x2d, 32, 32) == 0x3000);
    assert(Mode2Word(0x7f, 63, 63) == 0xbff);
    for (unsigned i = 0; i < 32; ++i) {
        vram[0x2f80 + i] = 0x2a1;
        vram[0x2fa0 + i] = 0x4028;
    }
    Mode2ReadOffsets(&o, vram, 0x2f, 0xe000, 224);
    assert(Mode2Scroll(&o, 0, 0, 0, 16) == 17u << 16);
    assert(Mode2Scroll(&o, 1, 128, 24, 16) == (128u | 57u << 16));
    // A nonzero fine scroll exposes a 32nd lookup. Only that last
    // column has a different Y. X ignores the low three table bits.
    for (unsigned i = 0; i < 32; ++i) vram[0x2f80 + i] = 0x6040 | (i & 7);
    vram[0x2fbf] = 0x4029;
    o.key = 0;
    Mode2ReadOffsets(&o, vram, 0x2f, 0, 224);
    assert(Mode2Scroll(&o, 1, 128, 24, 16) == (64u | 57u << 16));
    assert(Mode2Scroll(&o, 1, 133, 24, 16) == (69u | 57u << 16));
    assert(Mode2Scroll(&o, 0, 134, 1023, 16) == (70u | 16u << 16));
    // BG3 table coordinates wrap independently of the scrolled layer.
    Mode2ReadOffsets(&o, vram, 0x2f, 8, 224);
    assert(Mode2Scroll(&o, 1, 128, 24, 16) == (64u | 57u << 16));
    Mode2ReadOffsets(&o, vram, 0x2f, 256, 224);
    assert(Mode2Scroll(&o, 1, 128, 24, 16) == (128u | 41u << 16));

    // A tilt follows the middle column. A disabled column or a large step
    // keeps the ordinary scroll, and the steps wrap at 1,024 lines.
    for (unsigned i = 0; i < 32; ++i) vram[0x2fa0 + i] = (uint16_t)(0x4000 | ((i - 10) & 0x3ff));
    o.key = 0;
    Mode2ReadOffsets(&o, vram, 0x2f, 0, 224);
    assert(Mode2Scroll(&o, 1, 128, 232, 16) == (64u | 22u << 16));
    assert(Mode2Scroll(&o, 1, 133, 232, 16) == (69u | 22u << 16));
    assert(Mode2Scroll(&o, 0, 128, 232, 16) == (64u | 249u << 16));
    vram[0x2fa0 + 20] &= 0x3ff;
    o.key = 0;
    Mode2ReadOffsets(&o, vram, 0x2f, 0, 224);
    assert(Mode2Scroll(&o, 1, 128, 232, 16) == (64u | 249u << 16));
    vram[0x2fa0 + 20] = 0x4000 | 40;
    o.key = 0;
    Mode2ReadOffsets(&o, vram, 0x2f, 0, 224);
    assert(Mode2Scroll(&o, 1, 128, 232, 16) == (64u | 249u << 16));

    // The same offsets as an affine slope. Level and tilted columns fit at
    // every wrap. At any fine scroll a pixel lands within 2 lines of its column.
    Mode2Axis axis;
    for (int tilt = -24; tilt <= 24; ++tilt) {
        for (unsigned base = 0; base < 1024; base += 41) {
            for (int i = 0; i < 32; ++i)
                vram[0x2fa0 + i] = (uint16_t)(0x4000 | ((base + (unsigned)((i * tilt + 160 * 16) / 16 - 160)) & 0x3ff));
            assert(Mode2FitColumns(vram, 0x2f, 0, 224, &axis));
            assert(tilt ? (axis.step < 0) == (tilt < 0) : !axis.step && axis.origin == (int)base * 256 + 128);
            for (unsigned fine = 0; fine < 8; ++fine)
                for (unsigned x = 8 - fine; x < 256 - fine; ++x) {
                    const unsigned shown = (unsigned)((axis.origin + axis.step * (int)x) >> 8);
                    const int off = (int)((shown - vram[0x2fa0 + (x + fine) / 8 - 1] + 512) & 0x3ff) - 512;
                    assert(off >= -2 && off <= 2);
                }
        }
    }
    // A bend, a large step and a single stray column are not a tilt.
    for (int i = 0; i < 32; ++i) vram[0x2fa0 + i] = (uint16_t)(0x4000 | (i < 16 ? i : 31 - i));
    assert(!Mode2FitColumns(vram, 0x2f, 0, 224, &axis));
    for (int i = 0; i < 32; ++i) vram[0x2fa0 + i] = (uint16_t)(0x4000 | i * 9);
    assert(!Mode2FitColumns(vram, 0x2f, 0, 224, &axis));
    for (int i = 0; i < 32; ++i) vram[0x2fa0 + i] = (uint16_t)(0x4000 | (i + (i == 9) * 4));
    assert(!Mode2FitColumns(vram, 0x2f, 0, 224, &axis));

    // Horizontal scroll stepping down the screen, as runs of equal lines. A
    // constant scroll is exact. Waves and splits fail.
    static uint32_t scroll[192][4];
    uint8_t src[192];
    for (int lines = 16; lines <= 192; lines += 16) {
        for (int shear = -40; shear <= 40; ++shear) {
            for (unsigned base = 0; base < 1024; base += 93) {
                for (int k = 0; k < lines; ++k) {
                    scroll[k][1] = 7u << 16 | ((base + (unsigned)((k * shear + 400 * 128) / 128 - 400)) & 0x3ff);
                    src[k] = k && scroll[k][1] == scroll[src[k - 1]][1] ? src[k - 1] : (uint8_t)k;
                }
                assert(Mode2FitLines(src, (const uint32_t (*)[4])scroll, 1, lines, &axis));
                assert(shear || (!axis.step && axis.origin == (int)base * 256 + 128));
                for (int k = 0; k < lines; ++k) {
                    const unsigned shown = (unsigned)((axis.origin + axis.step * k) >> 8);
                    const int off = (int)((shown - scroll[src[k]][1] + 512) & 0x3ff) - 512;
                    assert(off >= -1 && off <= 1);
                }
            }
        }
    }
    for (int k = 0; k < 192; ++k) { src[k] = (uint8_t)k; scroll[k][1] = (unsigned)(k / 8 % 8); }
    assert(!Mode2FitLines(src, (const uint32_t (*)[4])scroll, 1, 192, &axis));
    for (int k = 0; k < 192; ++k) scroll[k][1] = k < 30 ? 0 : 128;
    assert(!Mode2FitLines(src, (const uint32_t (*)[4])scroll, 1, 192, &axis));

    // An inverted inner window AND a fixed outer window leaves a
    // moving hole. Check inclusive edges, empty ranges and all four
    // logic operations against a direct pixel-by-pixel calculation.
    Mode2Ranges ranges;
    assert(Mode2Window(11, 1, 0xf010af50, &ranges));
    assert(ranges.left == 16 && ranges.right == 79);
    assert(ranges.left2 == 176 && ranges.right2 == 240);
    assert(!Mode2Window(10, 3, 0x95593301, &ranges));
    for (unsigned n = 0; n < 8192; ++n) {
        const unsigned flags = 10 | (n & 5), op = (n >> 3) & 3;
        const uint32_t b = sample();
        if (!Mode2Window(flags, op, b, &ranges)) continue;
        for (unsigned i = 0; i < 256; ++i) {
            const bool w1 = (i >= (b & 255) && i <= (b >> 8 & 255)) != !!(flags & 1);
            const bool w2 = (i >= (b >> 16 & 255) && i <= (b >> 24)) != !!(flags & 4);
            const unsigned truth[4] = {14, 8, 6, 9};
            const bool expected = (truth[op] >> (2 * w1 + w2)) & 1;
            const bool hidden = (ranges.left <= i && i <= ranges.right) ||
                                (ranges.left2 <= i && i <= ranges.right2);
            assert(hidden == expected);
        }
    }
}

static void CheckTextControls(bool indexed)
{
    enum { lines = 192, fourth = 1 << 11 };
    // Alternate frames reuse old back buffers. Compare every effective row
    // to expanding from src[], including single-line runs and late splits.
    static uint32_t scroll[lines + 1][4], bg[lines + 1][2], disp[lines + 1], win[lines + 1];
    static const int8_t aliases[][2] = {{-1, -1}, {-1, 0}, {-1, 1}, {-1, 2}, {0, 1}, {0, 2}};
    uint8_t src[lines];
    for (unsigned frame = 0; frame < 6 * 1024; ++frame) {
        const int8_t *low = aliases[frame / 1024];
        const bool move = frame & 1, reconfigure = frame & 2, show = frame & 4;
        const bool window = frame & 8, bg3 = frame & 16;
        const unsigned split = frame & 32 ? 1 : lines - 1;
        for (unsigned k = 0; k < lines; ++k) {
            if (k && k != split && ((frame & 64) || ((sample() >> 28) && !(frame & 128)))) {
                src[k] = src[k - 1];
            } else {
                src[k] = (uint8_t)k;
                for (unsigned l = 0; l < 3; ++l)
                    scroll[k][l] = (move && l == frame % 3 ? k : 0) + l * 256;
                bg[k][0] = reconfigure && (frame & 256) ? k : 1234;
                bg[k][1] = reconfigure && !(frame & 256) ? k : 5678;
                disp[k] = (show ? k : 0) | (bg3 ? fourth : 0);
                win[k] = frame * lines + k;
            }
            scroll[k][3] = k;
        }
        scroll[lines][0] = bg[lines][0] = disp[lines] = win[lines] = UINT32_MAX;
        // Reference order copies each captured row, then duplicates a split
        // layer's offsets on all lines, including any BG2 alias read by BG3.
        uint32_t expected[lines][4];
        for (unsigned k = 0; k < lines; ++k) {
            for (unsigned l = 0; l < 3; ++l) expected[k][l] = scroll[src[k]][l];
            expected[k][3] = scroll[k][3];
        }
        for (unsigned n = 0; n < 2; ++n)
            if (low[n] >= 0)
                for (unsigned k = 0; k < lines; ++k) expected[k][2 + n] = expected[k][low[n]];
        uint8_t runs[lines+1];
        unsigned count = 0;
        for (unsigned k = 0; k < lines; ++k)
            if (src[k] == k) runs[count++] = k;
        runs[count] = lines;
        TextRaster flags = StageTextControls(src, indexed ? runs : NULL, lines, scroll, bg, disp, window ? win : NULL,
                                             fourth, low);
        const bool moving = move && (frame % 3 != 2 || low[0] < 0);
        assert(flags.scroll == (moving || (bg3 && low[1] < 0)));
        assert(flags.bgcnt == reconfigure && flags.dispcnt == show);
        for (unsigned k = 0; k < lines; ++k) {
            const unsigned s = src[k];
            const size_t count = low[1] >= 0 || bg3 ? 4 : 3;
            assert(!memcmp(scroll[flags.scroll ? k : 0], expected[k], count * sizeof(uint32_t)));
            if (low[1] < 0) assert(scroll[k][3] == k);
            assert(bg[flags.bgcnt ? k : 0][0] == (reconfigure && (frame & 256) ? s : 1234));
            assert(bg[flags.bgcnt ? k : 0][1] == (reconfigure && !(frame & 256) ? s : 5678));
            assert(disp[flags.dispcnt ? k : 0] == ((show ? s : 0) | (bg3 ? fourth : 0)));
            if (window) assert(win[k] == frame * lines + s);
        }
        uint32_t early[lines], full[lines];
        for (unsigned k = 0; k < lines; ++k)
            full[k] = early[k] = k == src[k] ? sample() : early[src[k]];
        EnableLayersEarly(full, lines);
        EnableRunsEarly(early, lines, runs);
        assert(!memcmp(full, early, sizeof full));
        assert(scroll[lines][0] == UINT32_MAX && bg[lines][0] == UINT32_MAX);
        assert(disp[lines] == UINT32_MAX && win[lines] == UINT32_MAX);
    }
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
    for (unsigned bpp = 2; bpp <= 8; bpp *= 2) {
        for (unsigned i = 0; i < 4096; ++i) {
            unsigned block = sample() & 255;
            // Sparse words leave some 8bpp tiles clean.
            for (unsigned b = 0; b < 4; ++b)
                dirty[(block + b) & 127] = sample() & sample() & sample();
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
        } else if (frame > 3 && !full) {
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
            // A borrowed text page has overwritten displayed data. Even
            // with clean SNES VRAM and identical staging RAM, the first
            // affine frame must flush the entire plane for DMA on commit.
            if (full) {
                assert(plans[p].count == 1);
                assert(plans[p].ranges[0].first == 0);
                assert(plans[p].ranges[0].end == kMode7PlaneBytes);
            }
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

// The display's own delay: BG bits count from the second line after they are set, OBJ from
// the next, and VBlank has held row 0 for long.
static uint32_t ShownLayers(const uint32_t *display, unsigned k)
{
    const uint32_t two = display[k < 2 ? 0 : k - 2], one = display[k < 1 ? 0 : k - 1];
    return display[k] & ((two & 0xf00u) | (one & 0x1000u));
}

static void CheckLayerStart(void)
{
    // A screen that comes out of forced blank on line 31.
    uint32_t display[192];
    for (unsigned k = 0; k < 192; ++k) display[k] = k < 31 ? 0x10000u : 0x11b00u;
    EnableLayersEarly(display, 192);
    for (unsigned k = 0; k < 192; ++k)
        assert(ShownLayers(display, k) == (k < 31 ? 0u : 0x1b00u));

    for (unsigned n = 0; n < 20000; ++n) {
        uint32_t want[24], sent[24], bits = sample() & 0x1f07u;
        for (unsigned k = 0; k < 24; ++k) {
            if (sample() % (n % 2 ? 3u : 7u) == 0) bits = sample() & 0x1f07u;
            want[k] = sent[k] = 0x10000u | bits;
        }
        EnableLayersEarly(sent, 24);
        assert(sent[0] == want[0]);
        for (unsigned k = 0; k < 24; ++k) {
            const uint32_t shown = ShownLayers(sent, k);
            assert((sent[k] & 0x100ffu) == (want[k] & 0x100ffu));
            assert(!(shown & ~want[k]));                       // nothing extra
            assert(!(ShownLayers(want, k) & ~shown));          // nothing lost
            for (uint32_t bit = 0x100u; bit <= 0x1000u; bit <<= 1) {
                // Off for four rows before it starts: complete from its first row.
                if (k < 5 || !(want[k] & bit)) continue;
                if (!((want[k - 1] | want[k - 2] | want[k - 3] | want[k - 4]) & bit)) assert(shown & bit);
            }
        }
    }
}

// Moves between two published frames (SNESDS_3D_REFRESH).
static void CheckTileCopies(void)
{
    static TileCopies c;
    uint32_t used[32] = {0x0000000fu, 0, 1};  // tiles 0 to 3 and 64
    bool added;
    assert(TileCopy(&c, used, 2, 5, &added) == 4 && added);
    assert(TileCopy(&c, used, 2, 6, &added) == 5 && added);
    assert(TileCopy(&c, used, 64, 5, &added) == 6 && added);
    assert(TileCopy(&c, used, 2, 5, &added) == 4 && !added);
    assert(TileCopy(&c, used, 2, 6, &added) == 5 && !added);
    assert(TileCopy(&c, used, 64, 5, &added) == 6 && !added);
    // No copy on a tile of the map, and an end when the copies run out.
    unsigned n = 3;
    int last = 6;
    for (unsigned tile = 0; tile < 1024; ++tile) {
        const int got = TileCopy(&c, used, tile, 7, &added);
        if (got < 0) continue;
        assert(added && got > last && !(used[got >> 5] >> (got & 31) & 1u));
        last = got;
        ++n;
    }
    assert(n == kTileCopies && c.count == kTileCopies);
    // A map that uses every tile leaves no number.
    memset(&c, 0, sizeof c);
    memset(used, 0xff, sizeof used);
    assert(TileCopy(&c, used, 2, 5, &added) == -1 && !added);
}

static void CheckGlide(void)
{
    GlideBackground g = {.on = false};
    GlidePlace p = {300 * 256, 20 * 256, 3, -5};
    GlideArrive(&g, p, true);
    assert(g.on && g.shown.x == p.x && g.shown.slope == p.slope);
    for (unsigned n = 0; n < 20000; ++n) {
        const bool scene = sample() % 8 != 0;
        const GlidePlace was = g.to, shown = g.shown;
        const int32_t dx = (int32_t)(sample() % 16001) - 8000, dy = (int32_t)(sample() % 16001) - 8000;
        // The game's scroll wraps at 512 pixels.
        p.x = (p.x + dx) & (kGlideWrap - 1);
        p.y = (p.y + dy) & (kGlideWrap - 1);
        p.shear = (int32_t)(sample() % 101) - 50;
        GlideArrive(&g, p, scene);
        assert(g.shown.x == shown.x && g.shown.y == shown.y);  // moves only with the 3D picture
        assert(g.to.x == ((was.x + dx) & (kGlideWrap - 1)) && g.to.y == ((was.y + dy) & (kGlideWrap - 1)));
        assert(g.to.x == p.x && g.to.y == p.y);
        GlideShow(&g, 0);
        if (scene) assert(g.shown.x == shown.x && g.shown.y == shown.y && g.shown.shear == shown.shear);
        GlideShow(&g, kGlideWhole);
        assert(g.shown.x == g.to.x && g.shown.y == g.to.y && g.shown.shear == p.shear);
        GlideShow(&g, (int32_t)(sample() % (kGlideWhole + 1)));
    }
    // Another place: at once, and not from where it was.
    p.x = (p.x + 100 * 256) & (kGlideWrap - 1);
    GlideArrive(&g, p, true);
    GlideShow(&g, 1);
    assert(!((g.shown.x - p.x) & (kGlideWrap - 1)));

    // Both directions cross the map seam on the shortest path.
    g = (GlideBackground){0};
    GlideArrive(&g, (GlidePlace){.x = 511 * 256, .y = 256}, true);
    GlideArrive(&g, (GlidePlace){.x = 256, .y = 511 * 256}, true);
    GlideShow(&g, kGlideWhole / 2);
    assert(!g.shown.x && !g.shown.y);
    // Repeated half-map cuts used to accumulate beyond a signed 32-bit origin.
    g = (GlideBackground){0};
    for (unsigned n = 0; n < 33000; ++n) {
        const int32_t origin = n & 1 ? kGlideWrap / 2 : 0;
        GlideArrive(&g, (GlidePlace){.x = origin}, true);
        GlideShow(&g, kGlideWhole / 2);
        assert(g.to.x == origin && g.shown.x == origin);
    }

    static GlideObj o;
    uint16_t oam[128 * 4];
    for (unsigned i = 0; i < 128; ++i) {
        oam[i * 4] = kGlideDisabled;
        oam[i * 4 + 1] = oam[i * 4 + 2] = oam[i * 4 + 3] = 0;
    }
    int x = 100, y = 80;
    oam[12] = (uint16_t)y;
    oam[13] = (uint16_t)(0x4000 | x);
    oam[14] = 0x20e1;
    GlideObjArrive(&o, oam, true);
    assert(!o.count);
    for (unsigned n = 0; n < 20000; ++n) {
        const bool scene = sample() % 8 != 0;
        const int wx = x, wy = y, sx = o.count ? o.sprite[0].shown[0] : x, sy = o.count ? o.sprite[0].shown[1] : y;
        x += (int)(sample() % 33) - 16;
        y += (int)(sample() % 33) - 16;
        if (x < -40 || x > 250) x = wx;
        if (y < -40 || y > 180) y = wy;
        oam[12] = (uint16_t)(y & 0xff);
        oam[13] = (uint16_t)(0x4000 | (x & 0x1ff));
        GlideObjArrive(&o, oam, scene);
        if (x == wx && y == wy && sx == x && sy == y) {
            assert(!o.count);
            continue;
        }
        assert(o.count == 1 && o.sprite[0].index == 3 && o.sprite[0].attr1 == 0x4000);
        assert(o.sprite[0].shown[0] == sx && o.sprite[0].shown[1] == sy);
        GlideObjShow(&o, 0);
        if (scene) assert(o.sprite[0].shown[0] == sx && o.sprite[0].shown[1] == sy);
        GlideObjShow(&o, kGlideWhole);
        assert(o.sprite[0].shown[0] == x && o.sprite[0].shown[1] == y);
        GlideObjShow(&o, (int32_t)(sample() % (kGlideWhole + 1)));
    }
    oam[14] = 0x20e2;  // other graphics: no move
    oam[13] = (uint16_t)(0x4000 | ((x + 1) & 0x1ff));
    GlideObjArrive(&o, oam, true);
    assert(!o.count);

    // Keep unfinished moves on repeated publications, then free all slots.
    memset(&o, 0, sizeof o);
    memset(oam, 0, sizeof oam);
    GlideObjArrive(&o, oam, true);
    for (unsigned i = 0; i < kGlideSprites; ++i) oam[i * 4] = 10;
    GlideObjArrive(&o, oam, true);
    assert(o.count == kGlideSprites);
    GlideObjShow(&o, kGlideWhole / 2);
    GlideObjArrive(&o, oam, false);
    assert(o.count == kGlideSprites && o.sprite[kGlideSprites - 1].shown[1] == 5);
    GlideObjShow(&o, kGlideWhole);
    const unsigned base = kGlideSprites * 4;
    oam[base + 1] = 12;
    GlideObjArrive(&o, oam, true);
    assert(o.count == 1 && o.sprite[0].index == kGlideSprites);

    // Restore positions from the last publication on exit, or the new
    // publication on replacement. Leave graphics and affine words alone.
    uint16_t live[128 * 4] = {0};
    live[base + 2] = 0x1234;
    live[base + 3] = 0x5678;
    oam[base] = kGlideDisabled;
    oam[base + 1] = 0x4004;
    GlideObjRestore(&o, live, NULL);
    assert(live[base] == 0 && live[base + 1] == 12);
    GlideObjRestore(&o, live, oam);
    assert(live[base] == kGlideDisabled && live[base + 1] == 0x4004);
    assert(live[base + 2] == 0x1234 && live[base + 3] == 0x5678);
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
    CheckTextControls(false);
    CheckTextControls(true);
    CheckMode7Fill();
    CheckTextPages();
    CheckSharedTextPages();
    CheckInactivePage();
    CheckMode2();
    CheckTileCopies();
    CheckGlide();
    CheckLayerStart();
    puts("PASS  text page ownership, 4096 planar tiles, Mode 2 offsets and windows, palette and sprite updates, map spans, 12288 tile masks, 400 Mode 7 frames, 6.4M exterior samples, 65539 affine step pairs, RAM priority transitions, 4096 text page transitions, 6144 tiled and 1024 affine scroll tables, 20000 layer start tables, 20000 steps of a gliding background and sprites");
    return 0;
}
