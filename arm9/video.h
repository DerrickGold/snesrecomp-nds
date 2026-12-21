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

#if SNESDS_3D_REFRESH && (SNESDS_VIDEO_SW || SNESDS_VIDEO_DUAL_SCREEN)
#error SNESDS_3D_REFRESH requires the single-screen hardware renderer
#endif

#if SNESRECOMP_PPU_HARDWARE_ONLY && (SNESDS_VIDEO_SW || SNESDS_VIDEO_DUAL_SCREEN || defined(SNESDS_RASTER_COMPOSITE))
#error The hardware-only PPU profile requires the hardware tile renderer
#endif

void SnesDs_VideoInit(const uint8_t *(*frame)(size_t *pitch), int crop_top);
void SnesDs_VideoPresent(void);

typedef struct {
    uint32_t frames, tiles_converted, layer_conflicts;
#if SNESDS_REPEAT_TILED_RASTER
    uint32_t late_irq, late_upload;
#if SNESDS_TILED_RASTER_VRAM
    uint32_t raster_lost;
#endif
#endif
    uint32_t mode_frames[8];
    uint8_t last_bgmode, last_main, last_sub;
    uint32_t commits, maps_converted, unsplit_layers, priority_clamps;
#if SNESDS_VIDEO_M7_STEP_DMA
    uint32_t step_frames, zero_matrix_frames, raster_ram, raster_late;
#endif
#if SNESDS_VIDEO_MODE2_TILT
    // Frames with BG2 on the affine layer, times its graphics were staged, and
    // tilts shown level because a tile is drawn in two palettes (without room for a
    // copy of it, with -DSNESDS_VIDEO_TILT_COPIES=1).
    uint32_t tilt_frames, tilt_stages, tilt_rejects;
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
// With -DSNESDS_3D_REFRESH=1 as well: the hook runs at the end of every VBlank interrupt and
// may draw a 3D picture and glFlush it, which shows with the next VBlank. scene: this VBlank
// published the frame that a queued swap (above, which then only marks the frame) was waiting
// for. Draw nowhere else. Glide, called from the hook, says how far that picture is between
// the scene before (0) and the new one (4096). The tilted background and sprites that move by
// small steps take the same part of their way, at the same VBlank as the picture.
// Pass NULL to remove the hook. Without it, queued swaps use ordinary glFlush.
// A hook that omits Glide for a refresh releases its previous offsets.
void SnesDs_VideoHwSet3dRefresh(void (*hook)(bool scene));
void SnesDs_VideoHwGlide(int part);
// With -DSNESDS_3D_TEXTURES=1 as well: bank D is 3D texture slot 0 (128 KiB, texture
// offset 0 = 0x0000 in TEXIMAGE_PARAM units of 8 bytes) and bank G texture palette slot 0
// (16 KiB, PLTT_BASE units of 16 bytes for 4/16-colour textures). The ARM7 sample cache
// keeps only bank C (128 KiB). Targets: 0 texture memory, 1 texture palettes. Offsets and
// sizes are bytes, multiples of 4. Both start zeroed.
#define SNESDS_3D_TEXTURE_MEMORY 0
#define SNESDS_3D_PALETTE_MEMORY 1
#if SNESDS_3D_TEXTURES && (SNESDS_VIDEO_SW || SNESDS_VIDEO_DUAL_SCREEN)
#error 3D textures need the single-screen hardware renderer
#endif
// Write at once, before the 3D layer is first shown (SnesDs_VideoHwSet3dLayer with
// bg1_half >= 0): for example decoding textures at boot. False afterwards or out of range.
bool SnesDs_VideoHwWrite3dMemory(int target, uint32_t offset, const void *src, uint32_t bytes);
// Afterwards: reserve staging (at most SNESDS_3D_UPLOAD_BYTES in all, default 512 bytes,
// and 16 writes) to fill now; Commit hands every staged write to the next VBlank, which copies
// them before the 3D engine starts drawing (line 215). NULL when the staging is full:
// call Pending, which reaches 0 once the VBlank has copied everything.
void *SnesDs_VideoHwStage3dUpload(int target, uint32_t offset, uint32_t bytes);
void SnesDs_VideoHwCommit3dUploads(void);
unsigned SnesDs_VideoHw3dUploadsPending(void);
typedef struct {
    uint32_t uploads, bytes;  // writes copied in VBlank
    uint32_t late;            // VBlanks entered too late to copy (kept for the next)
    uint32_t full;            // Stage calls refused
} SnesDs3dUploadStats;
extern SnesDs3dUploadStats g_snesds_3d_upload_stats;
void SnesDs_VideoHwSetViewport(int world_top, int bg3_top, int bg3_hud_rows, int bg3_hud_top,
                               bool bg2_fixed, int (*sprite_crop)(uint16_t, uint16_t));
// With -DSNESDS_PRESENT_ON_CHANGE=1 (hardware renderer only, off by default): a scanout
// whose visible result equals the frame on screen converts and publishes nothing, so the
// next frame never waits for an upload. Visible means: the captured per-line registers and
// scroll, CGRAM, the OAM snapshot and changed OBJ tiles, and VRAM changes in the tiles and
// maps of shown layers. The game asks for a present with RequestPresent for anything the
// test cannot see (its own drawing outside SNES state). Defined only with the option.
// SnesDs_Pace (main.c) keeps guest frames at or below 60.0988 per second with it.
#ifndef SNESDS_PRESENT_ON_CHANGE
#define SNESDS_PRESENT_ON_CHANGE 0
#endif
#if SNESDS_PRESENT_ON_CHANGE && (SNESDS_VIDEO_SW || SNESDS_VIDEO_DUAL_SCREEN)
#error Present on change needs the single-screen hardware renderer (video_hw.c)
#endif
// A guest frame that starts behind SnesDs_Pace's schedule while the last published frame
// still waits for its VBlank captures and publishes nothing. The next one takes up its changes.
#ifndef SNESDS_PRESENT_SKIP_LATE
#define SNESDS_PRESENT_SKIP_LATE SNESDS_PRESENT_ON_CHANGE
#endif
// While the 3D layer is shown, a frame that differs only in VRAM (a meter or a letter in a
// text layer) waits up to this many frames for the next 3D picture to carry it.
#ifndef SNESDS_PRESENT_DEFER_VRAM
#define SNESDS_PRESENT_DEFER_VRAM 0
#endif
#if SNESDS_PRESENT_ON_CHANGE
void SnesDs_VideoHwRequestPresent(void);
typedef struct {
    uint32_t presented, skipped;  // Prepare calls that published a frame / kept the last one
    // The first reason found per presented frame.
    uint32_t first, requested, swap3d, layer3d, raster, capture, cgram, obj, vram;
    uint32_t late;      // frames that ran without a capture instead of waiting for a VBlank
    uint32_t deferred;  // VRAM-only changes left for a later frame
} SnesDsPresentStats;
extern SnesDsPresentStats g_snesds_present_stats;
#endif
void SnesDs_VideoHwBeginScanout(void);  // before RtlGameDrawPpuFrame: skip pixel work
void SnesDs_VideoHwPrepare(void);  // read the SNES PPU, convert into staging + VRAM tiles
void SnesDs_VideoHwCommit(void);   // no-op: the vblank IRQ uploads prepared frames
