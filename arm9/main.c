// snes-ds host driver: bring up the SNES runtime for the game's descriptor, load the
// player's ROM from NitroFS or DLDI, run one SNES frame per DS VBlank.
#include <nds.h>
#include <filesystem.h>
#include <fat.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "snesrecomp/game/bootstrap.h"
#include "snesrecomp/game/runtime.h"
#include "snesds_shared.h"
#if SNESDS_VIDEO_SPLIT_LCD
#include "snesds_split.h"
#endif
#ifdef SNESDS_ARM7_BENCH  // test builds: hand the ARM7 an ARAM image (build/spc/aram.bin) to benchmark
__asm__(".section .rodata\n.balign 4\n.global g_snesds_bench_aram\ng_snesds_bench_aram: .incbin \"build/spc/aram.bin\"\n.text");
extern const uint8_t g_snesds_bench_aram[0x10000];
#endif
#include "snes/snes.h"
#include "snes/apu.h"
#include "rom_shadow.h"
#include "sha256.h"
#if SNESDS_ROM_SHADOW
#include "snes/rom.h"
#endif
extern Snes *g_snes;
void SnesDs_Apu7Init(bool live_ports);
void SnesDs_Apu7SetLivePorts(void);
void SnesDs_Apu7Flush(void);
void SnesDs_Apu7SetPolicy(void (*policy)(Apu *, uint8_t, uint8_t));
#ifdef SNESDS_SPC_HIST
uint8_t g_snesds_spc_ram[0x10000];
uint64_t g_spc_pc_histogram[0x10000];
#endif
#include "snesds.h"
#if SNESRECOMP_SUPERFX
#include "gsu_adapter.h"
#endif
#include "snesrecomp/platform_hooks.h"
#include "video.h"
#include "profile.h"
#include "stats.h"
#include "touch_menu.h"
#include "hw_trace.h"
#include "m7_capture.h"
#if SNESDS_HW_TRACE
#include "snes/ppu.h"
#endif

// Debug block for the headless runner (--dump/--expect): find its address with nm.
volatile struct {
    u32 magic;      // 0xA4DA0001 once the runtime is up
    u32 frames;     // SNES frames run
    u32 stage;      // last stage reached (see main)
    u32 rom_size;
    u32 exit_code;  // set by __wrap_exit/__wrap_abort
    u32 exit_caller;
    u32 idle_ticks;  // ARM9 time spent waiting for vblank (SnesDs_Clock ticks)
    u32 clock;       // SnesDs_Clock at the end of the last SNES frame
    u32 rom_addr;    // the cart's ROM copy (the runner's --romwatch pointer)
} g_snesds_debug;

// Benchmark clock: timers 0+1 cascaded at bus/64 (33513982/64 = 523656 Hz), 32 bits
// (wraps after ~2.3 h). Busy time = clock - idle_ticks; tools read both via --dump, so
// speed can be measured even when the game is capped at 60 fps.
u32 g_snesds_idle_ticks;
u32 g_snesds_vblanks;  // DS vblanks seen (video_hw.c's IRQ, or the software loop's wait)
#ifdef SNESDS_FRAMETIME
uint16_t g_snesds_frametime[16384];
#endif
static void SnesDs_ClockStart(void)
{
    TIMER_CR(0) = 0;
    TIMER_CR(1) = 0;
    TIMER_DATA(0) = 0;
    TIMER_DATA(1) = 0;
    TIMER_CR(1) = TIMER_ENABLE | TIMER_CASCADE;
    TIMER_CR(0) = TIMER_ENABLE | TIMER_DIV_64;
}
u32 SnesDs_Clock(void)
{
    u16 hi, lo;
    do {
        hi = TIMER_DATA(1);
        lo = TIMER_DATA(0);
    } while (hi != TIMER_DATA(1));
    return (u32)hi << 16 | lo;
}

