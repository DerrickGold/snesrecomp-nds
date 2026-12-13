#include "hw_trace.h"

#if SNESDS_HW_TRACE
#include <fat.h>
#include <nds.h>
#include <stdio.h>
#include <string.h>

#include "snesds_shared.h"
#include "rom_shadow.h"
#include "snesds.h"
#include "snesrecomp/game/trace.h"

enum { kFrames = 256, kBlanks = 512 };

typedef struct {
    uint32_t frame, vblank, pc, mode;
    uint32_t game, scanout, prepare, finish, idle;
    uint32_t overlay_loads, overlay_ticks, rom_loads, rom_ticks;
    uint32_t audio_underruns, audio_queue, audio_stalls;
#if SNESDS_HW_TRACE_SYNC
    uint32_t sync_count, sync_ticks;
#endif
} TraceFrame;

typedef struct {
    uint32_t vblank, tick, affine_y;
    uint16_t enter, rearmed, flags, dma, upload_bytes;
#if SNESDS_HW_TRACE_SAMPLE
    uint16_t irq_ticks;
#endif
} TraceBlank;

// Separate single-writer rings. Only the IRQ writes the VBlank ring.
TraceFrame g_snesds_trace_frames[kFrames];
TraceBlank g_snesds_trace_blanks[kBlanks];
volatile uint32_t g_snesds_trace_frame_count;
volatile uint32_t g_snesds_trace_blank_count;
uint32_t g_snesds_trace_overlay_loads, g_snesds_trace_overlay_ticks, g_snesds_trace_rom_ticks;

#if SNESDS_HW_TRACE_SYNC
uint32_t g_snesds_trace_sync_count, g_snesds_trace_sync_ticks;
#endif
static volatile bool s_exporting;
static uint32_t s_boot_ticks[8], s_last_rom_loads;
static uint32_t s_last_underruns, s_last_stalls;
static unsigned s_boot_stage;
static bool s_save_held;

#if SNESDS_HW_TRACE_SAMPLE
#include <nds/arm9/cp15.h>
#if defined(SNESDS_PROFILE) || defined(SNESDS_PROFILE_FROM)
#error "Hardware sampling and the full profiler both use timer 3"
#endif

// Like profile.c, read the interrupted return address from the BIOS IRQ frame.
// Keep only the last four seconds. Neither tracing nor sampling touches the card.
enum { kSamples = 1024, kSampleHz = 251 };
extern u32 __sp_irq; // linker symbol at the upper boundary of IRQ stack memory
typedef struct { uint32_t frame, pc; } TraceSample;
static volatile TraceSample s_samples[kSamples] __attribute__((aligned(32)));
static volatile uint32_t s_sample_count;
static volatile uint16_t s_sample_raster[kSamples];
uint32_t g_snesds_trace_irq_start;

static void SampleArm9(void)
{
    if (s_exporting) return;
    const uint32_t n = s_sample_count;
    const uintptr_t saved_lr = (uintptr_t)&__sp_irq - sizeof(u32);
    const uint32_t pc = *(volatile const u32 *)saved_lr - 4;
    s_samples[n % kSamples] = (TraceSample){g_snesds_trace_frame_count + 1, pc};
#if !SNESDS_VIDEO_SW && !SNESDS_VIDEO_DUAL_SCREEN
    s_sample_raster[n % kSamples] = SnesDs_VideoHwSampleRaster();
#else
    s_sample_raster[n % kSamples] = 0xffff;
#endif
    s_sample_count = n + 1;
}

// Same 8192 volatile word reads with a 32-byte stride over either 1 or 8 KiB.
// Use the frozen ring after gameplay timing ends, without flushing any caches.
__attribute__((noinline)) static uint32_t ReadTicks(unsigned mask)
{
    const uint32_t start = SnesDs_Clock();
    for (unsigned i = 0; i < 8192; ++i)
        (void)s_samples[(i * 4) & mask].pc;
    return SnesDs_Clock() - start;
}

