#include <assert.h>
#include <stdio.h>
#include "../arm9/video_split.h"

static void extend(uint32_t out[][5], unsigned count, const uint32_t source[][5])
{
    (void)out;
    (void)count;
    (void)source;
}

static void check_view(SnesDsView v)
{
    unsigned error = v.rows - 1, y = 0;
    for (unsigned k = 0; k < v.rows; ++k) {
        unsigned lines = ViewLineCount(v.rows, &error);
        assert(lines == 1 || lines == 2);
        while (lines--) {
            assert(k == y * v.rows / 192);
            ++y;
        }
    }
    assert(y == 192);
    unsigned scale = (192u << 12) / v.rows;
    for (int size = 8; size <= 64; size *= 2)
        for (int y = -size; y <= v.rows; ++y)
            for (int flip = 0; flip < 4; ++flip) {
                int left = 0, top = y + v.first;
                bool used = ViewSprite(v, &left, &top, size, flip, scale);
                assert(used == (y > -size && y < v.rows));
                if (!used) continue;
                assert(left == -size / 2 - (flip & 1));
                // The sprite centre and the background must agree to one line.
                int centre = top + size + (flip >> 1);
                int delta = centre * v.rows - (y + size / 2) * 192;
                assert(delta >= -v.rows && delta <= v.rows);
            }
    int left = -8, top = v.first;
    assert(!ViewSprite(v, &left, &top, 8, 0, scale));
}

static bool entering(unsigned slot, unsigned pos, int size, unsigned name)
{
    return slot == 1 && pos != 0 && size == 16 && name == 7;
}