// Speed cap (-DSNESDS_PACE=1, on by default with SNESDS_PRESENT_ON_CHANGE). Without a wait
// for every frame's upload, a light scene could run guest frames faster than the SNES.
// Start guest frame n no earlier than n SNES frames after the first: 357366 master clocks
// of 21.4772727 MHz each (60.0988 Hz), 8713.25 SnesDs_Clock ticks. A frame that starts late
// keeps the schedule, so uneven frames average out, but by at most SNESDS_PACE_SLACK frames:
// further behind, the schedule restarts from now and nothing runs faster to catch up.
// The wait halts the ARM9 on ARM9 timer 2 (timers 0-1: the clock, 3: test profilers).
#ifndef SNESDS_PACE
#define SNESDS_PACE SNESDS_PRESENT_ON_CHANGE
#endif
#ifndef SNESDS_PACE_SLACK
#define SNESDS_PACE_SLACK 4
#endif
#if SNESDS_PACE
// Readable with --dump: waits taken, ticks waited, schedule restarts.
volatile struct { u32 frames, waits, wait_ticks, restarts; } g_snesds_pace __attribute__((used));
static volatile bool s_pace_alarm;
bool g_snesds_pace_late;  // this guest frame started behind the schedule

static void PaceAlarm(void)
{
    TIMER_CR(2) = 0;
    s_pace_alarm = true;
}

static void SnesDs_Pace(void)
{
    enum { kFrame256 = 2230592, kSlackTicks = SNESDS_PACE_SLACK * 8714 };  // 8713.25 * 256
    static bool started;
    static u32 due, fraction;
    u32 now = SnesDs_Clock();
    if (!started) {
        started = true;
        due = now;
        irqSet(IRQ_TIMER2, PaceAlarm);
        irqEnable(IRQ_TIMER2);
    }
    int32_t ahead = (int32_t)(due - now);
    g_snesds_pace_late = ahead < 0;
    if (ahead > 0) {
        // Never more than one frame ahead: due moves one frame per call.
        s_pace_alarm = false;
        TIMER_CR(2) = 0;
        TIMER_DATA(2) = (u16)(0x10000u - (u32)(ahead > 0xffff ? 0xffff : ahead));
        TIMER_CR(2) = TIMER_ENABLE | TIMER_IRQ_REQ | TIMER_DIV_64;
        // A stale flag only costs another check of s_pace_alarm.
        while (!s_pace_alarm) swiIntrWait(INTRWAIT_KEEP_FLAGS, IRQ_TIMER2);
        const u32 waited = SnesDs_Clock() - now;
        g_snesds_idle_ticks += waited;
        g_snesds_pace.waits++;
        g_snesds_pace.wait_ticks += waited;
    } else if (-ahead > kSlackTicks) {
        due = now - kSlackTicks;
        g_snesds_pace.restarts++;
    }
    fraction += kFrame256;
    due += fraction >> 8;
    fraction &= 255u;
    g_snesds_pace.frames++;
}
#endif

// crt0 sets the heap from the retail RAM size (it ends below 0x02400000). Move it to the
// free 8 MB in the 32 MB layout before anything allocates (see ds_arm9_32mb.mem).
extern char *fake_heap_start, *fake_heap_end;
void SnesDs_CacheRegion3(void);  // coroutine.S
__attribute__((constructor(101))) static void SnesDs_HeapInit(void)
{
#if SNESDS_STOCK_RAM
    fake_heap_end = (char *)SNESDS_STOCK_HEAP_END;
#else
    SnesDs_CacheRegion3();
    fake_heap_start = (char *)0x0C800000;
    fake_heap_end = (char *)0x0CFFF000;
#endif
}

#if SNESDS_VIDEO_SPLIT_LCD
static VoidFn s_register_dump;
static void SplitException(void)
{
    SnesDs_VideoHalt();
    s_register_dump();
}
#endif

// exit()/abort() would power the console off and lose the message. Halt instead, with the
// caller recorded for --dump and addr2line. Linked with -Wl,--wrap=exit,--wrap=abort.
__attribute__((noreturn)) static void SnesDs_Halt(u32 code, void *caller)
{
    g_snesds_debug.exit_code = code;
    g_snesds_debug.exit_caller = (u32)caller;
#if SNESDS_VIDEO_SPLIT_LCD
    // A port may already have replaced the panel with a full crash report.
    if (SnesDs_VideoHalt() && g_snesds_debug.magic) {
        SnesDs_StatsShow(true);
        SnesDs_StatsFinish();
    }
#endif
    SnesDs_MenuClose();  // the message is on the console
    fflush(stdout);
    fflush(stderr);
    printf("\nexit(%ld) from %p\n", (long)code, caller);
    while (1) swiWaitForVBlank();
}
void __wrap_exit(int code) { SnesDs_Halt((u32)code, __builtin_return_address(0)); }
void __wrap_abort(void) { SnesDs_Halt(0xABAB, __builtin_return_address(0)); }