static void WriteSamples(FILE *file)
{
    fprintf(file, "arm9,control,icache_regions,dcache_regions,write_buffer,itcm,dtcm\n"
                  "arm9,%08x,%08x,%08x,%08x,%08x,%08x\n",
            (unsigned)CP15_GetControl(), (unsigned)CP15_GetInstructionCachable(),
            (unsigned)CP15_GetDataCachable(), (unsigned)CP15_GetDataBufferable(),
            (unsigned)CP15_GetITCM(), (unsigned)CP15_GetDTCM());
    for (unsigned i = 0; i < 8; ++i)
        fprintf(file, "mpu,%u,%08x\n", i, (unsigned)CP15_GetRegion(i));
    for (unsigned i = 0; i < 3; ++i) {
        const unsigned small = ReadTicks(127);
        const unsigned large = ReadTicks(kSamples - 1);
        fprintf(file, "read_ticks,%u,%u,%u\n", i, small, large);
    }
    const uint32_t count = s_sample_count;
    fprintf(file, "sample,frame,arm9_pc,line,mismatch\n");
    for (uint32_t i = count > kSamples ? count - kSamples : 0; i < count; ++i) {
        const TraceSample row = s_samples[i % kSamples];
        const unsigned raster = s_sample_raster[i % kSamples];
        fprintf(file, "sample,%u,%08x,%u,%u\n", (unsigned)row.frame, (unsigned)row.pc,
                raster & 255u, raster >> 8);
    }
}
#endif

void SnesDs_HwTraceBoot(unsigned stage)
{
    s_boot_ticks[stage] = SnesDs_Clock();
    s_boot_stage = stage;
#if SNESDS_HW_TRACE_SAMPLE
    if (stage == 4) timerStart(3, ClockDivider_64, TIMER_FREQ_64(kSampleHz), SampleArm9);
#endif
}

void SnesDs_HwTraceFrame(uint32_t frame, uint32_t vblank, unsigned mode,
                         uint32_t game, uint32_t scanout, uint32_t prepare,
                         uint32_t finish, uint32_t idle)
{
    extern uint32_t g_snesds_apu7_stalls;
    SnesDsShared *sh = (SnesDsShared *)SNESDS_SHARED_ARM9;
    DC_InvalidateRange((void *)&sh->ring_read, 64);
    const uint32_t underruns = sh->dsp_underruns;
    const uint32_t loads = g_snesds_rom_shadow_stats.loads;
    TraceFrame *row = &g_snesds_trace_frames[g_snesds_trace_frame_count++ % kFrames];
    *row = (TraceFrame){
        frame, vblank,
#if SNESDS_HW_TRACE_NO_PC
        0, // Leave last-PC stores eligible for dead-store elimination.
#else
        g_sr_current_guest_block,
#endif
        mode,
        game, scanout, prepare, finish, idle,
        g_snesds_trace_overlay_loads, g_snesds_trace_overlay_ticks,
        loads - s_last_rom_loads, g_snesds_trace_rom_ticks,
        underruns - s_last_underruns, sh->ring_write - sh->ring_read,
        g_snesds_apu7_stalls - s_last_stalls,
#if SNESDS_HW_TRACE_SYNC
        g_snesds_trace_sync_count, g_snesds_trace_sync_ticks,
#endif
    };
#if SNESDS_HW_TRACE_SYNC
    g_snesds_trace_sync_count = g_snesds_trace_sync_ticks = 0;
#endif
    g_snesds_trace_overlay_loads = g_snesds_trace_overlay_ticks = g_snesds_trace_rom_ticks = 0;
    s_last_rom_loads = loads;
    s_last_underruns = underruns;
    s_last_stalls = g_snesds_apu7_stalls;
}

void SnesDs_HwTraceVideo(uint32_t vblank, unsigned enter, unsigned rearmed,
                         unsigned flags, unsigned dma_before, unsigned dma_after,
                         uint32_t affine_y, unsigned upload_bytes)
{
    if (s_exporting) return;
    TraceBlank *row = &g_snesds_trace_blanks[g_snesds_trace_blank_count % kBlanks];
    *row = (TraceBlank){
        vblank, SnesDs_Clock(), affine_y, enter, rearmed, flags,
        (uint16_t)(dma_before | dma_after << 4), upload_bytes,
#if SNESDS_HW_TRACE_SAMPLE
        (uint16_t)(SnesDs_Clock() - g_snesds_trace_irq_start),
#endif
    };
    ++g_snesds_trace_blank_count;
}

bool SnesDs_HwTraceSaveRequested(uint32_t keys)
{
    const unsigned combo = KEY_L | KEY_R | KEY_SELECT;
    const bool held = (keys & combo) == combo;
    const bool pressed = held && !s_save_held;
    s_save_held = held;
    return pressed;
}

