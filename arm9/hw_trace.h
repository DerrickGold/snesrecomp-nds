#pragma once

#if SNESDS_HW_TRACE
#ifndef SNESDS_HW_TRACE_BOOT_FRAME
#define SNESDS_HW_TRACE_BOOT_FRAME 800
#endif
#include <stdbool.h>
#include <stdint.h>

enum {
    SNESDS_TRACE_VIDEO_PENDING = 1,
    SNESDS_TRACE_VIDEO_COMMIT = 2,
    SNESDS_TRACE_VIDEO_DEFERRED = 4,
    SNESDS_TRACE_VIDEO_MODE7 = 8,
    SNESDS_TRACE_VIDEO_RASTER_AFFINE = 16,
};

uint32_t SnesDs_Clock(void);
extern uint32_t g_snesds_trace_overlay_loads, g_snesds_trace_overlay_ticks;
extern uint32_t g_snesds_trace_rom_ticks;
#if SNESDS_HW_TRACE_SAMPLE
extern uint32_t g_snesds_trace_irq_start;
uint16_t SnesDs_VideoHwSampleRaster(void);
#endif
#if SNESDS_HW_TRACE_SYNC
extern uint32_t g_snesds_trace_sync_count, g_snesds_trace_sync_ticks;
#endif

void SnesDs_HwTraceBoot(unsigned stage);
void SnesDs_HwTraceFrame(uint32_t frame, uint32_t vblank, unsigned mode,
                         uint32_t game, uint32_t scanout, uint32_t prepare,
                         uint32_t finish, uint32_t idle);
void SnesDs_HwTraceVideo(uint32_t vblank, unsigned enter, unsigned rearmed,
                         unsigned flags, unsigned dma_before, unsigned dma_after,
                         uint32_t affine_y, unsigned upload_bytes);
bool SnesDs_HwTraceSaveRequested(uint32_t keys);
bool SnesDs_HwTraceSave(const char *launch_path, const char *reason, uint32_t frame);
#endif
