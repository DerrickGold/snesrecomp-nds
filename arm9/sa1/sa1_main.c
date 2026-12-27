// DS host of the SA-1 smoke build (expanded 32 MiB layout only): boots, runs the console of
// sa1_console.c frame by frame without waiting for the display, shows its picture on the top
// screen, and leaves what a headless emulator run needs in fixed places of memory.
//
// What is decided here and not in the compiler or the portable runtime:
//   - everything is in the 16 MiB of the program at 0x0D000000 or on the 8 MiB heap below it;
//   - the sound processor runs locally by default or on the paired ARM7 firmware;
//   - the stacks of the two compiled programs come from the heap, switched with the
//     coroutine switch of this layer (coroutine.S);
//   - a frame in which both processors are parked costs what the scheduler needs to skip it.
//     Nothing waits for the display, so the cycles of a frame are those of its work alone.
#include <nds.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "snesds_sa1.h"
#include "video.h"

#if SNESDS_STOCK_RAM
#error "The SA-1 smoke build needs the expanded layout: SNESDS_STOCK_RAM=0"
#endif

// The run, set in the built cartridge by tools/sa1_options.py: no rebuild for another mode.
// Found by its two magic words. volatile: the compiler must not fold the defaults.
typedef struct {
    u32 magic[2];
    u32 mode;    // SNESDS_SA1_* of snesds_sa1.h
    u32 slice;   // most clocks in one call of the scheduler
    u32 route;   // which recorded input
    u32 frames;  // stop after this many
    u32 digest;  // 1: a digest of each frame for the comparison (costs cycles: not for timing)
    u32 present; // 1: copy every picture to the screen, 0: only the last
    u32 off;     // 1: switch the machine off when the run is over, which ends a headless emulator
    u32 variants; // of the clock per block, for each processor; 0 keeps what the build chose
} SnesDsSA1Run;
__attribute__((used, section(".data.snesds_sa1_run"))) volatile SnesDsSA1Run g_snesds_sa1_run = {
    {0x53413152u, 0x554e4f50u}, 0, 1000000, 0, 600, 0, 1, 0, 0};

// The same block as main.c has, for --expect and --dump of the headless runner.
volatile struct {
    u32 magic;     // 0xA4DA0001 once the console is up
    u32 frames;    // frames run
    u32 stage;     // 1 boot, 3 running, 20 finished, 21 a processor stopped
    u32 rom_size;
    u32 exit_code; // set by __wrap_exit/__wrap_abort
    u32 exit_caller;
} g_snesds_debug;

// What a run leaves behind. Ticks are bus clocks (33.51 MHz): two ARM9 cycles each.
#if !SNESDS_SA1_PLAY
enum { kFrames = 9216 };
typedef struct {
    u32 total, picture, sound, present;
} SnesDsSA1Time;
SnesDsSA1Time g_snesds_sa1_time[kFrames];
SnesDsSA1Digest g_snesds_sa1_digest[kFrames];
#endif
volatile struct {
    u32 done, frames;
    u32 heap_used, heap_arena, main_stack_used, digest_ticks_high;
    u32 digest_ticks; // of all frames together
    u32 reserved;
    SnesDsSA1Counters counters;
} g_snesds_sa1_result;

#if SNESDS_SA1_VIDEO_HOOK
// The picture through the DS video hardware, as the other ports have it (video_hw.c): each line
// is captured from the PPU when the console comes to it, and converted at the end of the frame.
// These two are what video_hw.c takes from main.c.
u32 g_snesds_idle_ticks, g_snesds_vblanks;
u32 SnesDs_SA1Now(void);
u32 SnesDs_Clock(void) { return SnesDs_SA1Now(); }
#endif

#if SNESDS_SA1_SOUND_BACKEND
// The sound processor on the ARM7, as the other ports have it (apu7_link.c), with live ports:
// a read of a port waits until the ARM7 has run the cycles that the console has told it of.
void SnesDs_Apu7Init(bool live_ports);
void SnesDs_Apu7SetLivePorts(void);
void SnesDs_Apu7Flush(void);
#endif

extern char *fake_heap_start, *fake_heap_end;
void SnesDs_CacheRegion3(void); // coroutine.S
__attribute__((constructor(101))) static void HeapInit(void) {
    SnesDs_CacheRegion3();
    fake_heap_start = (char *)0x0C800000;
    fake_heap_end = (char *)0x0CFFF000;
}