static bool VerifyRom(FILE *file, const char *expected)
{
    if (!expected || strlen(expected) != 64) return false;
    static const char hex[] = "0123456789abcdef";
    uint8_t bytes[1024], digest[32];
    Sha256Context hash;
    sha256_init(&hash);
    size_t count;
    while ((count = fread(bytes, 1, sizeof bytes, file)) != 0)
        sha256_update(&hash, bytes, count);
    if (ferror(file) || fseek(file, 0, SEEK_SET)) return false;
    sha256_final(&hash, digest);
    for (unsigned i = 0; i < sizeof digest; ++i) {
        if (expected[2 * i] != hex[digest[i] >> 4] ||
            expected[2 * i + 1] != hex[digest[i] & 15u])
            return false;
    }
    return true;
}

bool SnesDs_ResolveLaunchPath(const char *argument, char *path, size_t capacity)
{
    if (!argument) return false;
    const char *drive;
    if (strncasecmp(argument, "fat:/", 5) == 0) {
        drive = "fat:";
        argument += 4;
    } else if (strncasecmp(argument, "sd:/", 4) == 0) {
        drive = "sd:";
        argument += 3;
    } else if (argument[0] == '/') {
        drive = isDSiMode() ? "sd:" : "fat:";
    } else {
        return false;
    }
    const char *name = strrchr(argument, '/') + 1;
    const size_t length = strlen(name);
    if (length <= 4 || strcasecmp(name + length - 4, ".nds") != 0) return false;
    const int written = snprintf(path, capacity, "%s%s", drive, argument);
    return written >= 0 && (size_t)written < capacity;
}

static FILE *OpenRom(const SnesDsGame *game, const char **path,
                     char adjacent[kSnesDsLaunchPathCapacity])
{
    const char *expected = game->external_rom_sha256;
#if SNESRECOMP_SUPERFX
    if (game->gsu) {
        const SrGsuProgram *program = game->gsu->program;
        if (!program || !program->image_sha256 ||
            (expected && strcmp(expected, program->image_sha256))) {
            printf("Super FX program mismatch\n");
            return NULL;
        }
        expected = program->image_sha256;
    }
#endif
    *path = "nitro:/rom.sfc";
    FILE *file = fopen(*path, "rb");
    if (file) {
#if SNESRECOMP_SUPERFX
        if (game->gsu && !VerifyRom(file, expected)) {
            printf("Super FX ROM mismatch\n");
            fclose(file);
            return NULL;
        }
#endif
        return file;
    }
    if (!game->external_rom) {
        printf("Missing %s\n", *path);
        return NULL;
    }

    *path = game->external_rom;
    if (!fatInit(2, false)) {
        printf("DLDI mount failed. Place the retail ROM at %s\n", *path);
        return NULL;
    }
    if (game->launch_path) {
        const char *directory_end = strrchr(game->launch_path, '/') + 1;
        const char *name = strrchr(game->external_rom, '/');
        name = name ? name + 1 : game->external_rom;
        const int length = snprintf(adjacent, kSnesDsLaunchPathCapacity, "%.*s%s",
                                    (int)(directory_end - game->launch_path), game->launch_path, name);
        if (length >= 0 && length < kSnesDsLaunchPathCapacity) {
            file = fopen(adjacent, "rb");
            if (file || errno != ENOENT) *path = adjacent;
        }
    }
    if (!file && *path == game->external_rom) file = fopen(*path, "rb");
    if (!file) {
        printf("Cannot open %s\n", *path);
        return NULL;
    }
    if (!VerifyRom(file, expected)) {
        printf("ROM mismatch. Use the matching headerless ROM at %s\n", *path);
        fclose(file);
        return NULL;
    }
    printf("Using external ROM %s\n", *path);
    return file;
}

