// Bottom-screen hardware metrics (docs/BUILDING.md, "Bottom-screen metrics"): frame rate,
// ARM9/ARM7 load and main RAM use by source, refreshed every four seconds.
// Spread each redraw over multiple frames to avoid one large VBlank delay.
// Build with SNESDS_CFLAGS=-DSNESDS_STATS=0 to leave the console to printf.
#include <nds.h>
#include <malloc.h>
#include <stddef.h>
#include <stdio.h>

#include "snesds_shared.h"
#include "snes/apu.h"
#include "snes/cart.h"
#include "snes/ppu.h"
#include "snes/snes.h"
#include "snesrecomp/game_runtime.h"

#include "stats.h"
#include "video.h"
#include "rom_shadow.h"

#if SNESDS_STATS

u32 SnesDs_Clock(void);  // main.c: bus/64 = 523656 Hz
extern Snes *g_snes;  // core/common_cpu_infra.c
extern u32 g_snesds_vblanks;  // video_hw.c / main.c (software video)

// Linker symbols (BlocksDS ds_arm9.ld): the program's sections in main RAM, ITCM and DTCM.
extern char __text_start[], __text_end[], __exidx_end[], __data_start[], __data_end[];
extern char __bss_start[], __bss_end__[], __end__[];
extern char __itcm_start[], __itcm_end[], __dtcm_start[], __sbss_end[];

enum {
    kClockHz = 523656,
    kRedrawTicks = kClockHz * 4,
    kRateSampleTicks = kClockHz,
    kStockRam = 4 << 20,           // a retail DS Lite
    kMainRam = SNESDS_STOCK_RAM ? kStockRam : (32 << 20),
    // ARM9/ARM7 shared area actually used by the audio path (snesds_shared.h): the header
    // page, the event ring and the ARM7-private region (pitch table, events, PCM, echo).
    kAudioShared = SNESDS_RING_OFFSET + SNESDS_RING_WORDS * 4u + SNESDS_ARM7_PRIVATE_SIZE,
};

static PrintConsole s_con;  // rows 0-21 of the sub-screen console; logs keep rows 22-23
static PrintConsole *s_log;

static const char *s_title;  // the game's descriptor title

#if SNESDS_M7_CAPTURE
static const char *s_status = "Ready";
static unsigned s_number;

void SnesDs_M7Status(const char *status, unsigned number)
{
    s_status = status;
    s_number = number;
    if (!s_log) return;
    consoleSelect(&s_con);
#if SNESDS_M7_CAPTURE_X
    printf("\x1b[8;0HX saves M7    %-7s #%u    ", status, number);
#else
    printf("\x1b[8;0HL+R+Sel M7    %-7s #%u    ", status, number);
#endif
    fflush(stdout);
    consoleSelect(s_log);
}
#endif

void SnesDs_StatsInit(PrintConsole *log, const char *title)
{
    s_title = title;
    // Two windows over the one console map: the panel never scrolls, and printf/stderr
    // (startup lines, warnings) scroll only inside the bottom two rows.
    s_log = log;
    s_con = *log;
    consoleSetWindow(&s_con, 0, 0, 32, 22);
    consoleSetWindow(log, 0, 22, 32, 2);
}

static struct {
    bool drawn;
    u32 clock, frames, vblanks, commits, arm7_busy, arm7_dsp;
    u32 frame_busy_sum, frame_busy_max, frame_count;
    u32 rate_clock, rate_frames, fps_min10, fps_max10;
    u32 heap_peak;
#if SNESDS_REPEAT_TILED_RASTER && SNESDS_RASTER_ROM_BYTES
    u32 rom_ticks, late_irq, late_upload;
#endif
} s;

// Bytes as "12.34M" (or "123K" below 1 MB), no floating point.
static void Size(char *out, u32 bytes)
{
    if (bytes < (1u << 20))
        sprintf(out, "%4luK", (unsigned long)((bytes + 512u) >> 10));
    else {
        const u32 centi = (u32)(((uint64_t)bytes * 100u + (1u << 19)) >> 20);
        sprintf(out, "%lu.%02luM", (unsigned long)(centi / 100u), (unsigned long)(centi % 100u));
    }
}

static u32 Percent(u32 part, u32 whole) { return whole ? (u32)((uint64_t)part * 100u / whole) : 0; }

static void Row(int row, const char *label, u32 bytes, u32 of)
{
    char b[16];
    Size(b, bytes);
    printf("\x1b[%d;0H%-11s%8s %3lu%%      ", row, label, b, (unsigned long)Percent(bytes, of));
}

