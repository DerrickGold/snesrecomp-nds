#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
// Build with SNESDS_CFLAGS=-DSNESDS_VIDEO_SW=1 for the M2 software path (video.c);
// the default is the M4 hardware path (video_hw.c).
#ifndef SNESDS_VIDEO_SW
#define SNESDS_VIDEO_SW 0
#endif

#ifndef SNESDS_VIDEO_DUAL_SCREEN
#define SNESDS_VIDEO_DUAL_SCREEN 0
#endif

#if SNESRECOMP_PPU_HARDWARE_ONLY && (SNESDS_VIDEO_SW || SNESDS_VIDEO_DUAL_SCREEN || defined(SNESDS_RASTER_COMPOSITE))
#error The hardware-only PPU profile requires the hardware tile renderer
#endif

void SnesDs_VideoInit(const uint8_t *(*frame)(size_t *pitch), int crop_top);
void SnesDs_VideoPresent(void);

typedef struct {
    uint32_t frames, tiles_converted, layer_conflicts;
    uint32_t mode_frames[8];
    uint8_t last_bgmode, last_main, last_sub;
    uint32_t commits, maps_converted, unsplit_layers, priority_clamps;
#if SNESDS_VIDEO_M7_STEP_DMA
    uint32_t step_frames, zero_matrix_frames, raster_ram, raster_late;
#endif
} SnesDsVideoHwStats;
extern SnesDsVideoHwStats g_snesds_video_hw_stats;

void SnesDs_VideoHwInit(int crop_top);
// With -DSNESDS_OBJ_TABLES=2: the first SNES line of each 96-line band shown while the game
// rewrites OAM mid-screen. Both zero (the default) keeps the single crop.
void SnesDs_VideoHwSetSplitCrop(int top, int lower);
// With -DSNESDS_3D_LAYER=1: show the DS 3D engine output on DS BG0 in place of SNES BG1
// in modes 1 and 2, at the DS priority of BG1's low (0) or high (1) half; -1 turns it
// off. The game owns the 3D engine (power, geometry). Defined only with the option.
void SnesDs_VideoHwSet3dLayer(int bg1_half);
// With the option: queue a glFlush(flush_mode) for the next published frame, so the
// 3D swap and that frame's other layers reach the screen at the same VBlank. Issue a
// still queued swap at once (before sending the next scene's geometry) with Issue.
void SnesDs_VideoHwQueue3dSwap(uint32_t flush_mode);
void SnesDs_VideoHwIssue3dSwap(void);
void SnesDs_VideoHwSetViewport(int world_top, int bg3_top, int bg3_hud_rows, int bg3_hud_top,
                               bool bg2_fixed, int (*sprite_crop)(uint16_t, uint16_t));
void SnesDs_VideoHwBeginScanout(void);  // before RtlGameDrawPpuFrame: skip pixel work
void SnesDs_VideoHwPrepare(void);  // read the SNES PPU, convert into staging + VRAM tiles
void SnesDs_VideoHwCommit(void);   // no-op: the vblank IRQ uploads prepared frames