#if !SNESDS_ROM_PAGING
static uint8_t *LoadRom(FILE *file, size_t *size)
{
    const long n = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
    uint8_t *data = n > 0 && fseek(file, 0, SEEK_SET) == 0 ? malloc((size_t)n) : NULL;
    if (data && fread(data, 1, (size_t)n, file) != (size_t)n) {
        free(data);
        data = NULL;
    }
    fclose(file);
    *size = data ? (size_t)n : 0;
    return data;
}
#endif

// RtlRunFrame's packed pad: the SNES serial order, bit 0 = B .. bit 11 = R.
static uint32_t SnesDs_ReadPad(const SnesDsGame *game)
{
    scanKeys();
    uint32_t k = keysHeld();
    SnesDs_MenuFrame();
#if SNESDS_M7_CAPTURE
    k = SnesDs_M7Keys(k, game->launch_path);
#endif
    static const struct { uint16_t ds; uint8_t snes_bit; } kMap[] = {
        {KEY_B, 0}, {KEY_Y, 1}, {KEY_SELECT, 2}, {KEY_START, 3}, {KEY_UP, 4}, {KEY_DOWN, 5},
        {KEY_LEFT, 6}, {KEY_RIGHT, 7}, {KEY_A, 8}, {KEY_X, 9}, {KEY_L, 10}, {KEY_R, 11},
    };
    uint32_t pad = 0;
    for (unsigned i = 0; i < sizeof kMap / sizeof kMap[0]; i++)
        if (k & kMap[i].ds) pad |= 1u << kMap[i].snes_bit;
    if (game->pad) pad = game->pad(pad, g_snesds_debug.frames);
#ifdef SNESDS_PAD_HOLD  // test builds: hold these pad bits from frame SNESDS_PAD_FROM (Right = 0x80)
    if (g_snesds_debug.frames >= SNESDS_PAD_FROM) pad |= SNESDS_PAD_HOLD;
#endif
#ifdef SNESDS_AUTOPLAY
    // Test builds (headless runs can't press keys): every 64 frames tap START, A, then B.
    static const uint8_t kTaps[3] = {3, 8, 0};
    const uint32_t f = g_snesds_debug.frames;
    if (f >= 1500 && (f & 63) < 4) pad |= 1u << kTaps[(f >> 6) % 3];
#endif
    return pad;
}

#ifndef SNESDS_SPC_HLE
#define SNESDS_SPC_HLE 1
#endif