// Keep one consistent sample for a pass over the panel. A full console
// redraw consumed enough of a frame to miss VBlank during action scenes.
static struct {
    u32 fps10, fps_min10, fps_max10, shown10, vblank10, avg_ms10, max_ms10;
    u32 arm9, arm7, spc, dsp;
#if SNESDS_DSP_MIX_GUARD
    u32 mixer;
#endif
    u32 used, memory[9], arena, arena_free;
    u32 rom_capacity, rom_loads, rom_peak;
#if SNESDS_REPEAT_TILED_RASTER && SNESDS_RASTER_ROM_BYTES
    u32 io_percent, late_irq, late_upload;
#endif
} s_panel;
static const uint8_t kPanelRows[] = {0,
#if SNESDS_VIDEO_M7_STEP_DMA || (SNESDS_REPEAT_TILED_RASTER && SNESDS_RASTER_ROM_BYTES)
    1,
#endif
    2, 3, 4, 5,
#if SNESDS_DSP_MIX_GUARD
    6,
#endif
    7, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21};
static unsigned s_panel_row = sizeof kPanelRows;
static bool s_hidden;

void SnesDs_StatsShow(bool shown)
{
    s_hidden = !shown;
    s_panel_row = shown && s.drawn ? 0 : sizeof kPanelRows;
}

static void DrawNextRow(void)
{
    static const char *const kMemoryLabel[] = {
        " code", " rodata", " data+bss", " heap", "  ROM+SRAM",
        "  PPU", "  APU", "  other", " audio ring",
    };
    const unsigned row = kPanelRows[s_panel_row++];
    char b[16], c[16];
    fflush(stdout);
    consoleSelect(&s_con);
    switch (row) {
    case 0:
        printf("\x1b[0;0H%-17s%s video", s_title, SNESDS_VIDEO_SW ? "software" : "hardware");
        break;
#if SNESDS_VIDEO_M7_STEP_DMA
    case 1: {
        const SnesDsVideoHwStats *v = &g_snesds_video_hw_stats;
        printf("\x1b[1;0HStep%6lu Z%4lu RAM%3lu Late%3lu",
               (unsigned long)(v->step_frames % 1000000u),
               (unsigned long)(v->zero_matrix_frames % 10000u),
               (unsigned long)(v->raster_ram % 1000u),
               (unsigned long)(v->raster_late % 1000u));
        break;
    }
#elif SNESDS_REPEAT_TILED_RASTER && SNESDS_RASTER_ROM_BYTES
    case 1:
#if SNESDS_TILED_RASTER_VRAM
        printf("\x1b[1;0HIO%3lu%% IRQ%3lu DMA%3lu Lost%3lu ",
               (unsigned long)s_panel.io_percent, (unsigned long)s_panel.late_irq,
               (unsigned long)s_panel.late_upload,
               (unsigned long)(g_snesds_video_hw_stats.raster_lost % 1000u));
#else
        printf("\x1b[1;0HROM IO %3lu%% IRQ %3lu DMA %3lu   ",
               (unsigned long)s_panel.io_percent, (unsigned long)s_panel.late_irq,
               (unsigned long)s_panel.late_upload);
#endif
        break;
#endif
    case 2:
        printf("\x1b[2;0HFPS %2lu.%lu avg  %2lu-%2lu min/max ",
               (unsigned long)(s_panel.fps10 / 10u), (unsigned long)(s_panel.fps10 % 10u),
               (unsigned long)((s_panel.fps_min10 + 5u) / 10u),
               (unsigned long)((s_panel.fps_max10 + 5u) / 10u));
        break;
    case 3:
        printf("\x1b[3;0HShown %2lu.%lu fps  vblank %2lu.%lu  ",
               (unsigned long)(s_panel.shown10 / 10u), (unsigned long)(s_panel.shown10 % 10u),
               (unsigned long)(s_panel.vblank10 / 10u), (unsigned long)(s_panel.vblank10 % 10u));
        break;
    case 4:
        printf("\x1b[4;0HARM9 %3lu%%  frame %2lu.%lu/%2lu.%lums  ", (unsigned long)s_panel.arm9,
               (unsigned long)(s_panel.avg_ms10 / 10u), (unsigned long)(s_panel.avg_ms10 % 10u),
               (unsigned long)(s_panel.max_ms10 / 10u), (unsigned long)(s_panel.max_ms10 % 10u));
        break;
    case 5:
        printf("\x1b[5;0HARM7 %3lu%%  (SPC %lu%%, DSP %lu%%)    ",
               (unsigned long)s_panel.arm7, (unsigned long)s_panel.spc, (unsigned long)s_panel.dsp);
        break;
#if SNESDS_DSP_MIX_GUARD
    case 6:
        printf("\x1b[6;0HMix %3u Ch %u Peak %3u Fix %3u  ",
               (unsigned)(s_panel.mixer & 127), (unsigned)(s_panel.mixer >> 8 & 15),
               (unsigned)(s_panel.mixer >> 16 & 127), (unsigned)(s_panel.mixer >> 24));
        break;
#endif
    case 7:
        Size(b, s_panel.used);
        printf("\x1b[7;0HMain RAM %8s  %2lu%% of %uM  ", b,
               (unsigned long)Percent(s_panel.used, kMainRam), (unsigned)(kMainRam >> 20));
#if !SNESDS_STOCK_RAM
        printf("\x1b[8;0H         (%lu%% of a stock 4M)   ", (unsigned long)Percent(s_panel.used, kStockRam));
#endif
        break;
    case 18:
        Size(b, s.heap_peak);
        Size(c, s_panel.arena);
        printf("\x1b[18;0Hheap peak %s  arena %s  ", b, c);
        break;
    case 19:
        Size(b, s_panel.arena_free);
        printf("\x1b[19;0Hheap free in arena %s      ", b);
        break;
    case 20:
#if SNESDS_ROM_SHADOW || SNESDS_ROM_PAGING
        printf("\x1b[20;0H ROM %luK %lu loads, peak %lu    ", (unsigned long)(s_panel.rom_capacity >> 10),
               (unsigned long)s_panel.rom_loads, (unsigned long)s_panel.rom_peak);
#endif
        break;
    case 21:
        printf("\x1b[21;0HITCM %2luK/32K   DTCM %2luK/16K  ",
               (unsigned long)((__itcm_end - __itcm_start + 1023) >> 10),
               (unsigned long)((__sbss_end - __dtcm_start + 1023) >> 10));
        break;
    default:
        Row((int)row, kMemoryLabel[row - 9], s_panel.memory[row - 9], s_panel.used);
        break;
    }
    fflush(stdout);
    consoleSelect(s_log);
}