static FILE *OpenTrace(const char *launch_path, char path[kSnesDsLaunchPathCapacity])
{
    const char filename[] = "snesds-hw-trace.csv";
    // Keep storage I/O off the capture path, including on an embedded-ROM boot.
    if (!fatInit(2, false)) return NULL;
    if (launch_path) {
        const char *slash = strrchr(launch_path, '/');
        if (slash) {
            const int n = snprintf(path, kSnesDsLaunchPathCapacity, "%.*s%s",
                                   (int)(slash + 1 - launch_path), launch_path, filename);
            if (n > 0 && n < kSnesDsLaunchPathCapacity) {
                FILE *const file = fopen(path, "a");
                if (file) return file;
            }
        }
    }
    snprintf(path, kSnesDsLaunchPathCapacity, "%s:/%s", isDSiMode() ? "sd" : "fat", filename);
    return fopen(path, "a");
}

bool SnesDs_HwTraceSave(const char *launch_path, const char *reason, uint32_t frame)
{
    s_exporting = true;
    char path[kSnesDsLaunchPathCapacity];
    FILE *file = OpenTrace(launch_path, path);
    bool saved = false;
    if (file) {
        fprintf(file, "# snesds-hw-v1,%s,frame,%u,clock_hz,523656\n", reason, (unsigned)frame);
        fprintf(file, "boot,stage,tick\n");
        for (unsigned i = 0; i <= s_boot_stage; ++i)
            fprintf(file, "boot,%u,%u\n", i, (unsigned)s_boot_ticks[i]);
        fprintf(file, "frame,index,vblank,guest_pc,mode,game,scanout,prepare,finish,idle,"
                      "overlay_loads,overlay_ticks,rom_loads,rom_ticks,audio_underruns,"
                      "audio_queue_words,audio_stalls"
#if SNESDS_HW_TRACE_SYNC
                      ",spc_syncs,spc_sync_ticks"
#endif
                      "\n");
        const uint32_t frames = g_snesds_trace_frame_count;
        for (uint32_t i = frames > kFrames ? frames - kFrames : 0; i < frames; ++i) {
            const TraceFrame *row = &g_snesds_trace_frames[i % kFrames];
            fprintf(file, "frame,%u,%u,%06x,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u",
                    (unsigned)row->frame, (unsigned)row->vblank, (unsigned)row->pc,
                    (unsigned)row->mode, (unsigned)row->game, (unsigned)row->scanout,
                    (unsigned)row->prepare, (unsigned)row->finish, (unsigned)row->idle,
                    (unsigned)row->overlay_loads, (unsigned)row->overlay_ticks,
                    (unsigned)row->rom_loads, (unsigned)row->rom_ticks,
                    (unsigned)row->audio_underruns, (unsigned)row->audio_queue,
                    (unsigned)row->audio_stalls);
#if SNESDS_HW_TRACE_SYNC
            fprintf(file, ",%u,%u", (unsigned)row->sync_count, (unsigned)row->sync_ticks);
#endif
            fputc('\n', file);
        }
        fprintf(file, "video,vblank,tick,irq_line,rearm_line,flags,dma_before,dma_after,"
                      "affine_row0_y,mode7_upload_bytes"
#if SNESDS_HW_TRACE_SAMPLE
                      ",irq_ticks"
#endif
                      "\n");
        const uint32_t blanks = g_snesds_trace_blank_count;
        for (uint32_t i = blanks > kBlanks ? blanks - kBlanks : 0; i < blanks; ++i) {
            const TraceBlank *row = &g_snesds_trace_blanks[i % kBlanks];
            fprintf(file, "video,%u,%u,%u,%u,%u,%x,%x,%08x,%u",
                    (unsigned)row->vblank, (unsigned)row->tick, row->enter,
                    row->rearmed, row->flags, row->dma & 15u, row->dma >> 4,
                    (unsigned)row->affine_y, row->upload_bytes);
#if SNESDS_HW_TRACE_SAMPLE
            fprintf(file, ",%u", row->irq_ticks);
#endif
            fputc('\n', file);
        }
#if SNESDS_HW_TRACE_SAMPLE
        WriteSamples(file);
#endif
        fprintf(file, "# end\n");
        saved = !ferror(file);
        if (fclose(file) != 0) saved = false;
    }
    printf(saved ? "HW trace saved\n" : "HW trace write failed\n");
    s_exporting = false;
    return saved;
}
#endif
