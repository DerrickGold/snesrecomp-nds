// Host regression for the opt-in tiled VRAM pages and channel routing.
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { kLines = 192, SNESDS_MODE7_RASTER_COPIES = 2, kRasterRows = 385 };
typedef struct {
    uint32_t scroll[kRasterRows][4], dispcnt[kRasterRows], bgcnt[kRasterRows][2];
    int bright_ch;
    bool use_affine, raster_bgcnt, use_fixed_window, use_layer_window, use_raster_subtract;
    bool raster_scroll, raster_dispcnt;
} LineTables;
static LineTables s_tables[2];
static uint32_t BG_GFX[65536], REG_BG0CNT, REG_BG0HOFS, REG_DISPCNT;
static const uint32_t *active[4];
static void HblankStart(int ch, const uint32_t *row, uint32_t words, volatile void *reg, bool once)
{
    if (reg == &REG_BG0CNT) assert(once && words == 2);
    else if (reg == &REG_BG0HOFS) assert(ch == 1 && words == 4);
    else assert(reg == &REG_DISPCNT && ch == 2 && words == 1);
    if (!once) active[ch] = row + words;
}
#include "../arm9/video_tiled.inc"

int main(void)
{
    memset(BG_GFX, 0x5a, sizeof BG_GFX);
    for (unsigned frame = 0; frame < 512; ++frame) {
        LineTables *t = &s_tables[frame & 1u];
        t->bright_ch = -1;
        t->raster_scroll = frame % 3 != 1;
        t->raster_dispcnt = frame % 3 != 2;
        assert(LocalTextRaster(t));
        for (unsigned y = 0; y < kLines; ++y) {
            t->dispcnt[y] = (frame << 16) | y;
            for (unsigned j = 0; j < 4; ++j)
                t->scroll[y][j] = (frame << 16) | (y << 2) | j;
        }
        const TextRasterPage *front = TextPage(&s_tables[!(frame & 1u)]);
        TextRasterPage copy = *front;
        StageTextRaster(t);
        assert(!memcmp(&copy, front, sizeof copy));
        assert(BG_GFX[kTextRasterBase / 4 - 1] == 0x5a5a5a5a);
        memset(active, 0, sizeof active);
        StartTextRaster(t);
        assert(!active[0] && !active[3]);
        assert(!!active[1] == t->raster_scroll && !!active[2] == t->raster_dispcnt);
        for (unsigned i = 0; i < 2 * kLines; ++i) {
            const unsigned y = (i + 1) % kLines;
            if (active[1]) assert(!memcmp(active[1] + i * 4, t->scroll[y], 16));
            if (active[2]) assert(active[2][i] == t->dispcnt[y]);
        }
        t->bright_ch = 1;
        assert(!LocalTextRaster(t));
        t->bright_ch = -1;
        t->use_affine = true;
        assert(!LocalTextRaster(t));
        t->use_affine = false;
        t->raster_bgcnt = true;
        assert(!LocalTextRaster(t));
        t->raster_bgcnt = false;
    }
    puts("PASS  512 independent VRAM pages, scroll/display DMA and repeated scans");
}