static void SamplePanel(u32 now)
{
    SnesDsShared *sh = (SnesDsShared *)SNESDS_SHARED_ARM9;
    // DSP and mixer fields extend beyond the first ARM7 cache line.
    DC_InvalidateRange((void *)&sh->ring_read, sizeof *sh - offsetof(SnesDsShared, ring_read));
#if SNESDS_DSP_MIX_GUARD
    s_panel.mixer = sh->mixer_status;
#endif
    const u32 arm7_busy = sh->busy_ticks, arm7_dsp = sh->dsp_ticks;
    const u32 frames = s.frame_count, vblanks = g_snesds_vblanks;
    const u32 commits = SNESDS_VIDEO_SW ? frames : g_snesds_video_hw_stats.commits;

    if (s.drawn) {
        const u32 dt = now - s.clock;
        s_panel.fps10 = (u32)((uint64_t)(frames - s.frames) * kClockHz * 10u / dt);
        s_panel.fps_min10 = s.fps_max10 ? s.fps_min10 : s_panel.fps10;
        s_panel.fps_max10 = s.fps_max10 ? s.fps_max10 : s_panel.fps10;
        s_panel.shown10 = (u32)((uint64_t)(commits - s.commits) * kClockHz * 10u / dt);
        s_panel.vblank10 = (u32)((uint64_t)(vblanks - s.vblanks) * kClockHz * 10u / dt);
        const u32 n = frames - s.frames;
        const u32 avg = n ? s.frame_busy_sum / n : 0;
        s_panel.avg_ms10 = (u32)((uint64_t)avg * 10000u / kClockHz);
        s_panel.max_ms10 = (u32)((uint64_t)s.frame_busy_max * 10000u / kClockHz);
        s_panel.arm9 = Percent(s.frame_busy_sum, dt);
        s_panel.arm7 = Percent((arm7_busy - s.arm7_busy) + (arm7_dsp - s.arm7_dsp), dt);
        s_panel.spc = Percent(arm7_busy - s.arm7_busy, dt);
        s_panel.dsp = Percent(arm7_dsp - s.arm7_dsp, dt);
    } else {
        consoleSelect(&s_con);
        consoleClear();
        consoleSelect(s_log);
#if SNESDS_M7_CAPTURE
        SnesDs_M7Status(s_status, s_number);
#endif
        s.drawn = true;
    }

    const struct mallinfo mi = mallinfo();
    const u32 code = (u32)(__text_end - __text_start);
    const u32 rodata = (u32)(__exidx_end - __text_end);
    const u32 data = (u32)(__data_end - __data_start);
    const u32 bss = (u32)(__bss_end__ - __bss_start);
    const u32 heap = (u32)mi.uordblks;
    if (heap > s.heap_peak) s.heap_peak = heap;
    s_panel.arena = (u32)mi.arena;
    s_panel.arena_free = (u32)mi.fordblks;
    u32 used = code + rodata + data + bss + heap + kAudioShared;
    u32 rom = 0, ppu = 0, apu = 0;
    if (g_snes) {
        if (g_snes->cart) rom = g_snes->cart->romSize + g_snes->cart->ramSize;
        if (g_snes->ppu) ppu = sizeof(Ppu);
        if (g_snes->apu) apu = sizeof(Apu);
    }
    u32 known = rom + ppu + apu;
#if SNESDS_STOCK_RAM
    used += SNESDS_STOCK_GAME_STACK_SIZE;
#if SNESDS_STOCK_RASTER_RESERVE
    used += SNESDS_STOCK_RASTER_SIZE;
#endif
#endif
#if SNESDS_ROM_SHADOW || SNESDS_ROM_PAGING
    const SnesDsRomShadowStats *rom_stats = &g_snesds_rom_shadow_stats;
#if SNESDS_REPEAT_TILED_RASTER && SNESDS_RASTER_ROM_BYTES
    const u32 late_irq = g_snesds_video_hw_stats.late_irq;
    const u32 late_upload = g_snesds_video_hw_stats.late_upload;
    s_panel.io_percent = Percent(rom_stats->read_ticks - s.rom_ticks, now - s.clock);
    s_panel.late_irq = late_irq - s.late_irq;
    s_panel.late_upload = late_upload - s.late_upload;
    s.rom_ticks = rom_stats->read_ticks;
    s.late_irq = late_irq;
    s.late_upload = late_upload;
#endif
    s_panel.rom_capacity = rom_stats->capacity_bytes;
    s_panel.rom_loads = rom_stats->loads;
    s_panel.rom_peak = rom_stats->worst_frame_loads;
#if SNESDS_STOCK_RAM
    used += rom_stats->capacity_bytes;
#if SNESDS_RASTER_ROM_BYTES
    used -= rom_stats->borrowed_bytes; // already in video BSS
#endif
#if SNESDS_STOCK_NATIVE_CODE_CACHE
    used += SNESDS_STOCK_CODE_CACHE_SIZE;
#endif
#else
    known += rom_stats->capacity_bytes;
#if SNESDS_RASTER_ROM_BYTES
    known -= rom_stats->borrowed_bytes; // already in video BSS
#endif
#endif
#endif
    s_panel.used = used;
    const u32 memory[] = {code, rodata, data + bss, heap, rom, ppu, apu,
                          heap > known ? heap - known : 0, kAudioShared};
    for (unsigned i = 0; i < sizeof memory / sizeof memory[0]; ++i)
        s_panel.memory[i] = memory[i];

    s.clock = now;
    s.frames = frames;
    s.vblanks = vblanks;
    s.commits = commits;
    s.arm7_busy = arm7_busy;
    s.arm7_dsp = arm7_dsp;
    s.frame_busy_sum = 0;
    s.frame_busy_max = 0;
    s.rate_clock = now;
    s.rate_frames = frames;
    s.fps_min10 = UINT32_MAX;
    s.fps_max10 = 0;
    s_panel_row = 0;
}

