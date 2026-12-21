// Host checks of the actual tiled brightness planner and HBlank restart.
// cc -std=c11 -O2 tools/video_blank_test.c -o /tmp/snesds-blank && /tmp/snesds-blank
#include <assert.h>
#include <stdio.h>

// EnableLayersEarly must also be available without sparse uploads.
#define SNESDS_VIDEO_SPARSE_UPDATES 0
#include "../arm9/video_updates.h"

#define SNESDS_MODE7_RASTER_COPIES 2
enum { kLines = 192, kRasterRows = SNESDS_MODE7_RASTER_COPIES * kLines + 1 };
typedef struct {
    uint8_t src[kLines];
    struct { uint8_t inidisp; } regs[kLines];
    uint32_t scroll[kLines][4], bgcnt[kLines][2], dispcnt[kLines];
    uint16_t bright[kRasterRows];
    int8_t bright_ch;
    unsigned changes;
    bool use_affine, raster_scroll, raster_bgcnt;
    bool use_fixed_window, use_layer_window, use_raster_subtract;
} LineTables;
#define PPU_forcedBlank(r) ((r)->inidisp & 0x80u)
static bool s_forced_blank;
static int s_brightness;

enum { DISPLAY_BG0_ACTIVE = 1u << 8, DISP_IN_HBLANK = 2, DMA_REPEAT = 1u << 25,
       DMA_START_HBL = 2u << 27, DMA_16_BIT = 0, DMA_DST_RESET = 3u << 21 };
#define DMA_ENABLE (1u << 31)
static uint16_t REG_MASTER_BRIGHT, REG_VCOUNT, REG_DISPSTAT;
static const uint16_t *flushed, *next;
static int channel;

static void DC_FlushRange(const void *data, size_t bytes)
{
    assert(bytes == kRasterRows * sizeof(uint16_t));
    flushed = data;
}

static void dmaSetParams(int ch, const void *src, void *dst, uint32_t ctrl)
{
    assert(dst == &REG_MASTER_BRIGHT);
    assert(ctrl == (DMA_ENABLE | DMA_REPEAT | DMA_START_HBL | DMA_DST_RESET | 1u));
    channel = ch;
    next = src;
}

#include "../arm9/video_raster.inc"

// A short visible band, with different register contents during forced blank.
static void Band(LineTables *t)
{
    memset(t, 0, sizeof *t);
    t->changes = 2;
    t->raster_bgcnt = t->raster_scroll = true;
    t->regs[0].inidisp = t->regs[176].inidisp = 0x80;
    for (int k = 0; k < kLines; ++k) {
        t->src[k] = k < 8 ? 0 : k < 176 ? 8 : 176;
        if (t->src[k] != 8) continue;
        t->dispcnt[k] = DISPLAY_BG0_ACTIVE;
        t->scroll[k][0] = 23;
        t->bgcnt[k][0] = 1u << 16;
    }
    channel = -1;
    flushed = next = NULL;
}

static void CheckReplay(void)
{
    LineTables t;
    Band(&t);
    s_brightness = -5;
    PlanBlankLines(&t, NULL);
    assert(t.bright_ch == 0 && !t.raster_scroll && !t.raster_bgcnt);
    assert(t.scroll[0][0] == 23 && t.bgcnt[0][0] == 1u << 16 && flushed == t.bright);
    EnableLayersEarly(t.dispcnt, kLines);
    assert(t.dispcnt[6] == DISPLAY_BG0_ACTIVE && t.bright[6] == 0x8010);

    REG_VCOUNT = 200;
    REG_DISPSTAT = 0;
    StartBlankLines(&t);
    assert(channel == 0 && next == t.bright + 1);
    // Miss one VBlank. Both full scans and the trailing row zero must be valid.
    for (int k = 0; k < kRasterRows; ++k) {
        if (k) REG_MASTER_BRIGHT = *next++;
        int y = k % kLines;
        assert(REG_MASTER_BRIGHT == (y >= 8 && y < 176 ? 0x8005 : 0x8010));
    }
    // A delayed restart in line 7 vs the HBlank that already armed line 8.
    REG_VCOUNT = 7;
    StartBlankLines(&t);
    assert(REG_MASTER_BRIGHT == 0x8010 && next == t.bright + 8);
    REG_DISPSTAT = DISP_IN_HBLANK;
    StartBlankLines(&t);
    assert(REG_MASTER_BRIGHT == 0x8005 && next == t.bright + 9);
    REG_VCOUNT = 191;
    StartBlankLines(&t);
    assert(REG_MASTER_BRIGHT == 0x8010 && next == t.bright + 1);
}

static void CheckChannels(void)
{
    LineTables t;
    for (unsigned mask = 0; mask < 16; ++mask) {
        Band(&t);
        const bool scroll = mask & 1, priority = mask & 2;
        const unsigned effect = mask >> 2;
        t.use_fixed_window = effect == 1;
        t.use_layer_window = effect == 2;
        t.use_raster_subtract = effect == 3;
        if (scroll) {
            ++t.changes;
            for (int k = 72; k < 176; ++k) {
                t.src[k] = 72;
                t.scroll[k][0] = 42;
            }
        }
        // BG2's tile priority changes on a row with no captured register write.
        if (priority)
            for (int k = 24; k < 32; ++k) t.bgcnt[k][0] = 2u << 16;
        PlanBlankLines(&t, NULL);
        assert(t.raster_scroll == scroll && t.raster_bgcnt == priority);
        assert(t.bgcnt[24][0] == (priority ? 2u : 1u) << 16);
        REG_VCOUNT = 192;
        REG_DISPSTAT = 0;
        StartBlankLines(&t);
        const int want = !scroll ? 0 : !effect ? 1 : !priority ? 2 : -1;
        assert(t.bright_ch == want && channel == want);
        assert((flushed != NULL) == (want >= 0));
    }
}

static void CheckRuns(void)
{
    uint32_t seed = 77;
    for (int i = 0; i < 1024; ++i) {
        uint8_t runs[kLines + 1];
        LineTables a = {0};
        a.raster_scroll = (i & 1) != 0;
        a.raster_bgcnt = (i & 2) != 0;
        a.use_fixed_window = (i & 4) != 0;
        unsigned count = 0;
        for (int k = 0; k < kLines; ++k) {
            seed = seed * 1664525u + 1013904223u;
            if (!k || (seed >> 28) < (unsigned)(1 + i % 16)) {
                runs[count++] = (uint8_t)k;
                a.regs[k].inidisp = seed >> 8;
            }
            int start = a.src[k] = runs[count-1];
            a.dispcnt[k] = 0x1f00;
            a.scroll[k][0] = start;
            a.bgcnt[k][1] = start;
        }
        a.changes = count - 1;
        runs[count] = kLines;
        LineTables b = a;
        PlanBlankLines(&a, NULL);
        PlanBlankLines(&b, runs);
        assert(!memcmp(&a, &b, sizeof a));
    }
}

int main(void)
{
    CheckRuns();
    CheckReplay();
    CheckChannels();
    puts("Blank-line DMA, priority bands and two consecutive scans passed");
    return 0;
}