int SnesDs_Run(const SnesDsGame *game)
{
#if SNESDS_CHUNK_APU_TRANSFERS
    g_sr_apu_packet_wait = game->spc_live_ports ? game->spc_packet_wait : NULL;
#endif
    if (game->spc_live_ports) SnesDs_Apu7SetLivePorts();
    else if (SNESDS_SPC_HLE && game->spc_port_write) SnesDs_Apu7SetPolicy(game->spc_port_write);
#if defined(SNESDS_DMA_FAST) && !SNESDS_DMA_FAST  // test builds: -DSNESDS_DMA_FAST=0 compares the per-byte path
    g_sr_dma_fast = false;
#endif
#ifdef SNESDS_APU_TRACE  // test builds: CPU port writes and uploads into the APU trace ring
    { extern void SnesDs_ApuTrace(unsigned kind, unsigned value); g_sr_apu_trace = SnesDs_ApuTrace; }
#endif
    videoSetModeSub(MODE_0_2D);
#if SNESDS_ARM7_PCM_BANK_D
    // C owns sub BG. Keep the console map and font in reserved blocks so
    // a log or a halt can never write over a live picture.
    vramSetBankH(VRAM_H_LCD);
    vramSetBankC(VRAM_C_SUB_BG);
    vramSetBankI(VRAM_I_SUB_SPRITE);
    PrintConsole *console = consoleInit(NULL, 0, BgType_Text4bpp, BgSize_T_256x256,
                                        22, 3, false, true);
#else
    vramSetBankH(VRAM_H_SUB_BG);
    // The touch menu takes the room above the console's font and map.
    PrintConsole *console = consoleInit(NULL, 0, BgType_Text4bpp, BgSize_T_256x256, SNESDS_TOUCH_MENU ? 4 : 15, 0,
                                        false, true);
#endif
    SnesDs_Apu7Init(game->spc_live_ports);  // before the runtime resets the APU: the ARM7 replays from here
    defaultExceptionHandler();  // red register dump on data/prefetch aborts
#if SNESDS_VIDEO_SPLIT_LCD
    s_register_dump = exceptionC;
    setExceptionHandler(SplitException);
#endif
#if SNESDS_VIDEO_SW
    SnesDs_VideoInit(game->sw_frame, game->crop_top);
#else
    SnesDs_VideoHwInit(game->crop_top);
    SnesDs_VideoHwSetSplitCrop(game->split_top, game->split_lower);
#endif
    printf("%s (%s video)\n", game->title, SNESDS_VIDEO_SW ? "software" : "hardware");
    SnesDs_StatsInit(console, game->title);  // after the banner: from here logs use the bottom 2 rows
    g_snesds_debug.stage = 1;
#if SNESDS_HW_TRACE
    SnesDs_ClockStart();
    SnesDs_HwTraceBoot(0);
    printf("L+R+SELECT saves trace\n");
#endif

    if (!nitroFSInit(NULL)) { printf("NitroFS init failed\n"); goto halt; }
#if SNESDS_HW_TRACE
    SnesDs_HwTraceBoot(1);
#endif
#ifdef SNESDS_REPLAY_CHECKPOINT
    u32 replay_checkpoint = 0;
    FILE *checkpoint = fopen("nitro:/checkpoint.bin", "rb");
    if (checkpoint) {
        if (fread(&replay_checkpoint, sizeof replay_checkpoint, 1, checkpoint) != 1)
            replay_checkpoint = 0;
        fclose(checkpoint);
    }
#endif
    const char *rom_path;
    char adjacent_rom[kSnesDsLaunchPathCapacity];
    FILE *rom_file = OpenRom(game, &rom_path, adjacent_rom);
    if (!rom_file) goto halt;
#if SNESDS_HW_TRACE
    SnesDs_HwTraceBoot(2);
#endif
#if SNESDS_ROM_PAGING
    SrRomInfo rom_info;
    if (!SnesDs_RomPagedInit(rom_file, &rom_info)) {
        printf("ROM paging init failed for %s\n", rom_path);
        goto halt;
    }
    const size_t rom_size = rom_info.payload_size;
    g_snesds_debug.rom_size = rom_size;
    g_snesds_debug.stage = 2;
    if (RtlRegisterGame(game->module) != SR_RESULT_OK ||
        !SnesInitPaged(rom_info.mapping, (int)rom_size, (int)rom_info.ram_size)) {
        printf("Paged SNES initialization failed\n");
        goto halt;
    }
#if SNESRECOMP_SUPERFX
    // SnesInitPaged gets only mapping and sizes. Resident loads set this
    // from the header in snes_loadRom.
    if (rom_info.superfx) cart_set_chip(g_snes->cart, SR_CART_CHIP_SUPERFX);
#endif
#else
    size_t rom_size = 0;
    uint8_t *rom = LoadRom(rom_file, &rom_size);
    if (!rom) { printf("Could not read %s\n", rom_path); goto halt; }
    g_snesds_debug.rom_size = rom_size;
    g_snesds_debug.stage = 2;

    if (RtlRegisterGame(game->module) != SR_RESULT_OK) {
        printf("RtlRegisterGame failed\n");
        free(rom);
        goto halt;
    }
    if (!SnesInit(rom, (int)rom_size)) {
        printf("SnesInit failed\n");
        free(rom);
        goto halt;
    }
#if SNESDS_ROM_SHADOW
    SrRomInfo rom_info;
    const bool rom_ok = sr_rom_analyze(rom, rom_size, &rom_info) == SR_ROM_OK &&
        SnesDs_RomShadowInit(rom_path, rom, rom_size, rom_info.payload_offset,
                             g_snes->cart->rom, g_snes->cart->romSize);
#endif
    free(rom);  // the cart holds its own copy (cart_load)
#if SNESDS_ROM_SHADOW
    if (!rom_ok) goto halt;
#endif
    g_snesds_debug.rom_addr = (u32)g_snes->cart->rom;
#endif
#if SNESDS_HW_TRACE
    SnesDs_HwTraceBoot(3);
#endif
#if SNESRECOMP_SUPERFX
    if (!SnesDs_GsuAttach(g_snes->cart, game->gsu)) {
        printf("Super FX setup failed\n");
        goto halt;
    }
#endif
    if (!game->boot()) goto halt;
#if SNESDS_HW_TRACE
    SnesDs_HwTraceBoot(4);
#endif
#if SNESDS_ROM_SHADOW || SNESDS_ROM_PAGING
    SnesDs_RomShadowBootEnd();
#endif
    g_snesds_debug.stage = 3;
    g_snesds_debug.magic = 0xA4DA0001;
#ifdef SNESDS_PROFILE  // test builds: the 4096 Hz sampler and its 512 KB table
    SnesDs_ProfileStart();
#endif
    { extern void SnesDs_ApuTraceStart(void); SnesDs_ApuTraceStart(); }
    printf("Runtime up, ROM %u bytes\n", (unsigned)rom_size);
#if SNESDS_HW_TRACE
    g_snesds_debug.clock = SnesDs_Clock();
#else
    SnesDs_ClockStart();
#endif
#ifdef SNESDS_ARM7_BENCH
    { SnesDsShared *sh = (SnesDsShared *)SNESDS_SHARED_ARM9;
      memcpy((void *)(SNESDS_SHARED_ARM9 + SNESDS_BENCH_OFFSET), g_snesds_bench_aram, 0x10000);
      DC_FlushAll(); sh->bench_flag = 1; DC_FlushAll(); }
#endif
    g_snes->apu->auditWritesEnabled = true;  // uploads mark ARAM bytes for the ARM7 (apu7_link.c)
#ifdef SNESDS_SPC_HIST  // test builds (with -DSNESDS_SPC_HLE=0): SPC700 PC histogram + ARAM at the stop frame
    apu_setSpcPcHistogram(g_spc_pc_histogram);
    g_snes->apu->diagnosticCountersEnabled = true;
#endif

#if SNESDS_VIDEO_SPLIT_LCD
    SnesDs_StatsShow(false);
#endif
    SnesDs_MenuOpen(game->menu);
    while (1)
    {
#if SNESDS_VIDEO_SW
        { const u32 t0 = SnesDs_Clock(); swiWaitForVBlank(); g_snesds_idle_ticks += SnesDs_Clock() - t0; g_snesds_vblanks++; }
#endif
#if SNESDS_HW_TRACE
        const u32 start = SnesDs_Clock(), idle = g_snesds_idle_ticks;
#endif
#if SNESDS_PACE
        SnesDs_Pace();
#endif
        g_snesds_debug.stage = 10;
        { extern uint32_t g_snesds_apu_trace_frame; g_snesds_apu_trace_frame = g_snesds_debug.frames; }
        RtlRunFrame(SnesDs_ReadPad(game));
        g_snesds_debug.stage = 11;
#if SNESDS_HW_TRACE
        const u32 logic_end = SnesDs_Clock();
#endif
#if SNESDS_VIDEO_SW
        (void)RtlGameDrawPpuFrame();
        SnesDs_VideoPresent();
#else
        // The scanout still runs HDMA and the game's line IRQ, but draws no pixels.
        if (game->viewport) {
            const SnesDsViewport view = game->viewport();
            SnesDs_VideoHwSetViewport(view.world_top, view.bg3_top, view.bg3_hud_rows, view.bg3_hud_top,
                                      view.bg2_fixed, game->sprite_crop);
        }
        SnesDs_VideoHwBeginScanout();
        (void)RtlGameDrawPpuFrame();
#if SNESDS_HW_TRACE
        const u32 scanout_end = SnesDs_Clock();
#endif
        SnesDs_VideoHwPrepare();  // the vblank IRQ uploads it
#endif
#if SNESDS_HW_TRACE
        const u32 prepare_end = SnesDs_Clock();
#if SNESDS_VIDEO_SW
        const u32 scanout_end = prepare_end;
#endif
#endif
        if (game->frame_end) game->frame_end();
        SnesDs_Apu7Flush();  // this frame's APU events to the ARM7
#if SNESDS_ROM_SHADOW || SNESDS_ROM_PAGING
        SnesDs_RomShadowFrameEnd();
#endif
        g_snesds_debug.stage = 12;
#if SNESDS_HW_TRACE
        SnesDs_HwTraceFrame(g_snesds_debug.frames + 1, g_snesds_vblanks,
                            PPU_mode(g_snes->ppu), logic_end - start,
                            scanout_end - logic_end, prepare_end - scanout_end,
                            SnesDs_Clock() - prepare_end, g_snesds_idle_ticks - idle);
#endif
#ifdef SNESDS_FRAMETIME  // test builds: busy SnesDs_Clock ticks per SNES frame (8728 = 1/60 s)
        {
            extern uint16_t g_snesds_frametime[16384];
            const u32 busy = (SnesDs_Clock() - g_snesds_debug.clock) - (g_snesds_idle_ticks - g_snesds_debug.idle_ticks);
            extern uint32_t g_snesds_prep_ticks;
            extern uint8_t g_snesds_prep_flags;
            if (g_snesds_debug.frames < 8192) {
                g_snesds_frametime[g_snesds_debug.frames] = busy > 0xffff ? 0xffff : (uint16_t)busy;
                g_snesds_frametime[8192 + g_snesds_debug.frames] = (uint16_t)((g_snesds_prep_ticks >> 4 > 0xff ? 0xff : g_snesds_prep_ticks >> 4) << 8 | g_snesds_prep_flags);
            }
            g_snesds_prep_ticks = 0;
            g_snesds_prep_flags = 0;
        }
#endif
        SnesDs_StatsFrame((SnesDs_Clock() - g_snesds_debug.clock) - (g_snesds_idle_ticks - g_snesds_debug.idle_ticks));
        g_snesds_debug.idle_ticks = g_snesds_idle_ticks;
        g_snesds_debug.clock = SnesDs_Clock();
        g_snesds_debug.frames++;
#if SNESDS_HW_TRACE
        const bool manual_trace = SnesDs_HwTraceSaveRequested(keysHeld());
        if (manual_trace || (SNESDS_HW_TRACE_BOOT_FRAME && g_snesds_debug.frames == SNESDS_HW_TRACE_BOOT_FRAME)) {
            SnesDs_HwTraceSave(game->launch_path, manual_trace ? "manual" : "boot-title",
                               g_snesds_debug.frames);
            g_snesds_debug.clock = SnesDs_Clock();
        }
#endif
#ifdef SNESDS_PROFILE_FROM  // test builds: profile a later window instead of boot
        if (g_snesds_debug.frames == SNESDS_PROFILE_FROM) SnesDs_ProfileStart();
#endif
#if defined(SNESDS_STOP_FRAME) || defined(SNESDS_REPLAY_CHECKPOINT)
#ifdef SNESDS_STOP_FRAME
        if (g_snesds_debug.frames == SNESDS_STOP_FRAME) {
#else
        if (g_snesds_debug.frames == replay_checkpoint) {
#endif
#ifdef SNESDS_SPC_HIST
            { extern uint8_t g_snesds_spc_ram[0x10000]; memcpy(g_snesds_spc_ram, g_snes->apu->ram, 0x10000); }
#endif
            printf("\x1b[2J"); while (1) swiWaitForVBlank();
        }
#endif
#if !SNESDS_STATS
        if ((g_snesds_debug.frames & 63) == 0)
            printf("\x1b[4;0Hframes %lu   ", (unsigned long)g_snesds_debug.frames);
#endif
    }

halt:
#if SNESDS_VIDEO_SPLIT_LCD
    SnesDs_VideoHalt();
#endif
#if SNESDS_HW_TRACE
    while (1) {
        swiWaitForVBlank();
        scanKeys();
        if (SnesDs_HwTraceSaveRequested(keysHeld()))
            SnesDs_HwTraceSave(game->launch_path, "boot-failed", g_snesds_debug.frames);
    }
#else
    while (1) swiWaitForVBlank();
#endif
}