void SnesDs_StatsFrame(u32 busy_ticks)
{
    s.frame_busy_sum += busy_ticks;
    if (busy_ticks > s.frame_busy_max) s.frame_busy_max = busy_ticks;
    s.frame_count++;
    if (!s_log) return;

    const u32 now = SnesDs_Clock();
    const u32 dt = now - s.rate_clock;
    if (s.drawn && dt >= kRateSampleTicks) {
        const u32 fps10 = (u32)((uint64_t)(s.frame_count - s.rate_frames) * kClockHz * 10u / dt);
        if (fps10 < s.fps_min10) s.fps_min10 = fps10;
        if (fps10 > s.fps_max10) s.fps_max10 = fps10;
        s.rate_clock = now;
        s.rate_frames = s.frame_count;
    }
    if (s_panel_row == sizeof kPanelRows) {
        if (s.drawn && now - s.clock < kRedrawTicks) return;
        SamplePanel(now);
        if (s_hidden) s_panel_row = sizeof kPanelRows;
    }
    if (!s_hidden) DrawNextRow();
}

void SnesDs_StatsFinish(void)
{
    if (!s_log) return;
    if (!s.drawn) SamplePanel(SnesDs_Clock());
    while (s_panel_row < sizeof kPanelRows) DrawNextRow();
}

#elif SNESDS_M7_CAPTURE
void SnesDs_M7Status(const char *status, unsigned number)
{
    printf("M7 %s #%u\n", status, number);
}
#endif