int main(void)
{
    SnesDsView field = {.first = 4, .rows = 104, .top = 48, .above_count = 2, .above = entering};
    int y = 240;
    assert(ViewNativeOrigin(&field, 1, 16, &y, (unsigned)y << 8, 7) && y == -20);
    y = 224;
    assert(!ViewNativeOrigin(&field, 1, 8, &y, (unsigned)y << 8, 7));
    y = 224;
    assert(!ViewNativeOrigin(&field, 2, 16, &y, (unsigned)y << 8, 7));
    y = 196;
    assert(!ViewNativeOrigin(&field, 1, 16, &y, (unsigned)y << 8, 7));
    field.first = 116;
    y = 98;
    assert(ViewNativeOrigin(&field, 1, 16, &y, (unsigned)y << 8, 7) && y == -18);
    y = 224;
    assert(!ViewNativeOrigin(&field, 1, 16, &y, (unsigned)y << 8, 7));
    field.first = 4;
    field.lead = 12;
    field.overlay_y = 8;
    assert(ViewTextEnd(field, 0, 25) == 8);
    assert(ViewTextEnd(field, 8, 25) == 28);
    assert(ViewTextEnd(field, 28, 25) == 36);
    assert(ViewTextEnd(field, 36, 25) == 48);
    // A coalesced interval must stay on the same side of every mask
    // boundary, even if the overlay ends in the lead or below the prefix.
    SnesDsView prefix = field;
    for (unsigned lead = 0; lead <= prefix.top; ++lead) {
        prefix.lead = lead;
        for (unsigned pin = 0; pin <= prefix.top + 1; ++pin) {
            prefix.overlay_y = pin;
            for (unsigned length = 1; length <= prefix.top + 1; ++length) {
                for (unsigned start = 0; start < prefix.top;) {
                    unsigned end = ViewTextEnd(prefix, start, prefix.first + length + 1);
                    assert(end > start && end <= prefix.top);
                    for (unsigned row = start; row < end; ++row) {
                        assert((row < prefix.top - lead) == (start < prefix.top - lead));
                        if (row < prefix.top - lead)
                            assert((row >= pin && row < pin + length) ==
                                   (start >= pin && start < pin + length));
                    }
                    start = end;
                }
            }
        }
    }
    ViewTextRun cache, band = {4, 16, 17, {1, 2, 3, 4}};
    assert(!ViewSameText(&cache, &band, false));
    assert(ViewSameText(&cache, &band, true));
    band.first++;
    assert(!ViewSameText(&cache, &band, true));
    band.end++;
    assert(!ViewSameText(&cache, &band, true));
    band.mask ^= 4;
    assert(!ViewSameText(&cache, &band, true));
    for (int j = 0; j < 4; ++j) {
        band.header[j]++;
        assert(!ViewSameText(&cache, &band, true));
    }
    assert(!ViewSameText(&cache, &band, false));
    uint32_t saved[4 * 104], source[104][5] = {0};
    assert(!ViewSameTransforms(saved, source, 104, false));
    for (int row = 0; row < 104; ++row) {
        source[row][4]++;
        assert(ViewSameTransforms(saved, source, 104, true));
        for (int col = 0; col < 4; ++col) {
            source[row][col]++;
            assert(!ViewSameTransforms(saved, source, 104, true));
            assert(ViewSameTransforms(saved, source, 104, true));
        }
    }
    SnesDsViews pair = {.main = {.rows = 95}, .sub = {.first = 112, .rows = 112}};
    assert(!ValidViews(pair));
    pair.main.rows = 113;
    assert(!ValidViews(pair));
    pair.main.rows = 112;
    pair.sub.first++;
    assert(!ValidViews(pair));
    pair.sub.first--;
    pair.main.top = 80;
    assert(!ValidViews(pair));
    pair.main.extend = extend;
    assert(ValidViews(pair));
    pair.main.lead = 81;
    assert(!ValidViews(pair));
    pair.main.top++;
    assert(!ValidViews(pair));
    for (int height = 96; height <= 112; ++height) {
        SnesDsViews views = {.main = {.rows = height}, .sub = {.first = 224-height, .rows = height}};
        assert(ValidViews(views));
        check_view(views.main);
        check_view(views.sub);
    }
    // The tint may hide the exterior inside window zero. WINOUT
    // still requires BG2, including in the second scan.
    uint32_t storage[64] = {0}, affine[4] = {1, 2, 3, 4};
    for (unsigned w = 11; w <= 16; w += 5) {
        for (unsigned fill = 0; fill <= 1; ++fill) {
            uint32_t *first = storage + 32 + w - 7;
            ViewField(first, 16, affine, 123, 0x180038 | (fill << 18));
            for (unsigned frame = 0; frame < 2; ++frame) {
                uint32_t *p = first + frame * 16;
                for (int i = 0; i < 4; ++i) {
                    assert(p[i] == affine[i]);
                    assert(p[i-4] == fill * affine[i]);
                }
                assert(p[4] == 123 && p[5] == 0x00c000c0);
                assert(p[6] == (0x180038 | (fill << 18)));
                assert(storage[frame * 16 + w - 1] == 0);
                for (unsigned i = 0; i < 16; ++i) storage[32 + frame * 16 + i] = 0;
            }
        }
    }
    assert(ViewFillMasks(0x183838, 0x1c1b38) == 0x1c1838);
    assert(ViewFillMasks(0x082828, 0x0c1b2c) == 0x0c082c);
    for (unsigned q = 0; q < 4; ++q) {
        for (unsigned slot = 0; slot < 2; ++slot) {
            unsigned half = q & 1;
            for (unsigned row = 0; row < 16; ++row) {
                ViewTileSpan full = ViewTiles(row, q, slot, ~0u);
                assert(full.src == 1024 * row + half * 512);
                assert(full.dst == 1024 * row + slot * 512);
                assert(full.bytes == 512 && full.dst + full.bytes <= 16384);
                assert(!ViewTiles(row, q, slot, 0xffffu << (16 * !half)).bytes);
                ViewTileSpan dirty = ViewTiles(row, q, slot, 0x0800u << (16 * half));
                assert(dirty.src == full.src + 11 * 32 && dirty.dst == full.dst + 11 * 32);
                assert(dirty.bytes == 32);
            }
        }
    }
    puts("split LCD tests passed");
}