__attribute__((noreturn)) static void Halt(u32 code, void *caller) {
    g_snesds_debug.exit_code = code;
    g_snesds_debug.exit_caller = (u32)caller;
    fflush(stdout);
    fflush(stderr);
    printf("\nexit(%ld) from %p\n", (long)code, caller);
    while (1) swiWaitForVBlank();
}
void __wrap_exit(int code) { Halt((u32)code, __builtin_return_address(0)); }
void __wrap_abort(void) { Halt(0xABAB, __builtin_return_address(0)); }

// Timers 0 and 1 as one counter of bus clocks. It wraps after 128 seconds.
u32 SnesDs_SA1Now(void) {
    u16 hi, lo;
    do {
        hi = TIMER_DATA(1);
        lo = TIMER_DATA(0);
    } while (hi != TIMER_DATA(1));
    return (u32)hi << 16 | lo;
}

#if !SNESDS_SA1_PLAY
// The headless runner counts cycles between two entries of this function (--guest-frame-pc).
__attribute__((noinline)) void SnesDs_SA1FrameMark(void) { __asm__ volatile(""); }

static const uint8_t *Picture(size_t *pitch) {
    *pitch = 256 * 4;
    return (const uint8_t *)SnesDs_SA1Picture();
}
#endif

// The main stack lies below the data of DTCM. Marked at boot from its lowest word up.
extern char __dtcm_start[], __sp_usr[];
enum { kStackMark = 0x5A };
static void MarkStack(void) {
    char *const top = (char *)__builtin_frame_address(0) - 64;
    for (char *p = __dtcm_start; p < top; ++p) *p = kStackMark;
}
static u32 StackUsed(void) {
    const char *p = __dtcm_start;
    while (p < __sp_usr && *p == kStackMark) ++p;
    return (u32)(__sp_usr - p);
}

int SnesDs_SA1Main(SnesDsSA1Game *game) {
    MarkStack();
    videoSetModeSub(MODE_0_2D);
    vramSetBankH(VRAM_H_SUB_BG);
    consoleInit(NULL, 0, BgType_Text4bpp, BgSize_T_256x256, 15, 0, false, true);
    defaultExceptionHandler();
#if SNESDS_SA1_VIDEO_HOOK
    SnesDs_VideoHwInit(16);
#else
    SnesDs_VideoInit(Picture, 16);
#endif
    const SnesDsSA1Run run = g_snesds_sa1_run;
#if SNESDS_SA1_PLAY
    if (run.digest || (run.mode & SNESDS_SA1_OBSERVE)) {
        printf("Verification needs a smoke build.\n");
        exit(1);
    }
    printf("%s\n", game->title);
#else
    printf("%s\nmode %lu slice %lu route %lu\nframes %lu digest %lu\n", game->title, (unsigned long)run.mode, (unsigned long)run.slice,
           (unsigned long)run.route, (unsigned long)run.frames, (unsigned long)run.digest);
#endif
    g_snesds_debug.stage = 1;
    g_snesds_debug.rom_size = game->rom_bytes;
    TIMER_CR(0) = 0, TIMER_CR(1) = 0;
    TIMER_DATA(0) = 0, TIMER_DATA(1) = 0;
    TIMER_CR(1) = TIMER_ENABLE | TIMER_CASCADE;
    TIMER_CR(0) = TIMER_ENABLE | TIMER_DIV_1;
    const SnesDsSA1Options options = {run.mode, run.slice, run.route};
    if (run.variants) { // the driver of compiled programs reads it where it binds a program
        char number[12];
        snprintf(number, sizeof number, "%lu", (unsigned long)run.variants);
        setenv("VARIANTS", number, 1);
    }
#if SNESDS_SA1_SOUND_BACKEND
    SnesDs_Apu7Init(true); // before the console resets the sound processor
    SnesDs_Apu7SetLivePorts();
#endif
    bool ok = SnesDs_SA1Start(game, &options);
    g_snesds_debug.magic = 0xA4DA0001;
    g_snesds_debug.stage = 3;
#if SNESDS_SA1_PLAY
    const u32 frames = run.frames;
#else
    const u32 frames = run.frames < kFrames ? run.frames : kFrames;
#endif
    u32 n = 0;
    while (ok && n < frames) {
#if !SNESDS_SA1_PLAY
        SnesDs_SA1FrameMark();
#endif
#if SNESDS_SA1_VIDEO_HOOK
        SnesDs_VideoHwBeginScanout(); // may wait for the display to take the frame before
#endif
#if !SNESDS_SA1_PLAY
        const u32 start = SnesDs_SA1Now(), picture = g_snesds_sa1_ticks[SNESDS_SA1_T_PICTURE], sound = g_snesds_sa1_ticks[SNESDS_SA1_T_SOUND];
#endif
        ok = SnesDs_SA1Frame();
        if (!ok) break;
#if SNESDS_SA1_SOUND_BACKEND
#if !SNESDS_SA1_PLAY
        const u32 before = SnesDs_SA1Now();
#endif
        SnesDs_Apu7Flush(); // what is left of this frame goes to the ARM7
#if !SNESDS_SA1_PLAY
        g_snesds_sa1_ticks[SNESDS_SA1_T_SOUND] += SnesDs_SA1Now() - before;
#endif
#endif
#if !SNESDS_SA1_PLAY
        const u32 end = SnesDs_SA1Now();
#endif
#if SNESDS_SA1_VIDEO_HOOK
        SnesDs_VideoHwPrepare(); // the vertical blank of the DS uploads it
#else
        if (run.present) SnesDs_VideoPresent();
#endif
#if SNESDS_SA1_PLAY
        // The emulator observes this one publication after input and video.
        g_snesds_debug.frames = ++n;
#else
        const u32 shown = SnesDs_SA1Now();
        if (run.digest) {
            SnesDs_SA1Digest(&g_snesds_sa1_digest[n]);
            const u32 took = SnesDs_SA1Now() - shown, before = g_snesds_sa1_result.digest_ticks;
            g_snesds_sa1_result.digest_ticks = before + took;
            if (before + took < before) ++g_snesds_sa1_result.digest_ticks_high;
        }
        SnesDsSA1Time *t = &g_snesds_sa1_time[n];
        t->total = end - start;
        t->picture = g_snesds_sa1_ticks[SNESDS_SA1_T_PICTURE] - picture;
        t->sound = g_snesds_sa1_ticks[SNESDS_SA1_T_SOUND] - sound;
        t->present = shown - end;
        g_snesds_debug.frames = g_snesds_sa1_result.frames = ++n;
        if ((n & 15) == 0) printf("\x1b[5;0Hframe %lu   ", (unsigned long)n);
#endif
    }
#if SNESDS_SA1_PLAY
    g_snesds_sa1_result.frames = n;
#else
    SnesDs_SA1FrameMark();
#endif
#if !SNESDS_SA1_VIDEO_HOOK
    SnesDs_VideoPresent();
#endif
    SnesDsSA1Counters counters;
    SnesDs_SA1Count(&counters);
    memcpy((void *)&g_snesds_sa1_result.counters, &counters, sizeof counters);
    const struct mallinfo heap = mallinfo();
    g_snesds_sa1_result.heap_used = (u32)heap.uordblks;
    g_snesds_sa1_result.heap_arena = (u32)((char *)sbrk(0) - fake_heap_start);
    g_snesds_sa1_result.main_stack_used = StackUsed();
    g_snesds_debug.stage = ok ? 20 : 21;
    g_snesds_sa1_result.done = ok ? 1 : 2;
    printf("\x1b[7;0H%s after %lu frames\nstop %lu owner %lu pc %06lx\nstatus %lu last %06lx\nheap %lu arena %lu\n", ok ? "finished" : "STOPPED", (unsigned long)n,
           (unsigned long)counters.stop, (unsigned long)counters.fault_owner, (unsigned long)counters.fault_pc, (unsigned long)counters.fault_status,
           (unsigned long)counters.fault_address, (unsigned long)g_snesds_sa1_result.heap_used, (unsigned long)g_snesds_sa1_result.heap_arena);
    // Nothing is left to do. Two refreshes show the last picture and the text.
    swiWaitForVBlank();
    swiWaitForVBlank();
    if (run.off) systemShutDown();
    while (1) swiWaitForVBlank();
}
