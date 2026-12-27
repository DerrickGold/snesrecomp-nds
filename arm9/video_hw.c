#include <stddef.h>
// M4 hardware video: show the SNES PPU state with the DS main 2D engine instead of
// rendering it in software.
//
// The game's frame draw still runs its scanout (HDMA, the line IRQ handler, the game's
// own hooks), but with g_sr_ppu_scanout_line set the PPU draws nothing: each visible
// line calls ScanoutLine to record scroll and Mode 7 registers for DS hardware.
// The optional raster compositor instead draws selected Mode 1 frames into VRAM.
// Then SnesDs_VideoHwPrepare converts the rest:
//  - tiles: SNES planar 2bpp/4bpp -> DS packed pixels, only for VRAM chunks marked dirty.
//    BG1/2 normally write VRAM directly. A target with bank D free can stage
//    their 4bpp tiles there until VBlank. OBJ tiles are staged with OAM.
//    Mode 7's 8bpp tiles and map de-interleave into an affine BG.
//  - tilemaps, palettes, OAM: rebuilt into RAM staging buffers and DMA'd in vblank
//    (DC_FlushRange first: DMA reads RAM, not the data cache).
//  - per-line registers: HBlank DMA from line tables recorded during the scanout,
//    restarted every vblank. ch0/ch1: affine and scroll (affine first when active),
//    ch2: BG0-3CNT, ch3: DISPCNT. So a frame can switch SNES mode mid-screen
//    (the title: mode 7 logo over a mode 1 menu). A Mode 1 band that displays only
//    BG2 can also switch to a separate map/tile base. Other source conflicts are counted
//    in g_snesds_video_hw_stats.layer_conflicts.
//  - priorities: Mode 1 uses spare DS text backgrounds for low-priority tiles.
//    Both 4bpp layers can be split when SNES BG3 is unused.
//
// DS VRAM layout (engine A in DS mode 1: BG0-2 text, BG3 affine for SNES mode 7):
//   banks A+B = main BG 256 KB. Maps: SNES BG1..BG3 at 0/8/16 KB (screen base 0/4/8),
//     mode 7 at 24 KB (screen base 12). Tiles: BG1 4bpp at 48 KB (char base 3), BG2 4bpp
//     at 80 KB (5), BG3 2bpp as 8bpp at 112 KB (7), mode 7 8bpp at 176 KB (11).
//     A separate BG2 band uses tiles at 208 KB (13) and borrows the Mode 7 map area.
//     A changing 4bpp BG1 can borrow 176-208 KB while neither Mode 7
//     nor the fixed-colour plane needs it. Its char base changes at VBlank.
//   bank E = main OBJ, 2D mapping: SNES OBJ table 0 -> tile columns 0-15, table 1 -> 16-31.
//   bank F = BG extended palette slots 2-3: SNES BG3's 4-colour palettes, so the
//     standard BG palette is CGRAM as-is for both the 4bpp layers and mode 7.
//
// Colour math: half-add/add from the subscreen maps to DS alpha blending (SnesDs_Blend);
// the DS blends at 6 bits, so a half-add can be half a 5-bit step brighter.
// Mode 1 also supports single-interval layer windows, scanline colour windows on a spare BG
// addend, a subscreen BG3 addend, and fixed-colour subtraction on the 4bpp backgrounds. Subtraction uses alternate
// text maps in the Mode 7 map area and the upper half of the standard BG palette.
// Uniform fixed-colour adds use adjusted palettes. An opaque main BG1 can also
// take subscreen BG2 with the DS backdrop supplying the fixed-colour fallback.
// Grayscale HDMA subtraction on the 4bpp backgrounds can stream the palette
// itself through HBlank DMA, leaving BG3 in its separate extended palette.
//
// Additional features are opt-in per game, in SNESDS_CFLAGS:
//  -DSNESDS_VIDEO_MODE0=1: bands in SNES Mode 0 show up to three of its 2bpp layers on DS
//    BG0-2 as 256-colour text layers with extended palettes (a racing game's horizon over
//    a Mode 7 floor). The layers reuse the Mode 1 tile areas, so a frame shows Mode 0
//    layers only when no line shows a Mode 1, 2 or 3 layer. One DS priority per layer: BG1/BG2 in
//    front of BG3/BG4, per-tile priority ignored.
//  -DSNESDS_VIDEO_MODE2=1: the two 4bpp backgrounds share Mode 1 tile storage.
//    Uniform offsets across eligible BG3 table columns become per-line scroll. A
//    smooth vertical tilt follows the middle column and is shown level.
//  -DSNESDS_VIDEO_MODE2_TILT=1: a Mode 2 BG2 whose columns step their vertical offset
//    along a straight line shows on DS BG3 as a sheared affine layer. Its 8bpp tiles and
//    its map use the BG3 staging areas, which Mode 2 leaves free. See "Mode 2 tilt".
//  -DSNESDS_VIDEO_MODE3=1: Mode 3 BG1 becomes a 256-colour text layer whose 8bpp tiles
//    use BG3's 112 KB staging area. BG2 keeps the 4bpp path. Frames with an 8bpp BG1
//    switch off extended palettes, so its pixels index CGRAM directly, and show no BG3.
//    Both layers follow the Mode 2 priority order. Fixed-colour subtraction of white
//    becomes a full DS brightness decrease. Direct colour is not mapped.
//  -DSNESDS_OBJ_TABLES=2: a game that rewrites OAM part-way down the screen gets both tables:
//    sprites of the first above the line where the rewrite took effect, sprites of the
//    second below it, each with the OBSEL in force for it. The second table's OBJ tiles go
//    in the lower half of the DS OBJ grid when its name base differs from the first's.
//    Such a game can also ask (SnesDs_VideoHwSetSplitCrop) for two 96-line bands while it
//    does this, in place of the single 192-line crop: one band from each half of a split
//    screen, so neither half loses its edge of the picture.
//  -DSNESDS_VIDEO_M7_WINDOW=1: a fixed colour added to the Mode 7 floor inside the colour
//    window (a shape drawn by moving the window every line) becomes a DS brightness
//    increase inside WIN0/WIN1. The window edges ride the Mode 7 table as a fifth word per
//    line: WIN0H and WIN1H follow BG3's affine registers. The DS scales towards white
//    where the SNES adds, so the tint is close, not equal.
// -DSNESDS_VIDEO_M7_SPLIT_ADD=1: when a tiled header precedes an affine plane,
// keep both enabled and choose the visible layers with the windows. On eligible
// black-backdrop scenes a spare DMA channel supplies per-line fixed colours.
// -DSNESDS_VIDEO_M7_AUTO_STEP=1: back up per-line absolute origins with
// affine steps, including fields without additive blending.
// -DSNESDS_VIDEO_M7_VRAM_G=1: serve affine HBlank DMA from LCDC bank G.
// -DSNESDS_VIDEO_M7_STEP_DMA=1: use exact signed steps for eligible fields.
// -DSNESDS_VIDEO_M7_KEEP_PRIORITY=1: leave main RAM arbitration to the
// launcher instead of prioritizing ARM9 during affine scanout.
// -DSNESDS_M7_CAPTURE=1: keep a rolling display and matrix trace for hardware.
#include <nds.h>
#include <string.h>

#include "snes/ppu.h"
#include "snes/snes.h"

#include "snesrecomp/runtime_config.h"
#include "snesrecomp/platform_hooks.h"
#include "snesds_shared.h"
#include "video.h"
#include "hw_trace.h"
#if SNESDS_M7_CAPTURE && (!SNESDS_ARM7_PCM_VRAM || SNESDS_VIDEO_DUAL_SCREEN || defined(SNESDS_GPU_COMPOSITE) || defined(SNESDS_RASTER_COMPOSITE))
#error Mode 7 capture needs the stock hardware renderer and exclusive use of bank D
#endif
#ifndef SNESDS_M7_CAPTURE_AB
#define SNESDS_M7_CAPTURE_AB 0
#endif
#if SNESDS_M7_CAPTURE_AB && !SNESDS_M7_CAPTURE
#error The memory priority comparison is diagnostic only
#endif
#if SNESDS_M7_CAPTURE_AB && SNESDS_VIDEO_M7_KEEP_PRIORITY
#error The memory priority comparison needs control of main RAM priority
#endif

#if !SNESDS_VIDEO_DUAL_SCREEN

#if SNESDS_PRESENT_ON_CHANGE && (SNESDS_VIDEO_SW || defined(SNESDS_GPU_COMPOSITE) || defined(SNESDS_RASTER_COMPOSITE))
#error Present on change needs the tiled hardware renderer
#endif

#if SNESDS_ARM7_PCM_VRAM && (defined(SNESDS_GPU_COMPOSITE) || defined(SNESDS_RASTER_COMPOSITE))
#error The composite renderers use VRAM D, which stock-RAM builds give to the ARM7
#endif

// Use a second affine background and window for M7SEL tile-zero fill.
#ifndef SNESDS_SCANOUT_SPANS
#define SNESDS_SCANOUT_SPANS 0
#endif
// Reuse the source-row boundaries during preparation only. HBlank still
// consumes a complete row table including every per-line affine origin.
#ifndef SNESDS_RASTER_ROW_INDEX
#define SNESDS_RASTER_ROW_INDEX 1
#endif
#ifndef SNESDS_SPARSE_AFFINE
#define SNESDS_SPARSE_AFFINE 0
#endif
#ifndef SNESDS_VIDEO_M7_TILE0
#define SNESDS_VIDEO_M7_TILE0 0
#endif

#ifndef SNESDS_VIDEO_MODE2
#define SNESDS_VIDEO_MODE2 0
#endif
#if SNESDS_VIDEO_MODE2
#include "video_mode2.h"
#endif
#ifndef SNESDS_VIDEO_MODE2_TILT
#define SNESDS_VIDEO_MODE2_TILT 0
#endif
#if SNESDS_VIDEO_MODE2_TILT && (!SNESDS_VIDEO_MODE2 || defined(SNESDS_GPU_COMPOSITE) || defined(SNESDS_RASTER_COMPOSITE))
#error The Mode 2 tilt needs SNESDS_VIDEO_MODE2 and the tiled hardware renderer
#endif
#ifndef SNESDS_VIDEO_MODE0
#define SNESDS_VIDEO_MODE0 0
#endif
#ifndef SNESDS_VIDEO_MODE3
#define SNESDS_VIDEO_MODE3 0
#endif
#ifndef SNESDS_OBJ_TABLES
#define SNESDS_OBJ_TABLES 1
#endif
#ifndef SNESDS_VIDEO_M7_WINDOW
#define SNESDS_VIDEO_M7_WINDOW 0
#endif

#if SNESDS_VIDEO_SPLIT_LCD
#if SNESDS_OBJ_TABLES != 2 || !SNESDS_VIDEO_MODE0 || !SNESDS_VIDEO_M7_WINDOW || !SNESDS_VIDEO_M7_TILE0 || \
    !SNESDS_RASTER_ROW_INDEX || !SNESDS_VIDEO_SPARSE_UPDATES || SNESDS_VIDEO_M7_SPLIT_ADD || \
    SNESDS_PRESENT_ON_CHANGE || SNESDS_3D_LAYER || SNESDS_VIDEO_MODE2_TILT
#error Split LCDs require two OBJ tables, indexed Mode 0/7 video, absolute origins, windows and tile-zero fill
#endif
#include "video_split.h"
#include "stats.h"
#include "rom_shadow.h"
static uint8_t s_system_panel;
static void RestoreSubConsole(void);
static SnesDsViews s_views;
static bool s_capture_views;
typedef struct {
    uint32_t bg01, bg23, layout, affine_key;
    uint16_t blend, level;
    int8_t brightness;
    uint8_t words, runs;
    ViewTextRun text[kViewTextRuns];
} LcdRaster;
#endif

extern Snes *g_snes;

static SNESRECOMP_HOT_DISPATCH_BSS uint32_t s_line_gen, s_capture_gen, s_cgram_gen;
static inline uint32_t LineRegisterGeneration(void)
{
#ifdef SNESRECOMP_HAS_PPU_LINE_GENERATION
    return sr_ppu_line_register_generation();
#else
    return g_sr_ppu_reg_gen;
#endif
}
static inline uint32_t CaptureGeneration(void)
{
#ifdef SNESRECOMP_HAS_PPU_LINE_GENERATION
    return sr_ppu_line_generation();
#else
    return g_sr_ppu_reg_gen + g_sr_ppu_window_gen;
#endif
}
static bool s_cgram_valid;
static uint16_t s_subscreen_fallback, s_subtract_color;
static uint16_t s_bg2_backdrop;  // bit 15 marks an active backdrop override
static uint32_t s_fixed_add;    // 15-bit addend and CGADSUB targets in the upper half
SnesDsVideoHwStats g_snesds_video_hw_stats;

#ifndef SNESDS_MODE7_RASTER_COPIES
#define SNESDS_MODE7_RASTER_COPIES 2
#endif

#ifndef SNESDS_VIDEO_SPARSE_UPDATES
#define SNESDS_VIDEO_SPARSE_UPDATES 0
#endif
#ifdef SNESDS_FULL_SYNC
#undef SNESDS_VIDEO_SPARSE_UPDATES
#define SNESDS_VIDEO_SPARSE_UPDATES 0
#endif

#if SNESDS_RASTER_ROM_BYTES
#if !SNESDS_ROM_PAGING || SNESDS_VIDEO_SPLIT_LCD || SNESDS_VIDEO_M7_TILE0 || SNESDS_VIDEO_M7_STEP_DMA || SNESDS_STOCK_RASTER_RESERVE
#error Raster lending needs paged ROM and exclusive palette scratch
#endif
#include "rom_shadow.h"
#endif
#ifndef SNESDS_REPEAT_TILED_RASTER
#define SNESDS_REPEAT_TILED_RASTER 0
#endif
#if SNESDS_REPEAT_TILED_RASTER && (SNESDS_MODE7_RASTER_COPIES < 2 || SNESDS_VIDEO_SPLIT_LCD || defined(SNESDS_RASTER_COMPOSITE))
#error Tiled replay needs two raster copies and a single tiled output
#endif
#include "video_updates.h"
#if SNESDS_VIDEO_M7_TILE0
#include "video_m7_fill.h"
#endif

#ifndef SNESDS_VIDEO_M7_SPLIT_ADD
#define SNESDS_VIDEO_M7_SPLIT_ADD 0
#endif
#if SNESDS_VIDEO_M7_SPLIT_ADD && (!SNESDS_VIDEO_M7_WINDOW || SNESDS_VIDEO_M7_TILE0 || !SNESDS_SPARSE_AFFINE || !SNESDS_RASTER_ROW_INDEX)
#error Split addition needs Mode 7 windows, sparse affine controls and indexed rows without tile-zero fill
#endif
#ifndef SNESDS_VIDEO_M7_AUTO_STEP
#define SNESDS_VIDEO_M7_AUTO_STEP 0
#endif
#if SNESDS_VIDEO_M7_AUTO_STEP && !SNESDS_VIDEO_M7_SPLIT_ADD
#error Mode 7 automatic stepping requires split addition
#endif
#ifndef SNESDS_VIDEO_M7_VRAM_G
#define SNESDS_VIDEO_M7_VRAM_G 0
#endif
#if SNESDS_VIDEO_M7_VRAM_G && defined(SNESDS_GPU_COMPOSITE)
#error The texture palette and Mode 7 DMA cannot both own bank G
#endif
#ifndef SNESDS_VIDEO_M7_STEP_DMA
#define SNESDS_VIDEO_M7_STEP_DMA 0
#endif
#if SNESDS_VIDEO_M7_STEP_DMA && (!SNESDS_VIDEO_M7_AUTO_STEP || !SNESDS_VIDEO_M7_VRAM_G)
#error Compact Mode 7 DMA requires automatic stepping and LCDC bank G
#endif
#ifndef SNESDS_3D_TEXTURES
#define SNESDS_3D_TEXTURES 0
#endif
// -DSNESDS_3D_REFRESH=1: the game draws the 3D layer again at every VBlank from a hook
// (SnesDs_VideoHwSet3dRefresh), for pictures between the frames it publishes.
#ifndef SNESDS_3D_REFRESH
#define SNESDS_3D_REFRESH 0
#endif
#if SNESDS_3D_REFRESH && (!SNESDS_3D_LAYER || !SNESDS_VIDEO_MODE2_TILT || SNESDS_OBJ_TABLES > 1)
#error SNESDS_3D_REFRESH needs SNESDS_3D_LAYER and SNESDS_VIDEO_MODE2_TILT, and one OAM table
#endif
#if SNESDS_3D_REFRESH
#include "video_glide.h"
static void (*s_3d_refresh)(bool scene);
#endif
// -DSNESDS_VIDEO_TILT_COPIES=1: a tilted background may draw a tile in several palettes.
#ifndef SNESDS_VIDEO_TILT_COPIES
#define SNESDS_VIDEO_TILT_COPIES SNESDS_3D_REFRESH
#endif
#if SNESDS_3D_TEXTURES && !SNESDS_3D_LAYER
#error SNESDS_3D_TEXTURES gives the game-owned 3D layer its banks: it needs SNESDS_3D_LAYER
#endif
#if SNESDS_3D_TEXTURES && (SNESDS_VIDEO_M7_VRAM_G || SNESDS_M7_CAPTURE || \
    defined(SNESDS_GPU_COMPOSITE) || defined(SNESDS_RASTER_COMPOSITE))
#error 3D textures take banks D and G, which this configuration already uses
#endif

enum {
    kBgCount = 3, kLines = 192, kRasterPaletteWords = 64,
#if SNESDS_VIDEO_SPLIT_LCD
    kCaptureRows = kSourceRows,
#else
    kCaptureRows = kLines,
#endif
    kRasterRows = SNESDS_MODE7_RASTER_COPIES * kLines + 1,
    // Leave most of VBlank for the VRAM uploads, and a few lines for the
    // register writes that publish the completed frame.
    kLastMode7UploadLine = 199, kLastRasterPublishLine = 258,
    kM7TrackWord = 0, kM7WindowWord = 4,
    kAffineWords = 4 + (SNESDS_VIDEO_M7_WINDOW || SNESDS_VIDEO_M7_TILE0) + 2 * SNESDS_VIDEO_M7_SPLIT_ADD
};
static SNESRECOMP_HOT_DISPATCH_DATA int kCropTop = 16; // 224 -> 192: the first SNES line shown
static SNESRECOMP_HOT_DISPATCH_DATA int s_bg3_crop_top = -1, s_bg3_hud_rows, s_bg3_hud_top;
static int s_default_crop_top;
static SNESRECOMP_HOT_DISPATCH_BSS bool s_bg2_fixed;
static uint8_t s_bg2_main[SR_PPU_NATIVE_HEIGHT];
static bool s_bg2_raster;
static SNESRECOMP_HOT_DISPATCH_BSS int (*s_sprite_crop)(uint16_t, uint16_t);
#if SNESDS_OBJ_TABLES > 1
// Two-band crop: the first SNES line of each 96-line band, and whether this frame uses it
// (the frame before rewrote OAM mid-screen).
enum { kBandLines = kLines / 2 };
static SNESRECOMP_HOT_DISPATCH_BSS uint8_t s_split_top, s_split_lower;
static SNESRECOMP_HOT_DISPATCH_BSS bool s_bands, s_bands_next;
#else
enum { s_bands = 0 };
#endif

// SNES Modes 2 and 3 both order two layers as OBJ3 BG1h OBJ2 BG2h OBJ1 BG1l OBJ0 BG2l.
static inline bool TwoLayerMode(int mode)
{
    return (SNESDS_VIDEO_MODE2 && mode == 2) || (SNESDS_VIDEO_MODE3 && mode == 3);
}

// Bits per pixel of a SNES layer converted in `mode`: BG3 is 2 bpp, Mode 3 BG1 8 bpp.
static inline int LayerBpp(int mode, int layer)
{
    if (layer == 2) return 2;
    return SNESDS_VIDEO_MODE3 && mode == 3 && layer == 0 ? 8 : 4;
}

// SNES rows above DS line k: DS line k shows SNES row k + RowOffset(k).
static inline int RowOffset(int k)
{
#if SNESDS_OBJ_TABLES > 1
#if SNESDS_VIDEO_SPLIT_LCD
    if (s_capture_views) return 0;
#endif
    if (s_bands) return k < kBandLines ? s_split_top : s_split_lower - kBandLines;
#endif
    (void)k;
    return kCropTop;
}

// The DS line that shows SNES row `row`, or -1.
static inline int DsLine(int row)
{
#if SNESDS_OBJ_TABLES > 1
#if SNESDS_VIDEO_SPLIT_LCD
    if (s_capture_views) return (unsigned)row < kCaptureRows ? row : -1;
#endif
    if (s_bands) {
        if (row >= s_split_top && row < s_split_top + kBandLines) return row - s_split_top;
        if (row >= s_split_lower && row < s_split_lower + kBandLines) return row - s_split_lower + kBandLines;
        return -1;
    }
#endif
    const int k = row - kCropTop;
    return k >= 0 && k < kLines ? k : -1;
}

#include "video_plane.h"

// A line shows a layer converted from another line only at the same depth.
static inline bool SameLayerDepth(int mode, const FrameRegs *src, int layer)
{
    return !SNESDS_VIDEO_MODE3 || (src && LayerBpp(mode, layer) == LayerBpp(PPU_mode(src), layer));
}

// Entry k is loaded for DS line k. The trailing copies let Mode 7 keep
// displaying the same frame if VBlank cannot restart HBlank DMA.
typedef struct {
    uint32_t scroll[kRasterRows][4];  // BG0HOFS|BG0VOFS<<16 .. BG3
    // Keep BG3 capture compact even when the exterior fill is enabled.
    // Only frames that need BG2 expand into the spare raster palette buffer.
    uint32_t affine[kRasterRows][kAffineWords];
    union {
        uint32_t bgcnt[kRasterRows][2];  // BG0CNT|BG1CNT<<16, BG2CNT|BG3CNT<<16
#if SNESDS_VIDEO_SPLIT_LCD
        uint32_t sub_display[kRasterRows];
#endif
    };
#if SNESDS_VIDEO_SPLIT_LCD
    bool paired;
    uint8_t panel_key, system_panel;
    SnesDsPanelDraw panel;
    LcdRaster lcd[2];
#endif
    uint32_t dispcnt[kRasterRows];
#if SNESDS_VIDEO_M7_SPLIT_ADD
    uint32_t backdrop[kRasterRows];
    uint32_t split_scroll[kRasterRows];
    bool split_add;
#endif
    uint32_t window_dma[SNESDS_REPEAT_TILED_RASTER ? kRasterRows : kLines + 1]; // window coordinates, or fixed-colour palette entries 240–241
    uint16_t bright[kRasterRows];    // MASTER_BRIGHT, including a repeat for a deferred VBlank
    int8_t bright_ch;                // the HBlank DMA channel that is free for it, or -1
#if SNESDS_VIDEO_SPLIT_LCD
    FrameRegs *regs;
    const SnesDsTextEffect *effect;
    unsigned effect_key, effect_changes;
#else
    FrameRegs regs[kCaptureRows];
#endif
    uint8_t src[kCaptureRows];             // line whose regs/scroll line k repeats (k = its own)
    uint16_t changes;                // lines k > 0 with src[k] == k: 0 = uniform frame
    bool use_affine, use_fixed_window, use_raster_subtract;
#if SNESDS_VIDEO_SPARSE_UPDATES && !defined(SNESDS_RASTER_COMPOSITE)
    uint8_t text_spare;  // 0 none, 1 first background, 2 second background
#endif
    bool raster_affine, raster_bgcnt, raster_dispcnt, raster_scroll;
    bool use_m7_window;
#if SNESDS_VIDEO_M7_TILE0
    uint8_t fill_words;  // 0 for BG3 only, 9 for fixed masks, 11 for per-line masks
    bool fill_mask_dma;
    uint32_t fill_masks;
#endif
    bool window_moves, window_obj_math, use_layer_window;
    uint8_t layer_window_inside, layer_window_outside;
    uint8_t window_bg;
#if SNESDS_VIDEO_M7_STEP_DMA
    uint8_t compact; // zero for absolute DMA, first track line for split, kLines for fixed windows
#endif
    uint16_t window_color;
    uint32_t window_h;
#if SNESDS_VIDEO_MODE2_TILT
    // BG2's column offsets as a slope: its height on DS line 0 at the left
    // edge, and the DS PC value. seen: 0 = no line shows BG2, 1 = every line
    // that shows it agrees, 2 = they differ, so only a text layer can show it.
    struct { Mode2Axis columns; int32_t seen; } tilt;
    Mode2Axis tilt_lines;  // its column on DS line 0, and the DS PB value
    bool use_tilt;
#if SNESDS_3D_REFRESH
    bool use_game3d;  // Captured with this frame, independent of the next one in preparation.
#endif
#endif
} LineTables;

#if SNESDS_VIDEO_SPLIT_LCD
// Register snapshots are consumed entirely during capture and Prepare.
// Published DMA streams never read them. Only the back table owns these
// rows, even if the front display repeats while the CPU builds a frame.
static FrameRegs s_capture_regs[kCaptureRows];
#endif
static LineTables s_tables[2] __attribute__((aligned(32)));
#if SNESDS_VIDEO_M7_STEP_DMA
// Either layout contains all active HBlank streams with their repeat
// frames. A split keeps BG3 on under the header. With a changing DISPCNT
// the DS can stop stepping, so fixed-window frames retain absolute X/Y.
typedef struct {
    uint32_t matrix[kRasterRows][2], windows[kRasterRows][3];
    uint32_t backdrop[kRasterRows], scroll[kRasterRows];
} SplitRaster;
typedef struct {
    uint32_t affine[kRasterRows][4], controls[5 * kRasterRows];
} FixedRaster;
_Static_assert(sizeof(SplitRaster) <= 16384 && sizeof(FixedRaster) <= 16384,
               "Compact DMA tables must fit bank G");
#endif
// Only non-affine frames use raster palette subtraction.
typedef union {
    uint32_t palette[kLines + 1][kRasterPaletteWords];
#if SNESDS_VIDEO_SPLIT_LCD
    uint32_t lcd[2][kRasterRows * 16];
    _Static_assert(2 * kRasterRows * 16 <= (kLines + 1) * kRasterPaletteWords,
                   "split LCD streams must fit the existing raster scratch");
#endif
#if SNESDS_VIDEO_M7_TILE0
    uint32_t fill[kRasterRows * kFullFillWords];
#endif
#if SNESDS_VIDEO_M7_STEP_DMA
    SplitRaster split;
    FixedRaster fixed;
#endif
} RasterTable;
#if SNESDS_STOCK_RASTER_RESERVE
typedef RasterTable RasterPair[2] __attribute__((aligned(32)));
_Static_assert(SNESDS_STOCK_VIDEO_STAGE_ADDR + SNESDS_STOCK_VIDEO_STAGE_SIZE <= SNESDS_STOCK_ROM_CACHE_ADDR &&
               SNESDS_STOCK_ROM_CACHE_ADDR + SNESDS_STOCK_ROM_CACHE_SIZE <= SNESDS_STOCK_RASTER_ADDR &&
               SNESDS_STOCK_RASTER_ADDR + SNESDS_STOCK_RASTER_SIZE <= SNESDS_STOCK_GAME_STACK_ADDR,
               "Raster reservation overlaps the staging buffers, ROM cache or game stack");
_Static_assert(SNESDS_STOCK_RASTER_ADDR % 32u == 0 && sizeof(RasterTable) % 32u == 0 &&
               sizeof(RasterPair) <= SNESDS_STOCK_RASTER_SIZE,
               "Both raster DMA tables must fit and start on cache lines");
#define s_raster (*(RasterPair *)(uintptr_t)SNESDS_STOCK_RASTER_ADDR)
#else
static RasterTable s_raster[2] __attribute__((aligned(32)));
#endif
static LineTables *volatile s_front;  // read by the vblank handler
static SNESRECOMP_HOT_DISPATCH_BSS int s_back;
static bool s_uploaded;  // the pending frame's bulk uploads finished

static bool s_regs_valid;
static TileWindow s_bg_win[kBgCount], s_obj_win[4];
static TileWindow s_bg2_band_win;
static uint16_t s_bg2_band_map[64 * 64] __attribute__((aligned(32)));
static uint32_t s_bg2_band_key;
static uint16_t s_bg2_band_bytes;
static uint32_t s_planar_lut[256];  // bit 7..0 -> nibble 0..7 (bit 0 of each nibble)
static uint8_t s_map_hi_lut[256];      // SNES map high byte (vhoppptt) -> DS (pppp vhtt)
static uint32_t s_byte_lut[2][256];     // 8bpp: bits 7..4 / 3..0 -> bytes 0..3 (bit 0 each)

#if SNESDS_STOCK_RAM
typedef uint16_t TilemapStage[4][64 * 64];
_Static_assert(sizeof(TilemapStage) * 2 == SNESDS_STOCK_VIDEO_STAGE_SIZE,
               "stock tilemap staging must fit its main-RAM region");
#define s_map_stage (*(TilemapStage *)(uintptr_t)SNESDS_STOCK_VIDEO_STAGE_ADDR)
#define s_subtract_stage (*(TilemapStage *)(uintptr_t)(SNESDS_STOCK_VIDEO_STAGE_ADDR + sizeof(TilemapStage)))
#else
static uint16_t s_map_stage[4][64 * 64] __attribute__((aligned(32)));
static uint16_t s_subtract_stage[4][64 * 64] __attribute__((aligned(32)));
#endif
static struct { uint32_t key; uint16_t base, bytes; } s_subtract_map[4];
static uint16_t s_bg_pal_stage[256] __attribute__((aligned(32)));
static uint16_t s_ext_pal_stage[8 * 5];  // slot 2: SNES BG3
static PaletteChanges s_bg_colors, s_obj_colors, s_ext_colors;
static uint16_t s_adjusted[256];  // scratch only for frames with colour math
static uint16_t s_obj_pal_stage[256] __attribute__((aligned(32)));
static uint16_t s_oam_stage[128 * 4] __attribute__((aligned(32)));
static uint32_t s_oam_changed[8];

static inline void MarkSprite(unsigned i, unsigned mask)
{
    s_oam_changed[i >> 4] |= mask << ((i & 15u) * 2u);
}

static inline void StageSprite(unsigned i, uint16_t a, uint16_t b, uint16_t c)
{
    uint16_t *o = &s_oam_stage[i * 4];
    const unsigned mask = (o[0] != a || o[1] != b) | ((o[2] != c) << 1);
    if (!mask) return;
    MarkSprite(i, mask);
    o[0] = a;
    o[1] = b;
    o[2] = c;  // word 3 stays zero
}

// BG3 tile graphics and tilemaps must become visible in the same VBlank.
#if SNESDS_STOCK_HYBRID_IR_VIDEO_STAGE
typedef uint32_t Bg3TileStage[1024 * 16];
_Static_assert(sizeof(Bg3TileStage) == SNESDS_STOCK_HYBRID_IR_VIDEO_BYTES, "incorrect BG3 tile staging reservation");
#define s_bg3_tile_stage (*(Bg3TileStage *)(uintptr_t)SNESDS_STOCK_HYBRID_IR_VIDEO_ADDR)
#else
static uint32_t s_bg3_tile_stage[1024 * 16] __attribute__((aligned(32)));
#endif
static WordUpdates s_bg3_upload;
#if SNESDS_VIDEO_BG_STAGE_D
// The target owns bank D and leaves it in LCD mode. The display reads
// banks A and B only. BeginScanout waits for the previous upload before
// reusing these pages. VRAM needs no data-cache flush.
#if SNESDS_ARM7_PCM_VRAM || SNESDS_3D_TEXTURES || defined(SNESDS_RASTER_COMPOSITE) || \
    defined(SNESDS_GPU_COMPOSITE) || SNESDS_VIDEO_SPARSE_UPDATES || SNESDS_M7_CAPTURE
#error The 4bpp tile staging area requires an unused bank D and ordinary tile windows
#endif
// BG2 can change its tile base mid-screen. The second window is
// visible to scanout just like the main two, with its own destination.
enum { kTextBand = 2, kTextStages = kTextBand + 1, kTextWords = 1024 * 8 };
_Static_assert(kTextStages * kTextWords * sizeof(uint32_t) <= 128u * 1024u,
               "4bpp staging exceeds VRAM bank D");
static WordUpdates s_text_upload[kTextStages];

static volatile uint32_t *TextStage(unsigned layer)
{
    return (volatile uint32_t *)VRAM_D + layer * kTextWords;
}
#endif
#if SNESDS_VIDEO_SPARSE_UPDATES
static PlaneUpdates s_m7_upload[2];
#else
static UploadSpan s_m7_upload;
#endif
static WordUpdates s_map_upload[4];
static uint16_t s_map_shadow[3][64 * 64];  // SNES map entries ScanLayer last counted
static uint32_t s_map_key[4];     // map address/size/split last converted, 0 = none
static const uint32_t kMapOffset[4] = {0, 8 * 1024, 16 * 1024, 40 * 1024};
#if SNESDS_VIDEO_MODE2_TILT
// s_map_key[3] while DS BG3's map stage and BG3's tile stage hold a tilted BG2.
enum { kTiltMapKey = 0x5fffffff };
static inline void ReleaseTilt(void)
{
    if (s_map_key[3] == kTiltMapKey) s_map_key[3] = 0;
}
#else
static inline void ReleaseTilt(void) {}
#endif

// Per-tile priority: per SNES layer, how many visible tiles are high / low priority.
typedef struct {
    uint32_t key;     // map key the counts belong to
    int empty;        // an all-transparent tile in the layer's window, -1 = none found
    uint16_t count[2];  // [0] low, [1] high
#if SNESDS_VIDEO_SPARSE_UPDATES
    uint32_t referenced[32];  // Conservative union until the next full map scan.
#endif
} LayerScan;
static LayerScan s_scan[3];
static uint16_t s_layer_cnt[4];  // BGxCNT minus priority, for the layers converted this frame
static bool s_forced_blank;
static uint16_t s_bldcnt, s_bldalpha;  // REG_BLDCNT / REG_BLDALPHA for the next commit
#if SNESDS_VIDEO_M7_WINDOW || SNESDS_VIDEO_MODE3
static uint16_t s_bldy;  // REG_BLDY for a brightened Mode 7 window or a Mode 3 blackout
#endif
static bool s_m7_valid;  // mode 7 map/tiles converted at least once
static int s_brightness;

#ifdef SNESDS_GPU_COMPOSITE
#ifdef SNESDS_RASTER_COMPOSITE
#error "GPU textures and the software framebuffer both use VRAM D"
#endif
static bool s_gpu_ready, s_gpu_front, s_gpu_back, s_gpu_texture_valid;
static uint32_t s_gpu_cgram_start, s_gpu_texture_key;
uint32_t g_snesds_gpu_frames;
#endif

#ifdef SNESDS_RASTER_COMPOSITE
typedef enum { kTiled, kBitmapB, kBitmapD } FrameOutput;
static FrameOutput s_output_front, s_output_back;
static uint32_t s_bitmap_row[256];
#endif

enum {
    kMapM7 = 24 * 1024, kTilesM7 = 176 * 1024, kFixedTile = 192 * 1024,
    kBg2BandTiles = 208 * 1024
};
static const uint32_t kTileBase[3] = {48 * 1024, 80 * 1024, 112 * 1024};
static const uint8_t kCharBase[3] = {3, 5, 7};
_Static_assert(kTilesM7 + 1024 * 32 == kBg2BandTiles && kFixedTile == kTilesM7 + 16384,
               "spare 4bpp window must end before the separate BG2 band");

// Upload the Mode 7 map as usual. If a text layer still owns the tile plane, hold
// its 16 KiB back until a VBlank can actually publish the new display.
static inline bool Mode7NeedsTextPage(const LineTables *next)
{
#if SNESDS_VIDEO_SPARSE_UPDATES && !defined(SNESDS_RASTER_COMPOSITE)
    return s_front && s_front->text_spare && next->use_affine;
#else
    return false;
#endif
}

static inline void RestoreFixedTile(void)
{
    volatile uint32_t *dst = (volatile uint32_t *)((uint8_t *)BG_GFX + kFixedTile);
    for (int row = 0; row < 8; row++) dst[row] = 0x11111111u;
}

#if SNESDS_VIDEO_SPLIT_LCD
static uint16_t s_sub_oam[512] __attribute__((aligned(32)));
static uint16_t s_main_cgram[256], s_sub_cgram[256] __attribute__((aligned(32)));
static uint32_t s_main_gen, s_sub_gen;
static bool s_sub_palette_dirty;
static uint8_t s_sub_layers[3], s_sub_count;
// The spare sub BG block between the console map and font holds its palette.
enum { kConsolePaletteBlock = 23, kConsolePaletteBytes = 512 };
static uint16_t s_console_control;
static volatile bool s_halted;
static bool SharedTextSource(const FrameRegs *, const uint8_t *, int);
static void PrepareViews(LineTables *, const uint8_t *, int);
static void StartViews(const LineTables *);
static void SeedSubDisplay(void);
#endif
static volatile bool s_pending;  // a prepared frame waits for the next vblank
static void VblankHandler(void);

static inline bool ChunkDirty(uint32_t word)
{
    const uint32_t chunk = (word & 0x7fffu) >> 3;
    return (g_sr_ppu_vram_dirty[chunk >> 5] >> (chunk & 31u)) & 1u;
}

// The dirty bits covering the 256 VRAM words of `word`'s block (32 chunks).
static inline uint32_t BlockDirty(uint32_t word)
{
    return g_sr_ppu_vram_dirty[(word & 0x7fffu) >> 8];
}

// ---- Per-line capture (called from ppu_runLine during the game's scanout) ----

// The largest absolute origin is bounded by 32768*(1024+255+1024+255)
// + 4096*256 + 3*63, including both flips and product rounding. This
// fits the DS signed 28-bit origin. A difference can still exceed PB/PD.
static int32_t M7Product(int left, int right)  // ppu.c mode7_rounded_product
{
    return (int32_t)((uint32_t)(left * right) & ~UINT32_C(63));
}
static int M7ClippedScroll(int v) { return (v & 0x2000) ? v | ~1023 : v & 1023; }
static int Sign13(int v) { v &= 0x1fff; return (v & 0x1000) ? v - 0x2000 : v; }

// OBJ snapshot (SnapObj): sprites are taken at the first scanout line that shows them, not
// after the frame, because a raster IRQ later in the scanout may already upload the next
// frame's sprite tiles or OAM.
enum { kObjWindows = 2 * SNESDS_OBJ_TABLES };
static uint16_t s_oam_snap[256];
static uint8_t s_high_snap[32];
static FrameRegs s_obj_regs;
static SNESRECOMP_HOT_DISPATCH_BSS bool s_obj_snapped;
// One 16 KB half of the DS OBJ grid per OAM table: rows 0-15, then rows 16-31.
static uint32_t s_obj_tile_stage[SNESDS_OBJ_TABLES][512 * 8] __attribute__((aligned(32)));
// One mask per row of the interleaved 32x16 OBJ grid. A row is
// marked only when the corresponding tile was actually converted.
typedef struct {
    uint32_t rows;
    uint32_t tiles[16];
} ObjChanged;
static ObjChanged s_obj_changes[SNESDS_OBJ_TABLES];

static WordUpdates s_obj_upload[SNESDS_OBJ_TABLES];
static uint32_t s_obj_prior[kObjWindows][16];  // dirty bits a snapshot consumed, per OBJ window block
static uint8_t s_obj_live;  // OBJ windows converted for this frame, one bit each
static void SnapObj(const Ppu *ppu, const FrameRegs *r);
#if SNESDS_PRESENT_ON_CHANGE
static uint32_t s_snap_oam_gen;  // OAM writes when the snapshot was taken
#endif
#if SNESDS_OBJ_TABLES > 1
// The table a mid-screen OAM rewrite left, and the DS line it shows from (0 = none).
static uint16_t s_oam_snap2[256];
static uint8_t s_high_snap2[32];
static FrameRegs s_obj_regs2;
static SNESRECOMP_HOT_DISPATCH_BSS int s_obj_split;
static SNESRECOMP_HOT_DISPATCH_BSS uint32_t s_obj_oam_gen;
static uint8_t s_obj_quad2[2];  // DS grid quadrant of the second table's two name tables
static void SnapObjLower(const Ppu *ppu, const FrameRegs *r, int k);
#endif

static uint16_t WindowRange(uint8_t left, uint8_t right)
{
    return left <= right ? (uint16_t)(left << 8 | (uint8_t)(right + 1u)) : 0;
}

static uint32_t ColourWindow(const Ppu *ppu)
{
    const unsigned flags = ppu->windowsel >> 20 & 15u;
#if SNESDS_VIDEO_MODE2
    // With no layer on the subscreen, its pixels are the fixed colour. Mode 2 also
    // takes an unrestricted addend here: FixedAddFrame covers Mode 1 only.
    const bool mode2 = PPU_mode(ppu) == 2;
    const bool subscreen = (ppu->cgwsel & 2u) && !(mode2 && !(ppu->screenEnabled[1] & 0x1fu));
    if (mode2 && !subscreen && !(ppu->cgwsel & 0xf0u) && (ppu->cgadsub & 0xe0u) == 0x20u && ppu->fixedColor)
        return 0xff0000ffu;
#else
    const bool subscreen = (ppu->cgwsel & 2u) != 0;
#endif
    if ((ppu->cgwsel & 0xf0u) != 0x10u || subscreen || (flags & 5u) ||
        (flags == 10u && (ppu->wbgobjlog >> 10 & 3u)) ||
        (ppu->screenWindowed[0] && (ppu->windowsel & 0xaaaaau)))
        return 0;
    if (((flags & 2u) && ppu->window1left == 0 && ppu->window1right == 255) ||
        ((flags & 8u) && ppu->window2left == 0 && ppu->window2right == 255))
        return 0xff0000ffu;  // [0,255) plus the last pixel
    const uint32_t w0 = (flags & 2u) ? WindowRange(ppu->window1left, ppu->window1right) : 0;
    const uint32_t w1 = (flags & 8u) ? WindowRange(ppu->window2left, ppu->window2right) : 0;
    return w0 | w1 << 16;
}

#ifdef SNESDS_RASTER_COMPOSITE
// In these frames the backdrop itself takes a subscreen addend. The DS
// cannot show that subscreen behind multiple independently blended main
// layers. Compose the live SNES scanlines before their next HDMA writes.
static bool NeedsBackdropComposite(const Ppu *ppu)
{
    return PPU_mode(ppu) == 1 && PPU_addSubscreen(ppu) &&
        (PPU_mathEnabled(ppu) & 0x20u) != 0 &&
        (ppu->screenEnabled[1] & ~ppu->screenEnabled[0] & 0x17u) != 0;
}

static void SelectFrameOutput(const Ppu *ppu)
{
    // B is also the upper half of the tiled BG space. If it is on screen,
    // present one more bitmap in D before reclaiming B for tile uploads.
    if (NeedsBackdropComposite(ppu) || s_output_front == kBitmapB) {
        s_output_back = s_output_front == kBitmapD ? kBitmapB : kBitmapD;
        if (s_output_back == kBitmapB) vramSetBankB(VRAM_B_LCD);
        return;
    }
    s_output_back = kTiled;
    if (s_output_front == kTiled) return;

    vramSetBankB(VRAM_B_MAIN_BG_0x06020000);
    memset(s_bg_win, 0, sizeof s_bg_win);
    memset(s_map_key, 0, sizeof s_map_key);
    s_bg2_band_key = 0;
    s_bg2_band_win.bpp = 0;
    for (unsigned i = 0; i < 4; ++i) s_subtract_map[i].key = 0;
    s_m7_valid = false;
    s_cgram_valid = false;
}

static void ComposeBitmapLine(Ppu *ppu, int line, int row)
{
    ppu_renderPlatformLine(ppu, line, s_bitmap_row);
    volatile uint16_t *out = (s_output_back == kBitmapB ? VRAM_B : VRAM_D) + row * 256;
    for (unsigned x = 0; x < 256; ++x) {
        const uint32_t p = s_bitmap_row[x];
        out[x] = (uint16_t)(((p >> 19) & 31u) | ((p >> 6) & 0x03e0u) |
                            ((p << 7) & 0x7c00u));
    }
}

#endif

#if SNESDS_VIDEO_MODE2_TILT
typedef struct {
    uint32_t key;  // offset table the slope was fitted to, 0 = none
    bool sloped;
    Mode2Axis columns;
} TiltFit;

// Note the slope of BG2 on DS line k, whose scroll was just captured.
static __attribute__((noinline)) void CaptureTilt(const Ppu *ppu, LineTables *t, int k,
                                                  const Mode2Offsets *offsets, TiltFit *fit)
{
    const uint32_t scroll = t->scroll[k][1];
    Mode2Axis columns = {(int32_t)(scroll >> 16) * 256 + 128, 0};
    if (PPU_mode(ppu) != 2 || PPU_bigTiles(ppu, 1)) {
        t->tilt.seen = 2;
        return;
    }
    if (offsets->key && (offsets->v[(scroll & 7u) != 0] & 0x4000u)) {
        if (fit->key != offsets->key) {
            fit->key = offsets->key;
            const unsigned sc = ppu->bgXsc[2], h = ppu->hScroll[2], v = ppu->vScroll[2];
            const unsigned col = h >> 3, row = (v >> 3) + 1u;
            const unsigned ends = ppu->vram[Mode2Word(sc, col, row)] ^ ppu->vram[Mode2Word(sc, col + 30u, row)];
            fit->sloped = (ends & 0x3ffu) && Mode2FitColumns(ppu->vram, sc, h, v, &fit->columns);
        }
        if (fit->sloped) {
            columns = fit->columns;
            columns.origin += (RowOffset(k) + 1) * 256;
        }
    }
    if (!t->tilt.seen) {
        t->tilt.columns = columns;
        t->tilt.seen = 1;
    } else if (t->tilt.columns.origin != columns.origin || t->tilt.columns.step != columns.step) {
        t->tilt.seen = 2;
    }
}
#endif

// Line k differs, or may differ, from the line before: work out what it is drawn from and
// record it, or find that it repeats after all. Kept out of ScanoutLine so that the line
// nothing was written for, which is most of them, pays for none of this.
#if defined(SNESDS_SCANOUT_ITCM) && SNESDS_SCANOUT_ITCM && !SNESDS_ITCM_EXECUTOR
__attribute__((section(".itcm.CaptureLine"), long_call))
#endif
static __attribute__((noinline)) void CaptureLine(const Ppu *ppu, LineTables *t, int k)
{
    // Capture, and still repeat if the values came out the same (HDMA rewrites).
    if (k == 0) {
        s_regs_valid = true;
        t->changes = 0;
#if SNESDS_VIDEO_MODE2_TILT
        memset(&t->tilt, 0, sizeof t->tilt);
#endif
#ifdef SNESDS_GPU_COMPOSITE
        s_gpu_cgram_start = g_sr_ppu_cgram_gen;
#endif
    }
    const uint32_t window_h = ColourWindow(ppu);
    uint32_t layer_window_select = ppu->screenWindowed[0]
        ? ppu->windowsel & 0xfffffu : 0u;
#if SNESDS_VIDEO_MODE2
    // Pack the five two-bit window logic selectors above the five
    // four-bit inputs. Keep the existing per-line record size.
    if (layer_window_select && TwoLayerMode(PPU_mode(ppu)))
        layer_window_select |= (uint32_t)(ppu->wbgobjlog & 0x3ffu) << 20;
#endif
    const uint32_t layer_window_bounds = layer_window_select
        ? ppu->window1left | (uint32_t)ppu->window1right << 8 |
          (uint32_t)ppu->window2left << 16 | (uint32_t)ppu->window2right << 24 : 0u;
    const FrameRegs *prev = &t->regs[k ? t->src[k - 1] : 0];
    // A window write can require this check even if its derived bounds
    // are unchanged. Ignore redundant scroll pairs here as in ScanoutLine.
    const uint32_t line_gen = LineRegisterGeneration();
    if (k == 0 || k == s_bg3_hud_rows || line_gen != s_line_gen ||
        prev->window_h != window_h || prev->mosaic != ppu->mosaic ||
        prev->layer_window_select != layer_window_select ||
        prev->layer_window_bounds != layer_window_bounds ||
        prev->screenWindowed[0] != ppu->screenWindowed[0] ||
        prev->screenWindowed[1] != ppu->screenWindowed[1]) {
        s_line_gen = line_gen;
        t->regs[k] = (FrameRegs){.inidisp = ppu->inidisp, .obsel = ppu->obsel,
                                 .bgmode = ppu->bgmode, .m7sel = ppu->m7sel, .setini = ppu->setini,
                                 .mosaic = ppu->mosaic,
                                 .bgXsc = {ppu->bgXsc[0], ppu->bgXsc[1], ppu->bgXsc[2], ppu->bgXsc[3]},
                                 .bgTileAdr = ppu->bgTileAdr,
                                 .screenEnabled = {ppu->screenEnabled[0], ppu->screenEnabled[1]},
                                 .screenWindowed = {ppu->screenWindowed[0], ppu->screenWindowed[1]},
                                 .cgwsel = ppu->cgwsel, .cgadsub = ppu->cgadsub,
                                 .fixedColor = ppu->fixedColor,
                                 .window_h = window_h, .layer_window_select = layer_window_select,
                                 .layer_window_bounds = layer_window_bounds};
        // A Mode 0 line records all four layers, by SNES number: Prepare moves the ones
        // shown onto DS BG0-2.
        const int scrolls = SNESDS_VIDEO_MODE0 && PPU_mode(ppu) == 0 ? 4 : 3;
        for (int l = 0; l < scrolls; l++) {
            int top = RowOffset(k);
            if (PPU_mode(ppu) == 1) {
                if (l == 1 && s_bg2_fixed) top = s_default_crop_top;
                if (l == 2 && s_bg3_crop_top >= 0)
                    top = k < s_bg3_hud_rows ? s_bg3_hud_top : s_bg3_crop_top;
            }
            t->scroll[k][l] = (ppu->hScroll[l] & 0x3ffu) |
                              ((uint32_t)(ppu->vScroll[l] + top + 1) & 0x3ffu) << 16;
        }
#if SNESDS_VIDEO_MODE2
        // VRAM is writable during blanking. Invalidate on blank and
        // at frame start, then reuse the BG3 rows as HDMA changes the
        // visible layers' scroll or window registers each scanline.
        static Mode2Offsets offsets;
        if (!k || PPU_forcedBlank(ppu)) offsets.key = 0;
        if (PPU_mode(ppu) == 2 && !PPU_forcedBlank(ppu) && !PPU_bigTiles(ppu, 2)) {
            Mode2ReadOffsets(&offsets, ppu->vram, ppu->bgXsc[2],
                             ppu->hScroll[2], ppu->vScroll[2]);
            for (unsigned l = 0; l < 2; ++l)
                if ((ppu->screenEnabled[0] & (1u << l)) && !PPU_bigTiles(ppu, l))
                    t->scroll[k][l] = Mode2Scroll(&offsets, l, ppu->hScroll[l],
                                                  ppu->vScroll[l], RowOffset(k));
        }
#if SNESDS_VIDEO_MODE2_TILT
        static TiltFit fit;
        if (!offsets.key || !k) fit.key = 0;
        if ((ppu->screenEnabled[0] & 2u) && !PPU_forcedBlank(ppu)) CaptureTilt(ppu, t, k, &offsets, &fit);
#endif
#endif
        const int p = k ? t->src[k - 1] : 0;
        // Word compares: a frame with per-line HDMA gets here on every line, and the
        // library's byte-wise memcmp was 4% of such a frame.
        _Static_assert(sizeof t->regs[0] % sizeof(uint32_t) == 0, "FrameRegs compares as words");
        bool same = k != 0;
        for (unsigned i = 0; same && i < sizeof t->regs[0] / sizeof(uint32_t); i++)
            same = ((const uint32_t *)&t->regs[k])[i] == ((const uint32_t *)&t->regs[p])[i];
        for (int l = 0; same && l < scrolls; l++) same = t->scroll[k][l] == t->scroll[p][l];
        if (same) {
            t->src[k] = (uint8_t)p;
        } else {
            t->src[k] = (uint8_t)k;
            t->changes += k != 0;
        }
    } else {
        t->src[k] = t->src[k - 1];
    }
    s_capture_gen = CaptureGeneration();
}

// -DSNESDS_SCANOUT_ITCM=1 links the per-line path into ITCM. It runs once a scanline; a port
// with room there (it is about 1 KB) gets it at a cycle an instruction.
#if defined(SNESDS_SCANOUT_ITCM) && SNESDS_SCANOUT_ITCM
__attribute__((section(".itcm.ScanoutLine"), long_call))
#endif
static void ScanoutLine(const Ppu *ppu, int line)
{
    // Beam line `line` draws screen row line-1 with sample_y = line; DS line 0 = row 16.
    if (s_bg2_fixed && (unsigned)(line - 1) < SR_PPU_NATIVE_HEIGHT) {
        const uint8_t bg2 = ppu->screenEnabled[0] & 2u;
        s_bg2_main[line - 1] = bg2;
        s_bg2_raster |= bg2 != s_bg2_main[0];
    }
    const int k = DsLine(line - 1);
    if (k < 0) return;
#ifdef SNESDS_RASTER_COMPOSITE
    if (k == 0) SelectFrameOutput(ppu);
    if (s_output_back != kTiled) {
        ComposeBitmapLine(g_snes->ppu, line, k);
        return;
    }
#endif
    LineTables *t = &s_tables[s_back];
    // Repeated HDMA scroll pairs and window bounds can leave the visible
    // state unchanged. Keep the Mode 7 matrix and OAM checks on every line.
    if (k != 0 && k != s_bg3_hud_rows &&
        CaptureGeneration() == s_capture_gen)
        t->src[k] = t->src[k - 1];
    else
        CaptureLine(ppu, t, k);
    if (!s_obj_snapped) {
        const FrameRegs *r = &t->regs[t->src[k]];
        if (!PPU_forcedBlank(r) && (r->screenEnabled[0] & 0x10)) SnapObj(ppu, r);
    }
#if SNESDS_OBJ_TABLES > 1
    else if (!s_obj_split && g_sr_ppu_oam_gen != s_obj_oam_gen) {
        // OAM was rewritten after the first table was taken: the lines from here on
        // show the new one.
        const FrameRegs *r = &t->regs[t->src[k]];
        if (!PPU_forcedBlank(r) && (r->screenEnabled[0] & 0x10)) SnapObjLower(ppu, r, k);
    }
#endif
    if (PPU_mode(ppu) == 7) {
        // Match ppu.c's fixed-point Mode 7 sampling, including M7SEL flips.
        const bool flip_x = PPU_m7xFlip(ppu), flip_y = PPU_m7yFlip(ppu);
        const int row = flip_y ? 255 - line : line;
        const int first_x = flip_x ? 255 : 0;
        const int a = ppu->m7matrix[0], b = ppu->m7matrix[1];
        const int c = ppu->m7matrix[2], d = ppu->m7matrix[3];
        const int cx = Sign13(ppu->m7matrix[4]), cy = Sign13(ppu->m7matrix[5]);
        const int h = M7ClippedScroll(Sign13(ppu->m7matrix[6]) - cx);
        const int v = M7ClippedScroll(Sign13(ppu->m7matrix[7]) - cy);
        t->affine[k][kM7TrackWord + 0] = (uint16_t)(flip_x ? -a : a);
        t->affine[k][kM7TrackWord + 1] = (uint16_t)(flip_x ? -c : c);
        // Start with PB/PD zero. Preparation can fill them from adjacent origins.
        t->affine[k][kM7TrackWord + 2] = (uint32_t)(M7Product(a, h) + M7Product(b, row) +
                                                  M7Product(b, v) + cx * 256 + a * first_x);
        t->affine[k][kM7TrackWord + 3] = (uint32_t)(M7Product(c, h) + M7Product(d, row) +
                                                  M7Product(d, v) + cy * 256 + c * first_x);
    }
}

#if SNESDS_SCANOUT_SPANS && !defined(SNESDS_RASTER_COMPOSITE)
static inline int SpanWord(const uint8_t *p, int off, int previous)
{
    return p ? (int16_t)(p[off] | ((unsigned)p[off + 1] << 8)) : previous;
}

// Intersect one continuous visible band with the range offered by the
// runtime. Capture the first visible row normally, including either OAM
// snapshot. Only the matrix can change before the end of this span.
static void CaptureBand(const Ppu *ppu, int line, int end, const uint8_t *const m[4],
                        int top, int height)
{
    int first = line > top ? line : top + 1;
    if (end > top + height + 1) end = top + height + 1;
    if (first >= end) return;
    ScanoutLine(ppu, first);
    int k = DsLine(first - 1);
    LineTables *t = &s_tables[s_back];
    memset(&t->src[k + 1], t->src[k], (size_t)(end - first - 1));
    if (PPU_mode(ppu) != 7) return;
    const bool fx = PPU_m7xFlip(ppu), fy = PPU_m7yFlip(ppu);
    const int cx = Sign13(ppu->m7matrix[4]), cy = Sign13(ppu->m7matrix[5]);
    const int h = M7ClippedScroll(Sign13(ppu->m7matrix[6]) - cx);
    const int v = M7ClippedScroll(Sign13(ppu->m7matrix[7]) - cy);
    // The first visible line may follow HDMA writes in the cropped margin.
    const int start = first == line ? first + 1 : first;
    if (!fx && !fy && m[0] && m[1] && m[2] && m[3] &&
        !(((uintptr_t)m[0] | (uintptr_t)m[1] | (uintptr_t)m[2] | (uintptr_t)m[3]) & 1)) {
        for (int i = start; i < end; ++i) {
            const int off = 2 * (i - line - 1);
            int16_t a, b, c, d;
            memcpy(&a, __builtin_assume_aligned(m[0] + off, 2), 2);
            memcpy(&b, __builtin_assume_aligned(m[1] + off, 2), 2);
            memcpy(&c, __builtin_assume_aligned(m[2] + off, 2), 2);
            memcpy(&d, __builtin_assume_aligned(m[3] + off, 2), 2);
            uint32_t *out = &t->affine[k + i - first][kM7TrackWord];
            out[0] = (uint16_t)a;
            out[1] = (uint16_t)c;
            out[2] = M7Product(a, h) + M7Product(b, i) + M7Product(b, v) + cx * 256;
            out[3] = M7Product(c, h) + M7Product(d, i) + M7Product(d, v) + cy * 256;
        }
        return;
    }
    for (int i = start; i < end; ++i) {
        const int off = 2 * (i - line - 1), row = fy ? 255 - i : i;
        const int a = SpanWord(m[0], off, ppu->m7matrix[0]);
        const int b = SpanWord(m[1], off, ppu->m7matrix[1]);
        const int c = SpanWord(m[2], off, ppu->m7matrix[2]);
        const int d = SpanWord(m[3], off, ppu->m7matrix[3]);
        uint32_t *out = &t->affine[k + i - first][kM7TrackWord];
        out[0] = (uint16_t)(fx ? -a : a);
        out[1] = (uint16_t)(fx ? -c : c);
        out[2] = M7Product(a, h) + M7Product(b, row) + M7Product(b, v) + cx * 256 + (fx ? a * 255 : 0);
        out[3] = M7Product(c, h) + M7Product(d, row) + M7Product(d, v) + cy * 256 + (fx ? c * 255 : 0);
    }
}

static bool ScanoutSpan(const Ppu *ppu, int line, unsigned count, const uint8_t *const m[4])
{
    if (s_bg2_fixed || s_bg3_hud_rows) return false;
    const int end = line + (int)count;
#if SNESDS_OBJ_TABLES > 1
#if SNESDS_VIDEO_SPLIT_LCD
    if (s_capture_views) {
        CaptureBand(ppu, line, end, m, 0, kCaptureRows);
        return true;
    }
#endif
    if (s_bands) {
        if (s_split_top + kBandLines > s_split_lower) return false;
        CaptureBand(ppu, line, end, m, s_split_top, kBandLines);
        CaptureBand(ppu, line, end, m, s_split_lower, kBandLines);
        return true;
    }
#endif
    CaptureBand(ppu, line, end, m, kCropTop, kLines);
    return true;
}
#endif

// ---- HBlank DMA ----

#if (!SNESDS_VIDEO_M7_TILE0 && !SNESDS_VIDEO_M7_WINDOW) || SNESDS_VIDEO_M7_AUTO_STEP
static bool Mode7LayerOn(const LineTables *t, int k)
{
    const FrameRegs *r = &t->regs[t->src[k]];
    return PPU_mode(r) == 7 && !PPU_forcedBlank(r) && (r->screenEnabled[0] & 1u);
}

#endif

#if !SNESDS_VIDEO_M7_TILE0 && !SNESDS_VIDEO_M7_WINDOW
// Use the DS affine unit's own vertical increments when it can reproduce every
// Mode 7 row exactly. SNES truncation and HDMA can make the steps vary.
static bool SetAffineLineStep(LineTables *t)
{
    if (!Mode7LayerOn(t, 0)) return false;
    uint32_t *first = t->affine[0];
    const bool second = Mode7LayerOn(t, 1);
    const uint32_t dx = second ? t->affine[1][2] - first[2] : 0;
    const uint32_t dy = second ? t->affine[1][3] - first[3] : 0;
    if ((uint32_t)(int32_t)(int16_t)dx != dx || (uint32_t)(int32_t)(int16_t)dy != dy)
        return false;
    uint32_t x = first[2], y = first[3];
    bool left_mode7 = false;
    for (int k = 1; k < kLines; k++) {
        if (!Mode7LayerOn(t, k)) {
            left_mode7 = true;
            continue;
        }
        x += dx;
        y += dy;
        const uint32_t *row = t->affine[k];
        if (left_mode7 || row[0] != first[0] || row[1] != first[1] || row[2] != x || row[3] != y)
            return false;
    }
    first[0] |= dx << 16;
    first[1] |= dy << 16;
    return true;
}
#endif

#include "video_raster.inc"

static void HblankStop(void)
{
    for (int ch = 0; ch < 4; ch++)
        if (dmaBusy(ch)) dmaStopSafe(ch);
}

// Load line 0's values by CPU, then (unless `once`) each HBlank copies the next line's entry.
static void HblankStart(int ch, const uint32_t *line0, uint32_t words, volatile void *reg,
                        bool once)
{
    volatile uint32_t *dst = (volatile uint32_t *)reg;
    for (uint32_t i = 0; i < words; i++) dst[i] = line0[i];
    if (once) return;
    dmaSetParams(ch, line0 + words, (void *)reg,
                 DMA_ENABLE | DMA_REPEAT | DMA_START_HBL | DMA_32_BIT | DMA_DST_RESET | words);
}

#if SNESDS_TILED_RASTER_VRAM
#if !SNESDS_REPEAT_TILED_RASTER || SNESDS_VIDEO_MODE0 || SNESDS_VIDEO_MODE2_TILT || SNESDS_3D_LAYER || defined(SNESDS_GPU_COMPOSITE)
#error Tiled VRAM raster needs repeated tables and exclusive ownership of the last 16 KiB of BG VRAM
#endif
_Static_assert(kBg2BandTiles + 1024 * 32 <= 240 * 1024, "band tiles overlap raster pages");
#include "video_tiled.inc"
#endif

static bool RasterPublishWindow(unsigned line)
{
    return line >= kLines && line <= kLastRasterPublishLine;
}

static inline unsigned AffineWords(const LineTables *t)
{
#if SNESDS_VIDEO_M7_TILE0
    if (t->fill_words) return t->fill_words;
#endif
    return kAffineWords;
}

static inline const uint32_t *AffineRows(const LineTables *t)
{
#if SNESDS_VIDEO_M7_TILE0
    if (t->fill_words) return s_raster[t == &s_tables[1]].fill;
#endif
    return t->affine[0];
}

#if SNESDS_VIDEO_M7_VRAM_G
#if SNESDS_M7_CAPTURE
static bool s_capture_vram;
#endif
_Static_assert(sizeof s_tables[0].affine <= 16384, "The full repeated raster stream must fit bank G");
static const LineTables *s_staged_affine;
static UploadSpan s_affine_words;

static void PlanAffineUpload(const LineTables *t)
{
    const unsigned frame = kLines * AffineWords(t);
    s_affine_words = (UploadSpan){0, frame};
    if (!s_front || !s_front->raster_affine || AffineWords(s_front) != AffineWords(t)) return;
#if SNESDS_VIDEO_M7_STEP_DMA
    if (t->compact || s_front->compact) return;
#endif
    s_affine_words = ChangedWords(AffineRows(s_front), AffineRows(t), frame);
}

static const void *AffineSource(const LineTables *t)
{
    // Called with all HBlank channels stopped. The old frame stays intact
    // throughout UploadVideo. The full copy measured about five DS lines.
    // A late retry can still publish directly from the flushed RAM table.
    if (t == s_front && s_staged_affine == t) return (const uint32_t *)VRAM_G;
    const bool have_front = s_front && s_staged_affine == s_front;
    s_staged_affine = NULL;
    const unsigned line = REG_VCOUNT;
    const unsigned row_words = AffineWords(t);
    const void *src = AffineRows(t);
    unsigned size = kRasterRows * row_words * sizeof(uint32_t);
#if SNESDS_VIDEO_M7_STEP_DMA
    if (t->compact) {
        src = &s_raster[t == &s_tables[1]];
        size = t->split_add ? sizeof(SplitRaster) :
            FixedLayout(kRasterRows, t->raster_scroll, t->raster_dispcnt).words * sizeof(uint32_t);
    }
#endif
    if (!t->raster_affine) return src;
    // A full two-frame stream with per-line masks is larger than bank G.
    // Keep its repeat and guard rows intact and serve those frames from RAM.
    if (size > 16384 || line < kLines || line > 232) {
#if SNESDS_VIDEO_M7_STEP_DMA
        ++g_snesds_video_hw_stats.raster_ram;
#endif
        return src;
    }
    // The last HBlank installs row zero again. Refresh that guard row
    // and every repeated copy. A restart of the old frame, a format
    // change or a previous RAM fallback requires a complete upload.
    const unsigned stride = kLines * row_words;
    const unsigned first = s_affine_words.first, end = s_affine_words.end;
    if (have_front && t != s_front && src == (const void *)AffineRows(t) &&
        end - first + 32 < stride) {
        if (end > first) {
            uint32_t *dst = (uint32_t *)VRAM_G;
            const uint32_t *words = src;
            for (unsigned i = 0; i < SNESDS_MODE7_RASTER_COPIES; ++i)
                dmaCopyWords(3, words + first, dst + i * stride + first, (end - first) * 4u);
            if (first < row_words)
                dmaCopyWords(3, words, dst + SNESDS_MODE7_RASTER_COPIES * stride, row_words * 4u);
        }
    } else {
        dmaCopyWords(3, src, VRAM_G, size);
    }
    s_staged_affine = t;
    return (const uint32_t *)VRAM_G;
}
#endif

#if SNESDS_VIDEO_MODE2_TILT
// The DS adds PB and PD after every line, from the origin it loads in VBlank.
// A write during the picture counts from the line it lands on, so a late
// restart skips the lines already shown.
static inline void WriteTilt(int32_t x, int32_t y, int32_t shear, int32_t slope)
{
    const unsigned line = REG_VCOUNT;
    const int32_t shown = line < kLines ? (int32_t)line : 0;
    REG_BG3PA = 1 << 8;
    REG_BG3PB = (int16_t)shear;
    REG_BG3PC = (int16_t)slope;
    REG_BG3PD = 1 << 8;
    REG_BG3X = x + shown * shear;
    REG_BG3Y = y + shown * 256;
}
#endif

static bool HblankRestart(const LineTables *t, bool keep_raster)
{
    if (keep_raster && !RasterPublishWindow(REG_VCOUNT)) return false;
    HblankStop();
#if SNESDS_VIDEO_M7_VRAM_G
    if (!t || !t->use_affine) s_staged_affine = NULL;
#endif
    if (!t) return true;
#if SNESDS_VIDEO_SPARSE_UPDATES && !defined(SNESDS_RASTER_COMPOSITE)
    // No path can defer publication past here. The old HBlank DMA has
    // stopped, leaving channel 3 free even for a four-channel scene.
    if (s_front && s_front->text_spare && !t->text_spare) {
        if (t->use_affine)
            dmaCopyWords(3, (const uint8_t *)s_subtract_stage + kMode7PlaneBytes,
                         (uint8_t *)BG_GFX + kTilesM7, kMode7PlaneBytes);
        RestoreFixedTile();
    }
#endif
    // Raster effects temporarily borrow entries without changing the staged
    // image. Restore them after the old DMA is stopped, including late retries.
    if (s_front && t != s_front) {
        if (s_front->use_raster_subtract && !t->use_raster_subtract)
            for (unsigned i = 0; i < 2 * kRasterPaletteWords; ++i) BG_PALETTE[i] = s_bg_pal_stage[i];
#if SNESDS_VIDEO_M7_SPLIT_ADD
        if (s_front->split_add && !t->split_add) {
            BG_PALETTE[0] = s_bg_pal_stage[0];
            BG_PALETTE[1] = s_bg_pal_stage[1];
        }
#endif
        if (s_front->use_fixed_window && (!t->use_fixed_window || t->window_moves)) {
            BG_PALETTE[240] = s_bg_pal_stage[240];
            if (!t->use_fixed_window) BG_PALETTE[241] = s_bg_pal_stage[241];
        }
    }
#if SNESDS_VIDEO_SPLIT_LCD
    // No old display DMA can overwrite the panel registers here.
    if (t->system_panel) {
        if (!s_front || t->system_panel != s_front->system_panel) {
            if (t->system_panel == kSnesDsSubOff) {
                videoSetModeSub(MODE_0_2D);
                setBrightness(2, -16);
            } else {
                RestoreSubConsole();
            }
        }
    } else if (t->panel && (!s_front || s_front->system_panel ||
                            s_front->panel != t->panel || s_front->panel_key != t->panel_key)) {
        t->panel(t->panel_key, BG_MAP_RAM_SUB(21), (volatile uint32_t *)BG_TILE_RAM_SUB(3),
                 BG_PALETTE_SUB);
        REG_BG0CNT_SUB = BG_MAP_BASE(21) | BG_TILE_BASE(3) | BG_32x32 | BG_COLOR_16;
        REG_BG0HOFS_SUB = REG_BG0VOFS_SUB = 0;
        REG_BLDCNT_SUB = 0;
        videoSetModeSub(MODE_0_2D | DISPLAY_BG0_ACTIVE);
        setBrightness(2, 0);
    }
    if (t->paired) {
#if SNESDS_VIDEO_M7_VRAM_G
        s_staged_affine = NULL;
#endif
        StartViews(t);
        return true;
    }
    if (!t->system_panel && !t->panel && s_front &&
        (s_front->paired || s_front->panel || s_front->system_panel)) {
        videoSetModeSub(MODE_0_2D);
        setBrightness(2, -16);
    }
#endif
#if SNESDS_TILED_RASTER_VRAM
    if (LocalTextRaster(t)) {
        StartTextRaster(t);
        return true;
    }
#endif
    const bool uniform = t->changes == 0;  // every line repeats line 0's registers
    if (t->use_affine) {
        volatile void *affine = &REG_BG3PA;
#if SNESDS_VIDEO_M7_TILE0
        if (t->fill_words) {
            affine = &REG_BG2PA;
            if (t->fill_words == kFillWords) {
                REG_WIN0V = kLines;
                REG_WIN1V = kLines;
                REG_WININ = (uint16_t)t->fill_masks;
                REG_WINOUT = (uint16_t)(t->fill_masks >> 16);
            }
        }
#endif
        // Affine origins must reach the PPU before the next line begins.
        // DMA 0 wins arbitration when the affine, scroll and control tables all run.
#if SNESDS_VIDEO_M7_VRAM_G
        const void *source = AffineSource(t);
#if SNESDS_M7_CAPTURE
        s_capture_vram = source == VRAM_G;
#endif
#if SNESDS_VIDEO_M7_STEP_DMA
        if (t->compact) {
            HblankStart(2, t->bgcnt[0], 2, &REG_BG0CNT, true);
            if (t->split_add) {
                const SplitRaster *r = source;
                REG_BG3X = t->affine[t->compact][2];
                REG_BG3Y = t->affine[t->compact][3];
                HblankStart(0, r->matrix[0], 2, affine, false);
                HblankStart(1, r->windows[0], 3, &REG_WIN0H, false);
                HblankStart(2, r->backdrop, 1, BG_PALETTE, false);
                HblankStart(3, t->scroll[0], 4, &REG_BG0HOFS, true);
                if (t->raster_scroll) HblankStart(3, r->scroll, 1, &REG_BG0HOFS, false);
                REG_DISPCNT = t->dispcnt[0];
            } else {
                const FixedRaster *r = source;
                HblankStart(0, r->affine[0], 4, affine, false);
                HblankStart(1, &t->affine[0][4], 3, &REG_WIN0H, true);
                const FixedRasterLayout layout = FixedLayout(kRasterRows, t->raster_scroll, t->raster_dispcnt);
                HblankStart(1, t->raster_scroll ? r->controls : t->scroll[0], 4, &REG_BG0HOFS, !t->raster_scroll);
                HblankStart(3, t->raster_dispcnt ? r->controls + layout.display : t->dispcnt,
                            1, &REG_DISPCNT, !t->raster_dispcnt);
            }
            return true;
        }
#endif
#else
        const uint32_t *source = AffineRows(t);
#endif
        HblankStart(0, source, AffineWords(t), affine, !t->raster_affine);
#if SNESDS_SPARSE_AFFINE
#if SNESDS_VIDEO_M7_SPLIT_ADD
        if (t->split_add) {
            HblankStart(1, t->scroll[0], 4, &REG_BG0HOFS, true);
            HblankStart(1, t->split_scroll, 1, &REG_BG0HOFS, !t->raster_scroll);
            HblankStart(2, t->backdrop, 1, BG_PALETTE, false);
        } else
#endif
        {
            HblankStart(1, t->scroll[0], 4, &REG_BG0HOFS, !t->raster_scroll);
#if SNESDS_VIDEO_M7_TILE0
            // With constant scroll, channel 1 can update the masks while
            // DMA 0 keeps both affine origins in the shorter VRAM stream.
            if (t->fill_mask_dma)
                HblankStart(1, s_raster[t == &s_tables[1]].fill + kFillWords * kRasterRows,
                            1, &REG_WININ, false);
#endif
        }
#else
        HblankStart(1, t->scroll[0], 4, &REG_BG0HOFS, uniform);
#endif
    } else {
#if SNESDS_VIDEO_MODE2_TILT
        if (t->use_tilt)
            WriteTilt(t->tilt_lines.origin, t->tilt.columns.origin, t->tilt_lines.step, t->tilt.columns.step);
#endif
        HblankStart(0, t->scroll[0], 4, &REG_BG0HOFS, !t->raster_scroll);
        if (t->use_raster_subtract)
            HblankStart(1, s_raster[t == &s_tables[1]].palette[0], kRasterPaletteWords, BG_PALETTE, uniform);
        else if (t->use_fixed_window) {
            if (t->window_moves) HblankStart(1, t->window_dma, 1, &REG_WIN0H, uniform);
            else HblankStart(1, t->window_dma, 1, BG_PALETTE + 240, uniform);
        } else if (t->use_layer_window) {
            HblankStart(1, t->window_dma, 1, &REG_WIN0H, uniform);
        }
    }
    HblankStart(2, t->bgcnt[0], 2, &REG_BG0CNT, !t->raster_bgcnt);
    HblankStart(3, &t->dispcnt[0], 1, &REG_DISPCNT, !t->raster_dispcnt);
    StartBlankLines(t);
    return true;
}

// ---- Tiles ----

// SNES 2bpp tile -> DS 8bpp (16 uint32, byte = pixel), for the extended-palette layer.
static void ConvertTile2To8(volatile uint32_t *dst, const uint16_t *vram, uint32_t w,
                            bool opaque_zero)
{
    for (int r = 0; r < 8; r++) {
        const uint16_t a = vram[(w + r) & 0x7fffu];
        const uint8_t p0 = a & 0xff, p1 = a >> 8;
        uint32_t lo = s_byte_lut[0][p0] | s_byte_lut[0][p1] << 1;
        uint32_t hi = s_byte_lut[1][p0] | s_byte_lut[1][p1] << 1;
        if (opaque_zero) {
            // Index 4 is the fixed-colour fallback where the SNES addend is transparent.
            lo |= (~(lo | lo >> 1) & 0x01010101u) << 2;
            hi |= (~(hi | hi >> 1) & 0x01010101u) << 2;
        }
        dst[r * 2] = lo;
        dst[r * 2 + 1] = hi;
    }
}

// Compare only RAM staging buffers. Other layers are converted directly
// into VRAM and must never be read back in the hot conversion loop.
static void StageTile2(volatile uint32_t *tiles, unsigned slot, const uint16_t *vram,
                       unsigned w, bool opaque_zero, bool full)
{
    const unsigned offset = slot * 16;
    if (tiles != s_bg3_tile_stage) {
        ConvertTile2To8(tiles + offset, vram, w, opaque_zero);
        return;
    }
    uint32_t *dst = s_bg3_tile_stage + offset;
    if (full) {
        ConvertTile2To8(dst, vram, w, opaque_zero);
        MarkWords(&s_bg3_upload, offset, offset + 16);
        return;
    }
    uint32_t tile[16];
    ConvertTile2To8(tile, vram, w, opaque_zero);
    const UploadSpan diff = ChangedWords(dst, tile, 16);
    if (diff.end == diff.first) return;
    memcpy(dst, tile, sizeof tile);
    MarkWords(&s_bg3_upload, offset + diff.first, offset + diff.end);
}

#if SNESDS_VIDEO_MODE3
// SNES 8bpp tile -> DS 8bpp (16 uint32, byte = pixel). Words 0-7 hold planes 0 and 1,
// words 8-15 planes 2 and 3, and so on. The pixel indexes CGRAM directly.
static void ConvertTile8(uint32_t *dst, const uint16_t *vram, uint32_t w)
{
    for (unsigned r = 0; r < 8; r++) {
        uint32_t lo = 0, hi = 0;
        for (int pair = 3; pair >= 0; pair--) {
            const uint16_t a = vram[(w + (unsigned)pair * 8u + r) & 0x7fffu];
            const uint8_t p0 = a & 0xff, p1 = a >> 8;
            lo = lo << 2 | s_byte_lut[0][p0] | s_byte_lut[0][p1] << 1;
            hi = hi << 2 | s_byte_lut[1][p0] | s_byte_lut[1][p1] << 1;
        }
        dst[r * 2] = lo;
        dst[r * 2 + 1] = hi;
    }
}

// An 8bpp layer uses the BG3 staging area: 1024 tiles fill its 64 KiB. As in
// StageTile2, `fresh` writes without comparing against the published bytes.
static void StageTile8(unsigned slot, const uint16_t *vram, unsigned w, bool fresh)
{
    const unsigned offset = slot * 16;
    uint32_t *dst = s_bg3_tile_stage + offset;
    if (fresh) {
        ConvertTile8(dst, vram, w);
        MarkWords(&s_bg3_upload, offset, offset + 16);
        return;
    }
    uint32_t tile[16];
    ConvertTile8(tile, vram, w);
    const UploadSpan diff = ChangedWords(dst, tile, 16);
    if (diff.end == diff.first) return;
    memcpy(dst, tile, sizeof tile);
    MarkWords(&s_bg3_upload, offset + diff.first, offset + diff.end);
}
#endif

// Convert the `count` tiles of a window whose VRAM changed (all of them if it moved).
// bpp 2 converts to 8bpp tiles; bpp 4 to 4bpp. bpp 8 (Mode 3) stays 8bpp in the BG3 stage.
#if defined(SNESDS_SCANOUT_ITCM) && SNESDS_SCANOUT_ITCM && !SNESDS_ITCM_EXECUTOR
__attribute__((section(".itcm.SyncWindow"), long_call))
#endif
static void SyncWindow(TileWindow *win, uint32_t base_word, int bpp, int count,
                       volatile uint32_t *ds_tiles, bool obj_layout, bool opaque_zero)
{
#ifdef SNESDS_FULL_SYNC  // debugging: reconvert every tile every frame
    const bool full = true;
#else
    const bool full = win->bpp != bpp || win->base_word != base_word || win->opaque_zero != opaque_zero;
#endif
#if SNESDS_VIDEO_MODE3 && !SNESDS_VIDEO_SPARSE_UPDATES
    // The staged 8bpp bytes stay comparable when only the source address moves.
    const bool fresh = full && (win->bpp != bpp || win->opaque_zero != opaque_zero);
#endif
    win->bpp = (uint8_t)bpp;
    win->base_word = base_word;
    win->opaque_zero = opaque_zero;
#if SNESDS_VIDEO_BG_STAGE_D
    WordUpdates *text = NULL;
    if (bpp == 4 && (win == &s_bg_win[0] || win == &s_bg_win[1] || win == &s_bg2_band_win)) {
        const unsigned layer = win == &s_bg2_band_win ? kTextBand : (unsigned)(win == &s_bg_win[1]);
        ds_tiles = TextStage(layer);
        text = &s_text_upload[layer];
    }
#endif
    const uint32_t words_per_tile = bpp * 4u;
    const unsigned tile_shift = (unsigned)__builtin_ctz(words_per_tile);  // bpp is 2, 4 or 8
    const uint16_t *vram = g_snes->ppu->vram;
    for (int n = 0; n < count; n++) {
        const uint32_t w = base_word + n * words_per_tile;
        if (!full && !BlockDirty(w)) {
            // Nothing in this 256-word block changed: jump to the first tile past it.
            const uint32_t next = (w | 255u) + 1u;
            n = (int)((next - base_word + words_per_tile - 1u) >> tile_shift) - 1;
            continue;
        }
        if (!full && !ChunkDirty(w) && !(bpp == 4 && ChunkDirty(w + 8))
#if SNESDS_VIDEO_MODE3 && !SNESDS_VIDEO_SPARSE_UPDATES
            && !(bpp == 8 && (ChunkDirty(w + 8) || ChunkDirty(w + 16) || ChunkDirty(w + 24)))
#endif
            ) continue;
        // OBJ: SNES name n is row n>>4, column n&15 of a 16x16 grid -> DS 32-wide grid.
        const int slot = obj_layout ? ((n >> 4) * 32 + (n & 15)) : n;
        if (bpp == 2) {
            StageTile2(ds_tiles, slot, vram, w, opaque_zero, full);
#if SNESDS_VIDEO_MODE3 && !SNESDS_VIDEO_SPARSE_UPDATES
        } else if (bpp == 8) {
            StageTile8((unsigned)slot, vram, w, fresh);
#endif
        } else if (obj_layout && !full) {
            uint32_t tile[8];
            PackTile4(tile, vram, w, s_planar_lut);
            uint32_t *dst = (uint32_t *)ds_tiles + slot * 8;
            if (!memcmp(dst, tile, sizeof tile)) continue;
            memcpy(dst, tile, sizeof tile);
        } else {
            PackTile4(ds_tiles + slot * 8, vram, w, s_planar_lut);
#if SNESDS_VIDEO_BG_STAGE_D
            if (text) MarkWords(text, slot * 8, slot * 8 + 8);
#endif
        }
        if (obj_layout) {
            const unsigned window = win - s_obj_win;
            ObjChanged *changes = &s_obj_changes[window >> 1];
            changes->rows |= 1u << (n >> 4);
            changes->tiles[n >> 4] |= 1u << ((n & 15) + (window & 1u) * 16u);
        }
        g_snesds_video_hw_stats.tiles_converted++;
    }
}

static void BuildLuts(void)
{
    for (int b = 0; b < 256; b++) {
        uint32_t v = 0;
        for (int x = 0; x < 8; x++)
            v |= ((b >> (7 - x)) & 1u) << (4 * x);
        s_planar_lut[b] = v;
        s_map_hi_lut[b] = (uint8_t)((b & 3) | ((b >> 6) & 1) << 2 | ((b >> 7) & 1) << 3 |
                                    ((b >> 2) & 7) << 4);
        uint32_t lo = 0, hi = 0;
        for (int x = 0; x < 4; x++) {
            lo |= ((b >> (7 - x)) & 1u) << (8 * x);
            hi |= ((b >> (3 - x)) & 1u) << (8 * x);
        }
        s_byte_lut[0][b] = lo;
        s_byte_lut[1][b] = hi;
    }
}

// ---- Layers ----

// SNES mode 7 -> DS affine BG3. The SNES map (low bytes of VRAM words 0..0x3fff,
// 128x128) and 256 8bpp tiles (high bytes) match the DS 128x128 rotation BG layout
// byte for byte, so conversion de-interleaves 16-byte chunks.
_Static_assert(sizeof s_subtract_stage == 2 * kMode7PlaneBytes,
               "Mode 7 staging uses the inactive subtract-map staging area");

#if SNESDS_VIDEO_SPARSE_UPDATES
static void StageMode7(bool full)
{
    const uint16_t *vram = g_snes->ppu->vram;
    uint32_t *map = (uint32_t *)(void *)s_subtract_stage;
    uint32_t *tiles = map + kMode7PlaneBytes / sizeof *map;
    g_snesds_video_hw_stats.tiles_converted +=
        CollectMode7(s_m7_upload, vram, g_sr_ppu_vram_dirty, map, tiles, full);
    for (unsigned plane = 0; plane < 2; ++plane) {
        const PlaneUpdates *p = &s_m7_upload[plane];
        uint8_t *stage = (uint8_t *)s_subtract_stage + plane * kMode7PlaneBytes;
        for (unsigned i = 0; i < p->count; ++i) {
            const unsigned first = p->ranges[i].first, size = p->ranges[i].end - first;
            // Short spans stay on the CPU, so they need no DMA flush.
            if (size >= kSmallUpload) DC_FlushRange(stage + first, size);
        }
    }
}
#else
static void StageMode7(bool full)
{
    const uint16_t *vram = g_snes->ppu->vram;
    uint32_t *map = (uint32_t *)(void *)s_subtract_stage;
    uint32_t *tiles = map + kMode7PlaneBytes / sizeof *map;
    for (uint32_t chunk = 0; chunk < 2048; chunk++) {
        if (!full) {
            // A clean word is 32 clean chunks: most frames change none of the 2048.
            const uint32_t dirty = g_sr_ppu_vram_dirty[chunk >> 5];
            if (!(chunk & 31u) && dirty == 0u) { chunk += 31u; continue; }
            if (!((dirty >> (chunk & 31u)) & 1u)) continue;
        }
        if (!s_m7_upload.end) s_m7_upload.first = (uint16_t)(chunk * 8);
        s_m7_upload.end = (uint16_t)((chunk + 1u) * 8);
        const uint16_t *v = &vram[chunk * 8];
        for (int k = 0; k < 2; k++, v += 4) {
            map[chunk * 2 + k] = (uint32_t)(v[0] & 0xff) | (v[1] & 0xff) << 8 |
                                 (uint32_t)(v[2] & 0xff) << 16 | (uint32_t)(v[3] & 0xff) << 24;
            tiles[chunk * 2 + k] = (uint32_t)(v[0] >> 8) | (v[1] & 0xff00) |
                                   (uint32_t)(v[2] >> 8) << 16 | (uint32_t)(v[3] & 0xff00) << 16;
        }
        g_snesds_video_hw_stats.tiles_converted++;
    }
    if (s_m7_upload.end) {
        const unsigned start = s_m7_upload.first;
        const unsigned bytes = s_m7_upload.end - start;
        DC_FlushRange((uint8_t *)map + start, bytes);
        DC_FlushRange((uint8_t *)tiles + start, bytes);
    }
}
#endif

static void PrepareMode7(const FrameRegs *r, bool full)
{
    StageMode7(full);
    s_layer_cnt[3] = (uint16_t)(BG_RS_128x128 | BG_MAP_BASE(kMapM7 / 2048) |
                                BG_TILE_BASE(kTilesM7 / 16384) | BG_PRIORITY(3) |
                                (PPU_m7largeField(r) ? 0 : BG_WRAP_ON));
}

#if SNESDS_VIDEO_M7_TILE0
enum { kFillMap = 40 * 1024 };
static bool s_fill_map_ready;

// The track's inside span and the existing tint can share the two rectangular
// windows if the tint is wholly on one side of the track mask.
static bool Mode7FillWindows(uint32_t *windows, uint32_t *masks, int left, int right)
{
    const uint32_t grass_bit = 1u << 2;
    const uint16_t tint = (uint16_t)*windows;
    if (*windows >> 16) return false;
    if (tint) {
        const int tint_left = tint >> 8;
        const int tint_right = (tint & 255) ? tint & 255 : 256;
        if (tint_left >= left && tint_right <= right)
            *masks &= ~grass_bit;
        else if (tint_right > left && tint_left < right)
            return false;
    }
    const uint16_t inside = WindowRange((uint8_t)left, (uint8_t)(right - 1));
    *windows = tint | (uint32_t)inside << 16;
    *masks = (*masks & ~0xff00u) | ((0x1fu & ~grass_bit) << 8);
    return true;
}

#if defined(SNESDS_SCANOUT_ITCM) && SNESDS_SCANOUT_ITCM
__attribute__((section(".itcm.PrepareMode7Fill"), long_call, noinline))
#endif
static void PrepareMode7Fill(LineTables *t)
{
    const uint16_t grass = BG_RS_16x16 | BG_MAP_BASE(kFillMap / 2048) |
                           BG_TILE_BASE(kTilesM7 / 16384) | BG_PRIORITY(3) | BG_WRAP_ON;
    bool filled = false;

    for (int k = 0; k < kLines; ++k) {
        uint32_t *track = t->affine[k];
#if !SNESDS_VIDEO_M7_WINDOW
        track[kM7WindowWord] = 0;
#endif
        // The ordinary window DMA channel is unused on affine frames.
        t->window_dma[k] = 0x001f3f3fu;
        const FrameRegs *r = &t->regs[t->src[k]];
        if (!(t->dispcnt[t->raster_dispcnt ? k : 0] & DISPLAY_BG3_ACTIVE) ||
            PPU_mode(r) != 7 || !PPU_m7largeField(r) || !PPU_m7charFill(r)) continue;
        const int x = (int32_t)track[2], y = (int32_t)track[3];
        const int dx = (int16_t)track[0], dy = (int16_t)track[1];
        if ((uint32_t)(x | y | (x + 255 * dx) | (y + 255 * dy)) < kM7Limit) continue;

        int left = 0, right = 256;
        const bool interior = ClipMode7Axis(x, dx, &left, &right) &&
                              ClipMode7Axis(y, dy, &left, &right);
        if (interior && !Mode7FillWindows(&track[kM7WindowWord], &t->window_dma[k], left, right))
            continue;
        if (!filled) {
            if (!t->raster_dispcnt)
                for (int i = 1; i < kLines; ++i) t->dispcnt[i] = t->dispcnt[0];
            if (!t->raster_bgcnt)
                for (int i = 1; i < kLines; ++i) memcpy(t->bgcnt[i], t->bgcnt[0], sizeof t->bgcnt[0]);
            t->raster_dispcnt = t->raster_bgcnt = true;
            filled = true;
        }
        t->dispcnt[k] = (t->dispcnt[k] & ~7u) | 2u | DISPLAY_BG2_ACTIVE;
        if (interior) t->dispcnt[k] |= DISPLAY_WIN1_ON;
        t->bgcnt[k][1] = (t->bgcnt[k][1] & ~(0xffffu | (BG_WRAP_ON << 16))) | grass;
    }
    if (!filled) return;

    Mode7MaskPlan plan = {0};
    for (int k = 0; k < kLines; ++k)
        Mode7RequireMasks(&plan, t->affine[k][kM7WindowWord], t->window_dma[k]);
    const bool varying = (plan.required & plan.forbidden) != 0;
#if SNESDS_SPARSE_AFFINE
    t->fill_mask_dma = varying && !t->raster_scroll;
#endif
    t->fill_words = varying && !t->fill_mask_dma ? kFullFillWords : kFillWords;
    t->fill_masks = 0x001f3f3fu & ~plan.forbidden;
    uint32_t *dst = s_raster[s_back].fill;
    if (t->fill_mask_dma) {
        uint32_t *masks = dst + kFillWords * kRasterRows;
        memcpy(masks, t->window_dma, kLines * sizeof *masks);
        FlushRasterTable(masks, sizeof *masks, true);
    }
    for (int k = 0; k < kLines; ++k, dst += t->fill_words) {
        if (Mode7PrimeFill(t->dispcnt + k, kLines - k)) {
            t->dispcnt[k] = (t->dispcnt[k] & ~7u) | 2u | DISPLAY_BG2_ACTIVE;
            t->bgcnt[k][1] = (t->bgcnt[k][1] & 0xffff0000u) | (grass & ~BG_WRAP_ON);
            dst[0] = dst[1] = dst[3] = 0;
            dst[2] = 128u << 8;
        } else {
            // BG2 samples tile zero at the same texel phase as BG3.
            memcpy(dst, t->affine[k], 4 * sizeof *dst);
        }
        memcpy(dst + 4, t->affine[k], 5 * sizeof *dst);
        if (t->fill_words == kFullFillWords) {
            dst[9] = kLines | kLines << 16;
            dst[10] = t->window_dma[k];
        }
    }
    if (!s_fill_map_ready) {
        // Slot 3 shares this address with a text map on non-affine frames.
        // Stage it for VBlank and invalidate the previous map's cache key.
        memset(s_map_stage[3], 0, 256);
        MarkWords(&s_map_upload[3], 0, 64);
        s_map_key[3] = 0;
        s_fill_map_ready = true;
    }
#if SNESDS_VIDEO_M7_WINDOW
    if (t->use_m7_window) s_bldcnt |= BLEND_SRC_BG2;
#endif
}
#endif

typedef struct {
    uint32_t map_word;
    int blocks, size;
} MapGeom;

static MapGeom LayerGeom(const FrameRegs *r, int layer)
{
#if defined(SR_PPU_VIEWS_VERSION)
    const SrTileMap m = sr_ppu_map(r->bgXsc[layer]);
    MapGeom g = {m.base, m.pages, m.shape};
#else
    MapGeom g = {PPU_bgTilemapAdr(r, layer) & 0x7fffu, 1, 0};
    g.size = (PPU_bgTilemapWider(r, layer) ? 1 : 0) | (PPU_bgTilemapHigher(r, layer) ? 2 : 0);
    g.blocks = g.size == 3 ? 4 : (g.size ? 2 : 1);
#endif
    return g;
}

static bool MapDirty(const MapGeom *g)
{
    for (uint32_t w = 0; w < (uint32_t)g->blocks * 1024; w += 256)  // maps are 1K-word aligned
        if (BlockDirty(g->map_word + w)) return true;
    return false;
}

static bool Opaque4bppTile(const uint16_t *vram, unsigned addr)
{
    for (unsigned y = 0; y < 8; ++y) {
        const unsigned planes = vram[(addr + y) & 0x7fffu] | vram[(addr + y + 8u) & 0x7fffu];
        if (((planes | (planes >> 8)) & 255u) != 255u) return false;
    }
    return true;
}

// Subscreen BG2 and the fixed-colour backdrop are visible on the DS main engine.
// They can act purely as blend operands when the main BG1 covers the viewport.
static bool OpaqueMainBg(const FrameRegs *r, const MapGeom *g, uint32_t scroll)
{
    const uint16_t *vram = g_snes->ppu->vram;
    const unsigned tile_base = PPU_bgTileAdr(r, 0);
    const unsigned x = scroll & 0x3ffu, y = scroll >> 16;
    const unsigned last_x = (x + 255) >> 3, last_y = (y + kLines - 1) >> 3;
    uint32_t checked[32] = {0};
    for (unsigned ty = y >> 3; ty <= last_y; ty++) {
        const unsigned bottom = (g->size & 2) && (ty & 32u)
            ? (g->size & 1 ? 2048u : 1024u) : 0;
        const unsigned row = g->map_word + bottom + (ty & 31u) * 32u;
        for (unsigned tx = x >> 3; tx <= last_x; tx++) {
            const unsigned right = (g->size & 1) && (tx & 32u) ? 1024u : 0;
            const unsigned tile = vram[(row + right + (tx & 31u)) & 0x7fffu] & 0x3ffu;
            const unsigned bit = 1u << (tile & 31u);
            if (checked[tile >> 5] & bit) continue;
            checked[tile >> 5] |= bit;
            if (!Opaque4bppTile(vram, tile_base + tile * 16u)) return false;
        }
    }
    return true;
}

#ifdef SNESDS_GPU_COMPOSITE
// The GPU produces the subscreen BG1 as an opaque DS BG0. DS BG2 (SNES BG3)
// supplies the main operand, using CGRAM[0] for its ordinarily transparent
// texels. BG2 and OBJ use their normal 2D priorities above the blend pair.
static bool GpuCompositeEligible(const LineTables *t, const MapGeom *g)
{
    if (g->size == 3 || s_gpu_cgram_start != g_sr_ppu_cgram_gen)
        return false;
    const FrameRegs *first = &t->regs[0];
    for (int y = 0; y < kLines; ++y) {
        if (t->src[y] != y) continue;
        const FrameRegs *r = &t->regs[y];
        if (r->bgmode != 1 || r->inidisp != 15 || r->mosaic || (r->setini & 9u) ||
            r->screenEnabled[0] != 0x16 || r->screenEnabled[1] != 1 ||
            r->screenWindowed[0] || r->screenWindowed[1] ||
            r->cgadsub != 0x24 || r->cgwsel != 2 ||
            r->bgTileAdr != first->bgTileAdr ||
            memcmp(r->bgXsc, first->bgXsc, sizeof r->bgXsc))
            return false;
    }
    return true;
}

static bool PrepareGpuTexture(const FrameRegs *r, const MapGeom *g, const Ppu *ppu)
{
    const uint32_t tile_base = PPU_bgTileAdr(r, 0);
    const uint32_t key = (tile_base >> 12) | (g->map_word >> 2) | ((uint32_t)g->size << 16);
    bool dirty = !s_gpu_texture_valid || s_gpu_texture_key != key || MapDirty(g);
    for (unsigned w = 0; !dirty && w < 16 * 1024; w += 256)
        dirty = BlockDirty(tile_base + w) != 0;
    if (!dirty) return true;

    s_gpu_texture_valid = false;
    // Retire the previous GPU frame before mapping its texture for CPU writes.
    if (s_gpu_front) return false;
    if (!s_gpu_ready) {
        if (!glInit()) return false;
        glViewport(0, 0, 255, 191);
        glMatrixMode(GL_PROJECTION);
        glLoadIdentity();
        glMatrixMode(GL_MODELVIEW);
        glLoadIdentity();
        glClearColor(0, 0, 0, 0);
        glClearDepth(0x7fff);
        glEnable(GL_TEXTURE_2D);
        s_gpu_ready = true;
    }

    vramSetBankD(VRAM_D_LCD);
    volatile uint32_t *dst = (volatile uint32_t *)VRAM_D;
    const unsigned width = 32u << (g->size & 1);
    const unsigned height = 32u << (g->size >> 1);
    for (unsigned ty = 0; ty < height; ++ty) {
        const unsigned bottom = ty >= 32 ? width * 32 : 0;
        for (unsigned tx = 0; tx < width; ++tx) {
            const unsigned map = g->map_word + bottom + ((ty & 31u) * 32) +
                                 (tx >= 32 ? 1024 : 0) + (tx & 31u);
            const uint16_t e = ppu->vram[map & 0x7fffu];
            uint32_t tile[8];
            PackTile4(tile, ppu->vram, tile_base + (e & 1023u) * 16u, s_planar_lut);
            const unsigned palette = (e >> 6) & 0x70u;
            volatile uint32_t *out = dst + ty * width * 16 + tx * 2;
            for (unsigned y = 0; y < 8; ++y, out += width * 2) {
                const uint32_t packed = tile[y ^ (e & 0x8000u ? 7u : 0u)];
                uint32_t words[2] = {0, 0};
                for (unsigned x = 0; x < 8; ++x) {
                    const unsigned n = (packed >> ((x ^ (e & 0x4000u ? 7u : 0u)) * 4)) & 15u;
                    words[x >> 2] |= (n ? palette | n : 0u) << ((x & 3u) * 8);
                }
                out[0] = words[0];
                out[1] = words[1];
            }
        }
    }
    vramSetBankD(VRAM_D_TEXTURE_SLOT0);
    s_gpu_texture_valid = true;
    s_gpu_texture_key = key;
    return true;
}

static void GpuQuad(int top, int bottom, int z, int u, int v)
{
    const int y0 = 4096 - (top * 8192 + 96) / 192;
    const int y1 = 4096 - (bottom * 8192 + 96) / 192;
    glTexCoord2t16(u * 16, v * 16);
    glVertex3v16(-4096, y0, z);
    glTexCoord2t16((u + 256) * 16, v * 16);
    glVertex3v16(4096, y0, z);
    glTexCoord2t16((u + 256) * 16, (v + bottom - top) * 16);
    glVertex3v16(4096, y1, z);
    glTexCoord2t16(u * 16, (v + bottom - top) * 16);
    glVertex3v16(-4096, y1, z);
}

static void BuildGpuPlane(const LineTables *t, const MapGeom *g)
{
    // The 3D tile texture and its 128-entry palette use the base of D and G.
    // Prepare can run while the previous texture is being read; palette changes
    // are committed in VBlank with the other 2D palettes.
    glPolyFmt(POLY_CULL_NONE | POLY_ALPHA(31));
    GFX_TEX_FORMAT = 0;
    glBegin(GL_QUADS);
    for (int y = 0, end; y < kLines; y = end) {
        const uint16_t fixed = t->regs[t->src[y]].fixedColor;
        for (end = y + 1; end < kLines && t->regs[t->src[end]].fixedColor == fixed; ++end) {}
        glColor(fixed);
        GpuQuad(y, end, 2048, 0, 0);
    }
    glEnd();

    const unsigned us = 5u + (g->size & 1), vs = 5u + (g->size >> 1);
    const unsigned umask = (8u << us) - 1, vmask = (8u << vs) - 1;
    GFX_PAL_FORMAT = 0;
    GFX_TEX_FORMAT = (us << 20) | (vs << 23) | ((unsigned)GL_RGB256 << 26) |
                     GL_TEXTURE_WRAP_S | GL_TEXTURE_WRAP_T | GL_TEXTURE_COLOR0_TRANSPARENT;
    glColor(RGB15(31, 31, 31));
    glBegin(GL_QUADS);
    for (int y = 0, end; y < kLines; y = end) {
        const uint32_t scroll = t->scroll[t->src[y]][0];
        for (end = y + 1; end < kLines && t->scroll[t->src[end]][0] == scroll; ++end) {}
        GpuQuad(y, end, 0, scroll & umask, ((scroll >> 16) + y) & vmask);
    }
    glEnd();
}
#endif

static bool TileEmpty(uint32_t base_word, int bpp, int n)
{
    const uint16_t *vram = g_snes->ppu->vram;
    const uint32_t w = base_word + (uint32_t)n * bpp * 4u;
    for (int i = 0; i < bpp * 4; i++)
        if (vram[(w + i) & 0x7fffu]) return false;
    return true;
}

// Count high/low-priority tiles in a layer's map, skipping its empty tile. Cached until
// the map or the empty tile changes.
static void ScanLayer(const FrameRegs *r, int layer, int bpp, const MapGeom *g, bool map_changed)
{
    LayerScan *sc = &s_scan[layer];
    const uint32_t base = PPU_bgTileAdr(r, layer);
    const uint32_t key = g->map_word | (uint32_t)g->blocks << 16 | 1u << 31;
    bool full = sc->key != key;
    if (sc->empty < 0 || !TileEmpty(base, bpp, sc->empty)) {
        int empty = -1;
        for (int n = 0; n < 1024 && empty < 0; n++)
            if (TileEmpty(base, bpp, n)) empty = n;
        full |= empty != sc->empty;
        sc->empty = empty;
    }
    const uint16_t *vram = g_snes->ppu->vram;
    uint16_t *shadow = s_map_shadow[layer];
    const int n = g->blocks * 1024;
    if (full) {
        sc->key = key;
        sc->count[0] = sc->count[1] = 0;
#if SNESDS_VIDEO_SPARSE_UPDATES
        memset(sc->referenced, 0, sizeof sc->referenced);
        if (sc->empty >= 0) sc->referenced[sc->empty >> 5] |= 1u << (sc->empty & 31);
#endif
        for (int i = 0; i < n; i++) {
            const uint16_t e = vram[(g->map_word + i) & 0x7fffu];
            shadow[i] = e;
#if SNESDS_VIDEO_SPARSE_UPDATES
            sc->referenced[(e >> 5) & 31] |= 1u << (e & 31);
#endif
            if ((int)(e & 0x3ff) != sc->empty) sc->count[(e >> 13) & 1]++;
        }
        return;
    }
    if (!map_changed) return;
    // Same map and empty tile: adjust the counts for the entries that changed.
    for (int i = 0; i < n; i += 8) {
        if (!(i & 255) && !BlockDirty(g->map_word + i)) { i += 248; continue; }
        if (!ChunkDirty(g->map_word + i)) continue;
        for (int j = i; j < i + 8; j++) {
            const uint16_t e = vram[(g->map_word + j) & 0x7fffu], o = shadow[j];
            if (e == o) continue;
            shadow[j] = e;
#if SNESDS_VIDEO_SPARSE_UPDATES
            sc->referenced[(e >> 5) & 31] |= 1u << (e & 31);
#endif
            if ((int)(o & 0x3ff) != sc->empty) sc->count[(o >> 13) & 1]--;
            if ((int)(e & 0x3ff) != sc->empty) sc->count[(e >> 13) & 1]++;
        }
    }
}

#if SNESDS_VIDEO_SPARSE_UPDATES
// The SNES address space wraps. A nominal 1024-tile range can overlap
// the Mode 7 map, OBJ data or another layer's map. Only synchronize tiles
// reachable from a map. A newly referenced tile may have changed while
// hidden, so initialize it even when its dirty bits are clear this frame.
static uint32_t s_synced_tiles[3][32];
#ifndef SNESDS_RASTER_COMPOSITE
static InactiveTextPage s_idle_text;
#endif
// A hidden tile needs a fresh conversion when it returns. Its previous
// decoded bytes are still valid for comparison until the window changes.
static uint32_t s_staged_bg3[32];

static void SyncMappedTiles(int layer, unsigned base, unsigned bpp,
                            volatile uint32_t *tiles, bool opaque_zero, bool shared, bool all_tiles)
{
    TileWindow *win = &s_bg_win[layer];
    const bool full = win->bpp != bpp || win->base_word != base || win->opaque_zero != opaque_zero;
#if SNESDS_VIDEO_MODE3
    // A double-buffered 8bpp layer alternates between two sources. The stage
    // still holds the published bytes, so compare instead of uploading every tile.
    const bool format = win->bpp != bpp || win->opaque_zero != opaque_zero;
#endif
    *win = (TileWindow){base, bpp, opaque_zero};
    const uint16_t *vram = g_snes->ppu->vram;
    for (unsigned group = 0; group < 32; ++group) {
        uint32_t needed = all_tiles ? UINT32_MAX : s_scan[layer].referenced[group];
        if (shared) needed |= s_scan[1].referenced[group];
        const uint32_t synced = full ? 0 : s_synced_tiles[layer][group];
        s_synced_tiles[layer][group] = needed;
        uint32_t staged = 0;
        if (bpp == 2) {
            staged = full ? 0 : s_staged_bg3[group];
            s_staged_bg3[group] = staged | needed;
        }
#if SNESDS_VIDEO_MODE3
        else if (bpp == 8) {
            staged = format ? 0 : s_staged_bg3[group];
            s_staged_bg3[group] = staged | needed;
        }
#endif
        const unsigned start = base + group * bpp * 128;
        uint32_t pending = PendingTiles(g_sr_ppu_vram_dirty, start, bpp, needed, synced);
        for (; pending; pending &= pending - 1) {
            const unsigned n = 32 * group + __builtin_ctz(pending);
            const unsigned w = base + n * bpp * 4;
            if (bpp == 2) StageTile2(tiles, n, vram, w, opaque_zero, !(staged & (1u << (n & 31))));
#if SNESDS_VIDEO_MODE3
            else if (bpp == 8) StageTile8(n, vram, w, !(staged & (1u << (n & 31))));
#endif
            else PackTile4(tiles + n * 8, vram, w, s_planar_lut);
            ++g_snesds_video_hw_stats.tiles_converted;
        }
    }
}
#endif

// The high-priority tiles stay on the layer's DS BG. When low_bg names a second DS
// BG, it holds the low-priority tiles and both maps use the empty tile for gaps.
static void PrepareBg(const FrameRegs *r, int layer, int bpp, const MapGeom *g, bool map_changed,
                      int low_bg, bool opaque_zero, bool common_tiles)
{
    const bool split = low_bg >= 0;
    const int empty = s_scan[layer].empty;
    // Reconvert (and re-upload) the map only if it moved, resized, split, or changed.
    // Keep geometry, split state, empty tile and split-layer owner in distinct
    // fields. Losing a split must rebuild the primary map with its low tiles.
    const uint32_t key = g->map_word | (uint32_t)g->size << 15 | (uint32_t)split << 17 |
                         (uint32_t)(empty + 1) << 18 | 1u << 31;
    const uint32_t low_key = key | (uint32_t)(layer + 1) << 29;
    const bool rebuild = s_map_key[layer] != key || (split && s_map_key[low_bg] != low_key);
    if (rebuild || map_changed) {
        // On a stable mapping either half of a priority split may be unchanged.
        const uint8_t *hi = s_map_hi_lut;
        const uint16_t *vram = g_snes->ppu->vram;
        uint16_t *dst = s_map_stage[layer], *low = split ? s_map_stage[low_bg] : NULL;
        const uint16_t blank = (uint16_t)(empty < 0 ? 0 : empty);
        const int n = g->blocks * 1024;
        if (rebuild) {
            MarkWords(&s_map_upload[layer], 0, n / 2);
            if (split) MarkWords(&s_map_upload[low_bg], 0, n / 2);
        }
        for (int i = 0; i < n; i += 8) {
            if (!rebuild) {
                if (!(i & 255) && !BlockDirty(g->map_word + i)) { i += 248; continue; }
                if (!ChunkDirty(g->map_word + i)) continue;
            }
            for (int j = i; j < i + 8; j++) {
                const uint16_t e = vram[(g->map_word + j) & 0x7fffu];
                const uint16_t ds = (uint16_t)((e & 0xff) | hi[e >> 8] << 8);
                const bool high = !split || (e & 0x2000);
                StageMapEntry(&s_map_upload[layer], dst, j, high ? ds : blank, rebuild);
                if (split) StageMapEntry(&s_map_upload[low_bg], low, j, high ? blank : ds, rebuild);
            }
        }
        s_map_key[layer] = key;
        if (split) s_map_key[low_bg] = low_key;
        g_snesds_video_hw_stats.maps_converted++;
    }
    const int owner = layer == 1 && common_tiles ? 0 : layer;
    unsigned chars = kCharBase[owner];
#if SNESDS_VIDEO_SPARSE_UPDATES && !defined(SNESDS_RASTER_COMPOSITE)
    if (s_tables[s_back].text_spare == owner + 1) chars = kTilesM7 / 16384;
#endif
#if SNESDS_VIDEO_MODE3
    // Mode 3's 8bpp BG1 borrows BG3's staging area. Each one invalidates the other's copy.
    const bool staged = layer == 2 || bpp == 8;
    if (staged) ReleaseTilt();
    if (bpp == 8) {
        chars = kCharBase[2];
        s_bg_win[2].bpp = 0;
    } else if (layer == 2 && s_bg_win[0].bpp == 8) {
        s_bg_win[0].bpp = 0;
    }
#else
    const bool staged = layer == 2;
    if (staged) ReleaseTilt();
#endif
    volatile uint32_t *tiles = staged ? s_bg3_tile_stage :
        (volatile uint32_t *)((uint8_t *)BG_GFX + chars * 16384u);
#if SNESDS_VIDEO_SPARSE_UPDATES
    if (layer == 1 && common_tiles) {
        s_bg_win[1].bpp = 0; // Refresh its independent copy when the sources diverge.
    } else {
        SyncMappedTiles(layer, PPU_bgTileAdr(r, layer), bpp, tiles,
                        opaque_zero, layer == 0 && common_tiles,
                        !s_scan[layer].key || PPU_bigTiles(r, layer));
    }
#else
    SyncWindow(&s_bg_win[layer], PPU_bgTileAdr(r, layer), bpp, 1024,
               tiles, false, opaque_zero);
#endif
    static const uint16_t kSize[4] = {BG_32x32, BG_64x32, BG_32x64, BG_64x64};
    const uint16_t common = (uint16_t)(kSize[g->size] | BG_TILE_BASE(chars) |
                                       (bpp == 4 ? BG_COLOR_16 : BG_COLOR_256));
    s_layer_cnt[layer] = (uint16_t)(common | BG_MAP_BASE(kMapOffset[layer] / 2048));
    if (split) s_layer_cnt[low_bg] = (uint16_t)(common | BG_MAP_BASE(kMapOffset[low_bg] / 2048));
}

#if SNESDS_VIDEO_MODE2_TILT
// ---- Mode 2 tilt ----
// A tilted BG2 shows on DS BG3 as an extended affine layer: 256-colour tiles and a
// 64x64 map of 16-bit entries, stored row by row. Each screen column reads the map at
// a height proportional to its x, and each line starts at a column proportional to its
// y: a turn by a few degrees without HBlank work. A tile's pixels hold their CGRAM
// index, so colour changes need no work here. The map and tiles sit in the areas of
// DS BG3's text map and of SNES BG3's tiles, both unused in a Mode 2 frame. They are
// staged the first time the layer tilts. From then on the affine layer also shows it
// level, with the same pixels as the text layer, until other graphics need the space.
static struct {
    uint32_t key, rejected;  // layer source staged, and the last one that cannot be
    MapGeom geom;
    uint32_t base, tiles[32];  // SNES tile address and the tiles the map uses
} s_tilt;

// SNES 4bpp tile -> DS 8bpp, 16 * palette + colour with colour 0 transparent.
static void ConvertTile4To8(uint32_t *dst, const uint16_t *vram, uint32_t w, unsigned palette)
{
    const uint16_t *tile = vram + (w & 0x7fffu);
    for (unsigned r = 0; r < 8; ++r) {
        const unsigned a = tile[r], b = tile[8 + r];
        for (unsigned half = 0; half < 2; ++half) {
            const uint32_t *lut = s_byte_lut[half];
            const uint32_t v = lut[a & 255u] | lut[a >> 8] << 1 | lut[b & 255u] << 2 | lut[b >> 8] << 3;
            const uint32_t solid = (v | v >> 1 | v >> 2 | v >> 3) & 0x01010101u;
            dst[r * 2 + half] = v | solid * (palette << 4);
        }
    }
}

#if SNESDS_VIDEO_TILT_COPIES
static TileCopies s_tilt_copies;
#endif

// False if the map draws one tile in two palettes, since the tile holds its palette, and
// there is no room for a copy.
static bool StageTilt(const MapGeom *g, uint32_t base)
{
    const uint16_t *vram = g_snes->ppu->vram;
    uint8_t palette[1024];
    memset(palette, 0xff, sizeof palette);
    // Both stages lose their owners' contents.
    s_map_key[3] = 0;
    s_bg_win[2].bpp = 0;
    if (s_bg_win[0].bpp == 8) s_bg_win[0].bpp = 0;
    memset(s_tilt.tiles, 0, sizeof s_tilt.tiles);
#if SNESDS_VIDEO_TILT_COPIES
    memset(&s_tilt_copies, 0, sizeof s_tilt_copies);
    // The copies take what the map leaves free, so collect its tiles first.
    for (unsigned k = 0; k < 4; ++k) {
        if (k & ~(unsigned)g->size) continue;
        const unsigned screen = (k & 1u ? 1024u : 0) + (k & 2u ? (g->size & 1 ? 2048u : 1024u) : 0);
        for (unsigned i = 0; i < 1024; ++i) {
            const unsigned n = vram[(g->map_word + screen + i) & 0x7fffu] & 0x3ffu;
            s_tilt.tiles[n >> 5] |= 1u << (n & 31u);
        }
    }
    uint32_t staged[32];
    memcpy(staged, s_tilt.tiles, sizeof staged);
#else
    const uint32_t *const staged = s_tilt.tiles;
#endif
    uint16_t *map = s_map_stage[3];
    for (unsigned y = 0; y < 64; ++y) {
        const unsigned bottom = (g->size & 2) && (y & 32u) ? (g->size & 1 ? 2048u : 1024u) : 0;
        for (unsigned x = 0; x < 64; ++x) {
            const unsigned right = (g->size & 1) && (x & 32u) ? 1024u : 0;
            const uint16_t e = vram[(g->map_word + bottom + right + (y & 31u) * 32u + (x & 31u)) & 0x7fffu];
            const unsigned p = e >> 10 & 7u;
            unsigned n = e & 0x3ffu;
            if (palette[n] != p && palette[n] != 0xff) {
#if SNESDS_VIDEO_TILT_COPIES
                bool added;
                const int copy = TileCopy(&s_tilt_copies, s_tilt.tiles, n, p, &added);
                if (copy < 0) return false;
                if (added) {
                    staged[copy >> 5] |= 1u << (copy & 31);
                    ConvertTile4To8(s_bg3_tile_stage + copy * 16, vram, base + n * 16, p);
                }
                n = (unsigned)copy;
#else
                return false;
#endif
            } else if (palette[n] != p) {
                palette[n] = (uint8_t)p;
                s_tilt.tiles[n >> 5] |= 1u << (n & 31u);
                ConvertTile4To8(s_bg3_tile_stage + n * 16, vram, base + n * 16, p);
            }
            *map++ = (uint16_t)(n | (e >> 4 & 0xc00u));  // the flips move to bits 10 and 11
        }
    }
    s_bg3_upload.count = s_map_upload[3].count = 0;
    for (unsigned group = 0; group < 32; ++group)
        MarkMask(&s_bg3_upload, staged[group], group * 512u, 16);
    MarkWords(&s_map_upload[3], 0, sizeof s_map_stage[3] / 4);
    s_tilt.geom = *g;
    s_tilt.base = base;
    s_map_key[3] = kTiltMapKey;
    ++g_snesds_video_hw_stats.tilt_stages;
    return true;
}

// BG2 must be on from DS line 0 to a last line: the DS may not step the origin of an
// affine background on lines that do not show it. Returns the number of lines, 0 = other.
static int TiltLines(const LineTables *t)
{
    int lines = 0;
    for (int k = 0; k < kLines; ++k) {
        const FrameRegs *r = &t->regs[t->src[k]];
        if (PPU_forcedBlank(r) || !(r->screenEnabled[0] & 2u)) continue;
        if (lines != k) return 0;
        ++lines;
    }
    return lines;
}

// Whether this frame shows BG2 on DS BG3. Call with the frame's complete dirty bits.
static bool PrepareTilt(LineTables *t, const FrameRegs *r, const MapGeom *g, bool available)
{
    if (s_map_key[3] == kTiltMapKey) {
        bool changed = MapDirty(&s_tilt.geom);
        for (unsigned group = 0; group < 32 && !changed; ++group)
            changed = PendingTiles(g_sr_ppu_vram_dirty, s_tilt.base + group * 512u, 4,
                                   s_tilt.tiles[group], s_tilt.tiles[group]) != 0;
        if (changed) ReleaseTilt();
    }
    if (!available || t->tilt.seen != 1) return false;
    const uint32_t base = PPU_bgTileAdr(r, 1);
    const uint32_t key = g->map_word | (uint32_t)g->size << 15 | (base >> 12) << 17 | 1u << 31;
    if (s_map_key[3] != kTiltMapKey || s_tilt.key != key) {
        // A registered hook can move a level background between publications too.
        if (!t->tilt.columns.step
#if SNESDS_3D_REFRESH
            && !(s_3d_refresh && t->use_game3d)
#endif
        ) return false;
        if (s_tilt.rejected == key && !MapDirty(g)) return false;
    }
    const int lines = TiltLines(t);
    if (!lines || !Mode2FitLines(t->src, (const uint32_t (*)[4])t->scroll, 1, lines, &t->tilt_lines)) return false;
    if (s_map_key[3] != kTiltMapKey || s_tilt.key != key) {
        s_tilt.key = key;
        s_tilt.rejected = 0;
        if (!StageTilt(g, base)) {
            s_tilt.rejected = key;
            ++g_snesds_video_hw_stats.tilt_rejects;
            return false;
        }
    }
    s_layer_cnt[3] = (uint16_t)(BG_RS_64x64 | BG_WRAP_ON | BG_MAP_BASE(kMapOffset[3] / 2048) |
                                BG_TILE_BASE(kCharBase[2]));
    // The hidden text layer needs no HBlank scroll.
    for (int k = 1; k < kLines; ++k)
        if (t->src[k] == k) t->scroll[k][1] = t->scroll[0][1];
    ++g_snesds_video_hw_stats.tilt_frames;
    return true;
}
#endif

#if SNESDS_VIDEO_MODE0
// ---- Mode 0 ----
// Up to three of Mode 0's 2bpp layers, on DS BG0-2 as 256-colour text layers. Layers with
// the same SNES tile address share one converted set. Colours come from extended
// palettes: DS BG0 and BG2 both read slot 2 (BG0 through its alternate-slot bit), so BG2
// takes palettes 8-15 there, and BG1 reads slot 3.
enum { kM0Layers = 3 };
// The three Mode 0 ranges end at, or begin beyond, the borrowed page.
static const uint32_t kM0TileBase[kM0Layers] = {112 * 1024, 48 * 1024, kBg2BandTiles};
_Static_assert(112 * 1024 + 1024 * 64 == kTilesM7 && kBg2BandTiles + 768 * 64 == 256 * 1024,
               "Mode 0 must leave the spare text page untouched");
static const uint8_t kM0CharBase[kM0Layers] = {7, 3, 13};
static const uint16_t kM0Tiles[kM0Layers] = {1024, 1024, 768};  // 8bpp tiles each area holds
static TileWindow s_m0_win[kM0Layers];
static uint16_t s_m0_ext_stage[2][8 * 4];  // DS BG1 and BG2
static PaletteChanges s_m0_colors[2];
static int s_m0_slots_initialized;
static uint32_t s_m0_pal_key;  // which SNES layers the staged palettes belong to, 0 = none

// Converts the layers `r` shows and returns how many: bg[slot] is the SNES layer on DS BG `slot`.
static int PrepareMode0(const FrameRegs *r, uint8_t bg[kM0Layers])
{
    int count = 0;
    for (int l = 0; l < 4; l++) {
        if (!(r->screenEnabled[0] & (1u << l))) continue;
        if (count == kM0Layers) { g_snesds_video_hw_stats.layer_conflicts++; break; }
        bg[count++] = (uint8_t)l;
    }
    // A new permutation must also relocate cells untouched by the guest.
#if SNESDS_VIDEO_SPLIT_LCD
    static SnesDsTextIndex installed;
    LineTables *pending = &s_tables[s_back];
    if (pending->effect && (count != kM0Layers || (r->bgXsc[bg[0]] & 3) != 3 ||
                            !SharedTextSource(r, bg, count))) pending->effect = NULL;
    // Restore any borrowed cells and tiles on exit, including a switch
    // to ordinary single-screen Mode 0 with the same guest VRAM.
    if (s_front && s_front->effect && !pending->effect) {
        s_m0_win[0].bpp = 0;
        for (int i = 0; i < kM0Layers; ++i) s_map_key[i] = 0;
    }
    if (installed != s_views.text_index) {
        for (int i = 0; i < kM0Layers; ++i) s_map_key[i] = 0;
        installed = s_views.text_index;
    }
#endif
    // One tile area per distinct tile address.
    uint32_t area_base[kM0Layers];
    int areas = 0, area_of[kM0Layers];
    for (int slot = 0; slot < count; slot++) {
        const uint32_t base = PPU_bgTileAdr(r, bg[slot]);
        int a = 0;
        while (a < areas && area_base[a] != base) a++;
        if (a == areas) area_base[areas++] = base;
        area_of[slot] = a;
    }
    for (int a = 0; a < areas; a++) {
        if (a == 0) {
            // This area aliases Mode 1 BG3.
            ReleaseTilt();
            SyncWindow(&s_m0_win[a], area_base[a], 2, kM0Tiles[a],
                       s_bg3_tile_stage, false, false);
        } else {
            SyncWindow(&s_m0_win[a], area_base[a], 2, kM0Tiles[a],
                       (volatile uint32_t *)((uint8_t *)BG_GFX + kM0TileBase[a]), false, false);
        }
    }
    for (int a = areas; a < kM0Layers; a++) s_m0_win[a].bpp = 0;
    // These areas are the Mode 1 layers' too: those convert afresh when they return.
    for (int l = 0; l < kBgCount; l++) s_bg_win[l].bpp = 0;
    if (areas == kM0Layers) s_bg2_band_win.bpp = 0;

    const uint8_t *hi = s_map_hi_lut;
    const uint16_t *vram = g_snes->ppu->vram;
    static const uint16_t kSize[4] = {BG_32x32, BG_64x32, BG_32x64, BG_64x64};
    for (int slot = 0; slot < count; slot++) {
        const MapGeom g = LayerGeom(r, bg[slot]);
        const bool map_changed = MapDirty(&g);
        const uint16_t palette = slot == 2 ? 0x8000u : 0u;
        const uint32_t key = g.map_word | (uint32_t)g.size << 15 | (uint32_t)bg[slot] << 17 | 3u << 30;
        const bool rebuild = s_map_key[slot] != key;
        if (rebuild || map_changed) {
            uint16_t *dst = s_map_stage[slot];
            const int n = g.blocks * 1024;
            if (rebuild) MarkWords(&s_map_upload[slot], 0, n / 2);
            for (int i = 0; i < n; i += 8) {
                if (!rebuild) {
                    if (!(i & 255) && !BlockDirty(g.map_word + i)) { i += 248; continue; }
                    if (!ChunkDirty(g.map_word + i)) continue;
                }
                for (int j = i; j < i + 8; j++) {
                    const uint16_t e = vram[(g.map_word + j) & 0x7fffu];
                    const uint16_t ds = (uint16_t)((e & 0xff) | hi[e >> 8] << 8 | palette);
                    unsigned cell = j;
#if SNESDS_VIDEO_SPLIT_LCD
                    if (s_views.text_index) {
                        unsigned dest = s_views.text_index(bg[slot], j);
                        if ((dest >> 5) == (cell >> 5)) cell = dest;
                        // Sparse spans must be submitted in ascending order.
                        // A permutation can reverse cells, never whole rows.
                        if (!rebuild && dst[cell] != ds) {
                            const unsigned start = ((unsigned)j >> 5) * 16;
                            MarkWords(&s_map_upload[slot], start, start + 16);
                            dst[cell] = ds;
                        }
                        if (!rebuild) continue;
                    }
#endif
                    StageMapEntry(&s_map_upload[slot], dst, cell, ds, rebuild);
                }
            }
            s_map_key[slot] = key;
            g_snesds_video_hw_stats.maps_converted++;
        }
        s_scan[slot].key = 0;  // the Mode 1 priority counts for this DS layer are gone
        s_layer_cnt[slot] = (uint16_t)(kSize[g.size] | BG_TILE_BASE(kM0CharBase[area_of[slot]]) |
                                       BG_COLOR_256 | BG_MAP_BASE(kMapOffset[slot] / 2048) |
                                       (slot < 2 ? BIT(13) : 0));
    }
    return count;
}
#endif

// SNES mode 1 layering, front to back:
//   [BG3 high if BGMODE bit 3] OBJ3 BG1h BG2h OBJ2 BG1l BG2l OBJ1 [BG3 high] OBJ0 BG3l
// The DS draws, per pixel, the BG with the lowest priority value (lowest BG number on a
// tie) and puts an OBJ in front of BGs whose priority value is >= its own. Walk the SNES
// order, opening a new DS level whenever the next item would otherwise draw in front of
// something already placed. Only present items count: a layer half with no visible tiles,
// an OBJ priority no sprite uses.
static Layering s_layering;

static Layering AssignLayering(bool mode2, bool bg3prio, const bool present[3][2], const bool obj_present[4],
                               bool allow_split, bool allow_two_splits, bool record_stats, bool keep_bg1_low)
{
    enum { kLayer3d = 3, kObj = 4 };
    typedef struct { int8_t layer, high; } Slot;  // layer kObj+p = OBJ priority p
    Slot order[12];
    int n = 0;
    // keep_bg1_low (SNESDS_3D_LAYER): the 3D layer takes DS BG0 and its own slot just
    // behind BG1's low half. That half (what the game draws into the picture besides
    // the 3D scene) moves to DS BG3 or BG2, in front of the 3D output. The slot sits
    // between BG2's halves, so a two-half BG2 needs the second split; without it,
    // the 3D layer keeps BG1's level in front of that half.
    keep_bg1_low = keep_bg1_low && allow_split && present[0][0] &&
                   (allow_two_splits || !present[1][0] || !present[1][1]);
#if SNESDS_VIDEO_MODE2 || SNESDS_VIDEO_MODE3
    if (mode2) {
        // Modes 2 and 3: each OBJ priority sits immediately above its matching
        // tile priority: OBJ3, BG1h, OBJ2, BG2h, OBJ1, BG1l, OBJ0, BG2l.
        for (int i = 0; i < 4; ++i) {
            order[n++] = (Slot){kObj + 3 - i, 0};
            order[n++] = (Slot){i & 1, i < 2};
            if (keep_bg1_low && i == 2) order[n++] = (Slot){kLayer3d, 0};
        }
    } else
#endif
    {
        if (bg3prio) order[n++] = (Slot){2, 1};
        order[n++] = (Slot){kObj + 3, 0};
        order[n++] = (Slot){0, 1}; order[n++] = (Slot){1, 1};
        order[n++] = (Slot){kObj + 2, 0};
        order[n++] = (Slot){0, 0};
        if (keep_bg1_low) order[n++] = (Slot){kLayer3d, 0};
        order[n++] = (Slot){1, 0};
        order[n++] = (Slot){kObj + 1, 0};
        if (!bg3prio) order[n++] = (Slot){2, 1};
        order[n++] = (Slot){kObj + 0, 0};
        order[n++] = (Slot){2, 0};
    }

    bool on[12];
    int pos[3][2] = {{-1, -1}, {-1, -1}, {-1, -1}};
    for (int i = 0; i < n; i++) {
        const Slot o = order[i];
        on[i] = o.layer == kLayer3d || (o.layer >= kObj ? obj_present[o.layer - kObj] : present[o.layer][o.high]);
        if (o.layer < kLayer3d) pos[o.layer][o.high] = i;
    }
    // A layer needs splitting if something present sits between its two halves.
    Layering L = {.low_layer = {-1, -1}, .layer3d = -1};
    if (keep_bg1_low) L.low_layer[1] = 0;
    int merge_drop[3] = {-1, -1, -1};  // for unsplit two-half layers: the half not placed
    for (int l = 0; l < 3; l++) {
        if (!present[l][0] || !present[l][1]) continue;
        if (keep_bg1_low && l == 0) continue;  // already split for the 3D layer
        const int a = pos[l][1], b = pos[l][0];
        bool between = false;
        for (int i = a + 1; i < b; i++) between |= on[i];
        if (!between) { merge_drop[l] = 0; continue; }  // place once, at the high slot
        if (allow_split && L.low_layer[1] < 0) { L.low_layer[1] = l; continue; }
        if (allow_two_splits && L.low_layer[1] == 0 && l == 1) {
            // BG2 is free. Preserve the SNES order of the low halves on DS BG2 and BG3.
            L.low_layer[0] = 0;
            L.low_layer[1] = 1;
            continue;
        }
        if (record_stats) g_snesds_video_hw_stats.unsplit_layers++;
        merge_drop[l] = 0;  // keep the high half's position: it usually carries the shapes
    }
#if SNESDS_VIDEO_MODE2_TILT
    // Leave DS BG3, the only affine background, to a tilted BG2. BG1's low
    // half fits DS BG2 as well.
    if (mode2 && allow_two_splits && L.low_layer[0] < 0 && L.low_layer[1] == 0) {
        L.low_layer[0] = 0;
        L.low_layer[1] = -1;
    }
#endif
    int level = 0, max_index = -1;
    bool bg_here = false;
    for (int i = 0; i < n; i++) {
        if (!on[i]) continue;
        const Slot o = order[i];
        if (o.layer >= kObj) {
            if (bg_here) { level++; max_index = -1; bg_here = false; }
            L.obj[o.layer - kObj] = (uint8_t)(level > 3 ? 3 : level);
            continue;
        }
        if (o.layer < kLayer3d && merge_drop[o.layer] == o.high) continue;
        const int low = o.layer < kLayer3d ? LowBg(&L, o.layer) : -1;
        const int index = o.layer == kLayer3d ? 0 : !o.high && low >= 0 ? low : o.layer;
        if (index < max_index) { level++; max_index = -1; }
        if (record_stats && level > 3) g_snesds_video_hw_stats.priority_clamps++;
        const uint8_t ds = (uint8_t)(level > 3 ? 3 : level);
        if (o.layer == kLayer3d) {
            L.layer3d = (int8_t)ds;
            if (index > max_index) max_index = index;
            bg_here = true;
            continue;
        }
        L.bg[o.layer][o.high] = ds;
        if (merge_drop[o.layer] == 0) L.bg[o.layer][0] = ds;  // the merged low half
        if (index > max_index) max_index = index;
        bg_here = true;
    }
    // OBJ priorities nobody uses still need a value: the next one up the order.
    for (int p = 3; p >= 0; p--)
        if (!obj_present[p]) L.obj[p] = p == 3 ? 0 : L.obj[p + 1];
    return L;
}

// Converts the OBJ windows' changed tiles and copies OAM, then takes those windows' dirty
// bits (kept in s_obj_prior) so writes later in this frame stay dirty for the next one.
static void SnapObj(const Ppu *ppu, const FrameRegs *r)
{
    memset(&s_obj_changes[0], 0, sizeof s_obj_changes[0]);
    SyncWindow(&s_obj_win[0], PPU_objTileAdr1(r), 4, 256, s_obj_tile_stage[0], true, false);
    SyncWindow(&s_obj_win[1], PPU_objTileAdr2(r), 4, 256, s_obj_tile_stage[0] + 16 * 8, true, false);
    for (int w = 0; w < 2; w++) {
        uint32_t *bits = &g_sr_ppu_vram_dirty[(s_obj_win[w].base_word & 0x7fffu) >> 8];
        memcpy(s_obj_prior[w], bits, sizeof s_obj_prior[w]);
        memset(bits, 0, sizeof s_obj_prior[w]);
    }
    s_obj_live = 3;
    memcpy(s_oam_snap, ppu->oam, sizeof s_oam_snap);
    memcpy(s_high_snap, ppu->highOam, sizeof s_high_snap);
#if SNESDS_VIDEO_SPLIT_LCD
    if (s_capture_views) {
        memcpy(s_main_cgram, ppu->cgram, sizeof s_main_cgram);
        s_main_gen = g_sr_ppu_cgram_gen;
    }
#endif
    s_obj_regs = *r;
    s_obj_snapped = true;
#if SNESDS_PRESENT_ON_CHANGE
    s_snap_oam_gen = g_sr_ppu_oam_gen;
#endif
#if SNESDS_OBJ_TABLES > 1
    s_obj_split = 0;
    s_obj_oam_gen = g_sr_ppu_oam_gen;
    memset(&s_obj_changes[1], 0, sizeof s_obj_changes[1]);
#endif
}

typedef struct {
    int x, y, size, name, priority, palette, flip_x, flip_y;
} ObjFields;

static inline ObjFields DecodeObj(uint16_t w0, uint16_t w1, uint8_t high, unsigned i, int obj_size)
{
#if defined(SR_PPU_VIEWS_VERSION)
    const SrObject o = sr_ppu_object(w0, w1, high, i);
    ObjFields d = {o.x, o.y, kPpuSpriteSizes[obj_size][o.large], o.ref.tile,
                   o.ref.priority, o.ref.palette, o.ref.flip_x, o.ref.flip_y};
#else
    // Compatibility with runtimes predating the shared view.
    const int hi = high >> ((i & 3) * 2);
    ObjFields d = {(w0 & 255) | ((hi & 1) << 8), w0 >> 8, kPpuSpriteSizes[obj_size][(hi >> 1) & 1],
                   w1 & 511, (w1 >> 12) & 3, (w1 >> 9) & 7, (w1 >> 14) & 1, w1 >> 15};
#endif
    if (d.x >= 256) d.x -= 512;
    if (d.y + d.size > 256) d.y -= 256;
    return d;
}

#if SNESDS_OBJ_TABLES > 1
// The table in OAM from DS line k on. A name table at an address the first snapshot
// already converted shares its tiles; another one gets a quadrant of the grid's lower half.
static void SnapObjLower(const Ppu *ppu, const FrameRegs *r, int k)
{
    for (int n = 0; n < 2; n++) {
        const uint32_t base = n ? PPU_objTileAdr2(r) : PPU_objTileAdr1(r);
        if (base == s_obj_win[0].base_word) { s_obj_quad2[n] = 0; continue; }
        if (base == s_obj_win[1].base_word) { s_obj_quad2[n] = 1; continue; }
        const int w = 2 + n;
        s_obj_quad2[n] = (uint8_t)w;
        SyncWindow(&s_obj_win[w], base, 4, 256, s_obj_tile_stage[1] + n * 16 * 8, true, false);
        uint32_t *bits = &g_sr_ppu_vram_dirty[(base & 0x7fffu) >> 8];
        memcpy(s_obj_prior[w], bits, sizeof s_obj_prior[w]);
        memset(bits, 0, sizeof s_obj_prior[w]);
        s_obj_live |= (uint8_t)(1u << w);
    }
    memcpy(s_oam_snap2, ppu->oam, sizeof s_oam_snap2);
    memcpy(s_high_snap2, ppu->highOam, sizeof s_high_snap2);
#if SNESDS_VIDEO_SPLIT_LCD
    if (s_capture_views) {
        s_sub_palette_dirty = !s_front || !s_front->paired || s_sub_gen != g_sr_ppu_cgram_gen;
        if (s_sub_palette_dirty) {
            memcpy(s_sub_cgram, ppu->cgram, sizeof s_sub_cgram);
            s_sub_gen = g_sr_ppu_cgram_gen;
            DC_FlushRange(s_sub_cgram, sizeof s_sub_cgram);
        }
    }
#endif
    s_obj_regs2 = *r;
    s_obj_split = k;
}

// Adds to the DS OAM, from entry `out` on, one table's sprites that reach DS lines
// [top, bottom). Returns the next free entry.
#if defined(SNESDS_SCANOUT_ITCM) && SNESDS_SCANOUT_ITCM && !SNESDS_ITCM_EXECUTOR
__attribute__((section(".itcm.EmitObj"), long_call))
#endif
static int EmitObj(const uint16_t *oam, const uint8_t *high, const FrameRegs *r,
                   const uint8_t quad[2], int top, int bottom, int out)
{
    static const uint16_t kDsSize[65] = {[8] = ATTR1_SIZE_8, [16] = ATTR1_SIZE_16,
                                         [32] = ATTR1_SIZE_32, [64] = ATTR1_SIZE_64};
    const uint8_t *ds_prio = s_layering.obj;  // from AssignLayering
    const int obj_size = PPU_objSize(r);
    for (int i = 0; i < 128 && out < 128; i++) {
        const uint16_t w0 = oam[i * 2], w1 = oam[i * 2 + 1];
        const ObjFields obj = DecodeObj(w0, w1, high[i >> 2], i, obj_size);
        const int size = obj.size, name = obj.name;
        int x = obj.x, y = obj.y;
#if SNESDS_VIDEO_SPLIT_LCD
        if (!top && s_views.object_x) x = s_views.object_x(i, x, size, w1);
#endif
        y -= RowOffset(top);
        if ((size != 8 && size != 16 && size != 32 && size != 64) || y >= bottom || y + size <= top || x + size <= 0)
            continue;
        const int q = quad[name >> 8];
        const int slot = (q >> 1) * 512 + ((name & 0xff) >> 4 << 5 | (q & 1) << 4 | (name & 15));
        StageSprite(out++, ATTR0_SQUARE | ATTR0_COLOR_16 | (y & 0xff),
                    kDsSize[size] | (x & 0x1ff) | (obj.flip_x ? ATTR1_FLIP_X : 0) |
                    (obj.flip_y ? ATTR1_FLIP_Y : 0),
                    slot | ATTR2_PRIORITY(ds_prio[obj.priority]) |
                    ATTR2_PALETTE(obj.palette));
    }
    return out;
}
#endif

// Builds the DS OAM from the snapshot, with this frame's layering.
static void PrepareObj(const FrameRegs *r)
{
#if SNESDS_OBJ_TABLES > 1
    if (s_obj_split) {
        // The first table's sprites that start above the split, then the second's that
        // reach below it. A sprite the split cuts through shows whole.
        static const uint8_t kFirst[2] = {0, 1};
        int out = EmitObj(s_oam_snap, s_high_snap, r, kFirst, 0, s_obj_split, 0);
        out = EmitObj(s_oam_snap2, s_high_snap2, &s_obj_regs2, s_obj_quad2, s_obj_split, kLines, out);
        for (; out < 128; out++) StageSprite(out, ATTR0_DISABLED, 0, 0);
        return;
    }
#endif
    static const uint16_t kDsSize[65] = {[8] = ATTR1_SIZE_8, [16] = ATTR1_SIZE_16,
                                         [32] = ATTR1_SIZE_32, [64] = ATTR1_SIZE_64};
    const uint8_t *ds_prio = s_layering.obj;  // from AssignLayering
    const int obj_size = PPU_objSize(r);
    for (int i = 0; i < 128; i++) {
        const uint16_t w0 = s_oam_snap[i * 2], w1 = s_oam_snap[i * 2 + 1];
        const ObjFields obj = DecodeObj(w0, w1, s_high_snap[i >> 2], i, obj_size);
        const int size = obj.size, name = obj.name;
        int x = obj.x, y = obj.y;
        const bool use_screen_crop = s_sprite_crop &&
            ((unsigned)y < (unsigned)(s_bg3_hud_rows + s_bg3_hud_top) ||
             (s_bg2_fixed && (unsigned)y < 224u));
        const int sprite_top = use_screen_crop ? s_sprite_crop(w0, w1) : -1;
        y -= sprite_top < 0 ? kCropTop : sprite_top;
        // ATTR1_SIZE_8 is 0, so test the size itself: every SNES size up to 64 is square.
        if ((size != 8 && size != 16 && size != 32 && size != 64) || y >= kLines || y + size <= 0 || x + size <= 0) {
            StageSprite(i, ATTR0_DISABLED, 0, 0);
            continue;
        }
        const int slot = (name & 0xff) >> 4 << 5 | (name >> 8) << 4 | (name & 15);
        StageSprite(i, ATTR0_SQUARE | ATTR0_COLOR_16 | (y & 0xff),
                    kDsSize[size] | (x & 0x1ff) | (obj.flip_x ? ATTR1_FLIP_X : 0) |
                    (obj.flip_y ? ATTR1_FLIP_Y : 0),
                    slot | ATTR2_PRIORITY(ds_prio[obj.priority]) |
                    ATTR2_PALETTE(obj.palette));
    }
}

// ---- 3D textures ----

#if SNESDS_3D_TEXTURES
// Bank D is 3D texture slot 0 (128 KiB) and bank G texture palette slot 0
// (16 KiB). The 3D engine reads both while it draws each frame, from line
// 215 to the end of the next display, so the CPU writes them only in
// VBlank before that. Staged writes are copied by the VBlank handler.
#ifndef SNESDS_3D_UPLOAD_BYTES
#define SNESDS_3D_UPLOAD_BYTES 512u
#endif
#if SNESDS_3D_UPLOAD_BYTES % 4 || SNESDS_3D_UPLOAD_BYTES > 16384u
#error SNESDS_3D_UPLOAD_BYTES must be a multiple of 4 and at most 16 KiB
#endif
enum { k3dUploadEntries = 16, k3dUploadLastLine = 208 };
static const uint32_t k3dMemoryBytes[2] = {128u * 1024u, 16u * 1024u};
typedef struct {
    uint32_t offset;
    uint16_t at, words;  // staging word index and length
    uint8_t target;
} Upload3d;
static Upload3d s_3d_up[k3dUploadEntries];
static uint32_t s_3d_stage[SNESDS_3D_UPLOAD_BYTES / 4];
// Entries [done, committed) are ready to copy, [committed, staged) are being
// filled. Only Stage3dUpload resets the buffer, once everything is copied.
static volatile uint32_t s_3d_staged, s_3d_committed, s_3d_done;
static uint32_t s_3d_cursor;  // staging words in use
static bool s_3d_shown;       // the layer has been shown: write only in VBlank
SnesDs3dUploadStats g_snesds_3d_upload_stats;

static volatile uint32_t *Memory3d(int target)
{
    return target ? (volatile uint32_t *)VRAM_G : (volatile uint32_t *)VRAM_D;
}

static void Map3d(int target, bool cpu)
{
    if (target) vramSetBankG(cpu ? VRAM_G_LCD : VRAM_G_TEX_PALETTE_SLOT0);
    else vramSetBankD(cpu ? VRAM_D_LCD : VRAM_D_TEXTURE_SLOT0);
}

static void Init3dTextures(void)
{
    for (int target = 0; target < 2; ++target) {
        Map3d(target, true);
        volatile uint32_t *dst = Memory3d(target);
        for (uint32_t i = 0; i < k3dMemoryBytes[target] / 4; ++i) dst[i] = 0;
        Map3d(target, false);
    }
    s_3d_staged = s_3d_committed = s_3d_done = 0;
    s_3d_cursor = 0;
    s_3d_shown = false;
}

static bool Valid3d(int target, uint32_t offset, uint32_t bytes)
{
    return (target == 0 || target == 1) && bytes && !((offset | bytes) & 3u) &&
           offset < k3dMemoryBytes[target] && bytes <= k3dMemoryBytes[target] - offset;
}

bool SnesDs_VideoHwWrite3dMemory(int target, uint32_t offset, const void *src, uint32_t bytes)
{
    if (s_3d_shown || !Valid3d(target, offset, bytes)) return false;
    const int irq = enterCriticalSection();
    Map3d(target, true);
    volatile uint32_t *dst = Memory3d(target) + offset / 4;
    const uint32_t *from = (const uint32_t *)src;
    for (uint32_t i = 0; i < bytes / 4; ++i) dst[i] = from[i];
    Map3d(target, false);
    leaveCriticalSection(irq);
    return true;
}

void *SnesDs_VideoHwStage3dUpload(int target, uint32_t offset, uint32_t bytes)
{
    if (!Valid3d(target, offset, bytes) || bytes > SNESDS_3D_UPLOAD_BYTES) return NULL;
    void *p = NULL;
    const int irq = enterCriticalSection();
    if (s_3d_done == s_3d_staged) s_3d_staged = s_3d_committed = s_3d_done = s_3d_cursor = 0;
    const uint32_t words = bytes / 4;
    if (s_3d_staged < k3dUploadEntries && s_3d_cursor + words <= SNESDS_3D_UPLOAD_BYTES / 4) {
        Upload3d *u = &s_3d_up[s_3d_staged];
        u->offset = offset;
        u->at = (uint16_t)s_3d_cursor;
        u->words = (uint16_t)words;
        u->target = (uint8_t)target;
        p = s_3d_stage + s_3d_cursor;
        s_3d_cursor += words;
        s_3d_staged = s_3d_staged + 1;
    }
    leaveCriticalSection(irq);
    if (!p) ++g_snesds_3d_upload_stats.full;
    return p;
}

void SnesDs_VideoHwCommit3dUploads(void)
{
    const int irq = enterCriticalSection();
    s_3d_committed = s_3d_staged;
    leaveCriticalSection(irq);
}

unsigned SnesDs_VideoHw3dUploadsPending(void)
{
    return s_3d_staged - s_3d_done;
}

// In the VBlank handler: copy the committed writes before the 3D engine
// starts the next frame. A late VBlank keeps them for the next one.
static void Apply3dUploads(void)
{
    const uint32_t first = s_3d_done, end = s_3d_committed;
    if (first == end) return;
    const unsigned line = REG_VCOUNT;
    if (line < kLines || line > k3dUploadLastLine) {
        ++g_snesds_3d_upload_stats.late;
        return;
    }
    bool used[2] = {false, false};
    for (uint32_t i = first; i < end; ++i) used[s_3d_up[i].target] = true;
    for (int target = 0; target < 2; ++target)
        if (used[target]) Map3d(target, true);
    for (uint32_t i = first; i < end; ++i) {
        const Upload3d *u = &s_3d_up[i];
        volatile uint32_t *dst = Memory3d(u->target) + u->offset / 4;
        const uint32_t *src = s_3d_stage + u->at;
        for (uint32_t k = 0; k < u->words; ++k) dst[k] = src[k];
        g_snesds_3d_upload_stats.bytes += u->words * 4u;
    }
    for (int target = 0; target < 2; ++target)
        if (used[target]) Map3d(target, false);
    g_snesds_3d_upload_stats.uploads += end - first;
    s_3d_done = end;
}
#endif

// ---- Frame ----

void SnesDs_VideoHwInit(int crop_top)
{
#if SNESDS_VIDEO_SPLIT_LCD
    s_tables[0].regs = s_tables[1].regs = s_capture_regs;
    s_console_control = REG_BG0CNT_SUB;
    memcpy(BG_MAP_RAM_SUB(kConsolePaletteBlock), BG_PALETTE_SUB, kConsolePaletteBytes);
#endif
    s_default_crop_top = kCropTop = crop_top;
#if SNESDS_STOCK_RAM
    memset(s_map_stage, 0, sizeof s_map_stage);
#if SNESDS_STOCK_RASTER_RESERVE
#if SNESDS_RASTER_ROM_BYTES
    _Static_assert(sizeof s_raster >= SNESDS_RASTER_ROM_BYTES, "raster loan exceeds video allocation");
    SnesDs_RomRasterStorage(NULL);
#endif
    memset(s_raster, 0, sizeof s_raster);
#endif
#if SNESDS_STOCK_HYBRID_IR_VIDEO_STAGE
    memset(s_bg3_tile_stage, 0, sizeof s_bg3_tile_stage);
#endif
    memset(s_subtract_stage, 0, sizeof s_subtract_stage);
#endif
    g_sr_ppu_headless = true;
    BuildLuts();
    videoSetMode(MODE_1_2D);
    vramSetBankA(VRAM_A_MAIN_BG_0x06000000);
    vramSetBankB(VRAM_B_MAIN_BG_0x06020000);
#if defined(SNESDS_RASTER_COMPOSITE) || SNESDS_VIDEO_BG_STAGE_D
    vramSetBankD(VRAM_D_LCD);
#endif
    vramSetBankE(VRAM_E_MAIN_SPRITE);
#if SNESDS_VIDEO_M7_VRAM_G
    vramSetBankG(VRAM_G_LCD);
    s_staged_affine = NULL;
#endif
#if SNESDS_3D_TEXTURES
    Init3dTextures();
#endif
    // Slot 2 palettes 0..7 use four colours and a fallback. The remaining
    // entries stay zero for the lifetime of the tiled renderer.
    vramSetBankF(VRAM_F_LCD);
    for (unsigned i = 0; i < 8 * 256; ++i) VRAM_F[i] = 0;
    vramSetBankF(VRAM_F_BG_EXT_PALETTE_SLOT23);
    lcdMainOnTop();
    memset((void *)BG_GFX, 0, 256 * 1024);
    memset((void *)SPRITE_GFX, 0, 32 * 1024);
    RestoreFixedTile();
    for (int i = 0; i < 128; i++) OAM[i * 4] = ATTR0_DISABLED;
    memset(g_sr_ppu_vram_dirty, 0xff, sizeof g_sr_ppu_vram_dirty);
    s_cgram_valid = false;
    s_front = NULL;
#if SNESDS_VIDEO_SPARSE_UPDATES && !defined(SNESDS_RASTER_COMPOSITE)
    s_idle_text = (InactiveTextPage){0};
#endif
    s_back = 0;
#ifdef SNESDS_GPU_COMPOSITE
    s_gpu_ready = s_gpu_front = s_gpu_back = s_gpu_texture_valid = false;
#endif
#ifdef SNESDS_RASTER_COMPOSITE
    s_output_front = s_output_back = kTiled;
#endif
    irqSet(IRQ_VBLANK, VblankHandler);
    irqEnable(IRQ_VBLANK);
}

#if SNESDS_3D_LAYER
static int8_t s_3d_layer = -1;  // BG1 half whose DS priority the 3D layer takes, -1 = off
#include "video_refresh.inc"

void SnesDs_VideoHwSet3dLayer(int bg1_half)
{
    s_3d_layer = (int8_t)(bg1_half < 0 ? -1 : bg1_half > 0);
#if SNESDS_3D_TEXTURES
    if (bg1_half >= 0) s_3d_shown = true;
#endif
}

// The 3D layer at BG1's low half: that half's tiles stay visible in front of it.
#define KEEP_BG1_LOW(regs) (s_3d_layer == 0 && (PPU_mode(regs) == 1 || PPU_mode(regs) == 2))
#else
#define KEEP_BG1_LOW(regs) false
#endif

#if SNESDS_PRESENT_ON_CHANGE
// Present on change. Prepare first compares what this scanout would show with the frame
// on screen. If nothing visible differs it converts nothing and leaves s_pending clear, so
// the next BeginScanout does not wait. Nothing is lost: VRAM dirty bits are cleared only by
// a conversion, so a skipped frame's writes are converted at the next present.
SnesDsPresentStats g_snesds_present_stats;
static bool s_present_request;     // the game asked for the next frame to be published
static uint8_t s_vram_waits;       // frames in a row kept back with only VRAM changes
static uint64_t s_capture_fp, s_shown_fp;  // per-line capture of this / the shown frame
static uint32_t s_seen_cgram_gen;  // CGRAM write count when CGRAM last equalled the shown copy
static uint32_t s_seen_oam_gen;    // the same for the OAM snapshot
static uint16_t s_shown_cgram[256], s_shown_oam[256];
static uint8_t s_shown_high[32];
#if SNESDS_3D_LAYER
static int8_t s_shown_3d_layer = -2;
// BG1 is entirely under the 3D layer in the shown frame (no half of it on another DS BG).
static bool s_shown_bg1_hidden;
#endif

void SnesDs_VideoHwRequestPresent(void)
{
    s_present_request = true;
}

static inline uint64_t FingerprintWords(uint64_t h, const void *data, size_t bytes)
{
    const uint8_t *p = data;
    for (size_t i = 0; i + 4 <= bytes; i += 4) {
        uint32_t w;
        memcpy(&w, p + i, 4);
        h = (h ^ w) * UINT64_C(0x100000001b3);  // FNV-1a, a word at a time
    }
    return h;
}

// Everything the per-line capture recorded for the DS lines: which lines repeat, and the
// registers, scroll and Mode 7 rows of the others, plus the viewport that shaped them.
static uint64_t CaptureFingerprint(const LineTables *t)
{
    const int32_t view[8] = {kCropTop, s_bg3_crop_top, s_bg3_hud_rows, s_bg3_hud_top, s_bg2_fixed,
                             s_bands, (int32_t)(uintptr_t)s_sprite_crop, 0};
    uint64_t h = FingerprintWords(UINT64_C(0xcbf29ce484222325), view, sizeof view);
    h = FingerprintWords(h, t->src, sizeof t->src);
#if SNESDS_VIDEO_MODE2_TILT
    h = FingerprintWords(h, &t->tilt, sizeof t->tilt);
#endif
    for (int k = 0; k < kLines; k++) {
        const FrameRegs *r = &t->regs[t->src[k]];
        if (PPU_mode(r) == 7) h = FingerprintWords(h, &t->affine[k][kM7TrackWord], 4 * sizeof(uint32_t));
        if (t->src[k] != k) continue;
        h = FingerprintWords(h, r, sizeof *r);
        const int scrolls = SNESDS_VIDEO_MODE0 && PPU_mode(r) == 0 ? 4 : 3;
        h = FingerprintWords(h, t->scroll[k], (size_t)scrolls * sizeof t->scroll[k][0]);
    }
    return h;
}

// Any dirty chunk in [word, word + words), wrapping at 32K words.
static bool RangeDirty(uint32_t word, uint32_t words)
{
    for (uint32_t w = 0; w < words; w += 256)
        if (BlockDirty(word + w)) return true;
    return false;
}

// A changed map entry, or a changed tile the map can reach, of layer l as r shows it.
static bool LayerVramDirty(const FrameRegs *r, int l, int bpp)
{
    const MapGeom g = LayerGeom(r, l);
    if (MapDirty(&g)) return true;
    const uint32_t base = PPU_bgTileAdr(r, l);
#if SNESDS_VIDEO_SPARSE_UPDATES
    // The last conversion scanned this map, which has not changed since: only the tiles
    // it references (a superset, including the empty tile) can show.
    const LayerScan *sc = &s_scan[l];
    if (sc->key == (g.map_word | (uint32_t)g.blocks << 16 | 1u << 31) && !PPU_bigTiles(r, l) &&
        s_bg_win[l].bpp == bpp && s_bg_win[l].base_word == base) {
        for (unsigned group = 0; group < 32; ++group)
            if (PendingTiles(g_sr_ppu_vram_dirty, base + group * (unsigned)bpp * 128u, (unsigned)bpp,
                             sc->referenced[group], sc->referenced[group]))
                return true;
        return false;
    }
#endif
    return RangeDirty(base, 1024u * (uint32_t)bpp * 4u);
}

// VRAM writes since the last present that a DS line of this frame can show.
static bool VisibleVramDirty(const LineTables *t)
{
    uint32_t any = 0;
    for (int i = 0; i < 128; i++) any |= g_sr_ppu_vram_dirty[i];
    if (!any) return false;
    uint32_t checked[3] = {UINT32_MAX, UINT32_MAX, UINT32_MAX};
    for (int k = 0; k < kLines; k++) {
        if (t->src[k] != k) continue;
        const FrameRegs *r = &t->regs[k];
        const unsigned on = (r->screenEnabled[0] | r->screenEnabled[1]) & 0x0fu;
        if (PPU_forcedBlank(r) || !on) continue;
        const int mode = PPU_mode(r);
        if (mode == 7) {
            if (RangeDirty(0, 0x4000)) return true;  // the interleaved map and tiles
            continue;
        }
        if (mode != 1 && !TwoLayerMode(mode)) return true;  // Mode 0 and others: any write
        for (int l = 0; l < (mode == 1 ? 3 : 2); ++l) {
            if (!(on & (1u << l))) continue;
#if SNESDS_3D_LAYER
            if (l == 0 && s_shown_bg1_hidden && (mode == 1 || mode == 2)) continue;
#endif
            const int bpp = LayerBpp(mode, l);
            const uint32_t key = (uint32_t)r->bgXsc[l] | (uint32_t)PPU_bgTileAdr(r, l) << 8 |
                                 (uint32_t)bpp << 24 | (PPU_bigTiles(r, l) ? 1u << 30 : 0u);
            if (key == checked[l]) continue;
            checked[l] = key;
            if (LayerVramDirty(r, l, bpp)) return true;
        }
    }
    return false;
}

// Halfword compare (the arrays are only 2-byte aligned): the library memcmp goes a
// byte at a time.
static bool SameHalfwords(const uint16_t *a, const uint16_t *b, size_t count)
{
    for (size_t i = 0; i < count; i++)
        if (a[i] != b[i]) return false;
    return true;
}

static bool CgramChanged(const Ppu *ppu)
{
    if (g_sr_ppu_cgram_gen == s_seen_cgram_gen) return false;
    if (!SameHalfwords(ppu->cgram, s_shown_cgram, 256)) return true;
    s_seen_cgram_gen = g_sr_ppu_cgram_gen;  // rewritten with the same colours
    return false;
}

// Sprites, when a line of this frame shows them. The scanout snapshots OAM for main-screen
// sprites only: sprites on the subscreen alone always publish.
static bool SpritesChanged(const LineTables *t)
{
    if (!s_obj_snapped) {
        for (int k = 0; k < kLines; k++)
            if (t->src[k] == k && !PPU_forcedBlank(&t->regs[k]) && (t->regs[k].screenEnabled[1] & 0x10))
                return true;
        return false;
    }
#if SNESDS_OBJ_TABLES > 1
    if (s_obj_split) return true;
#endif
    for (int h = 0; h < SNESDS_OBJ_TABLES; h++)
        if (s_obj_changes[h].rows) return true;  // the snapshot converted tiles
    for (int w = 0; w < kObjWindows; w++)
        for (int b = 0; b < 16; b++)
            if (s_obj_prior[w][b]) return true;  // VRAM writes it moved out of the dirty bits
    if (s_snap_oam_gen == s_seen_oam_gen) return false;  // no OAM write since a matching snapshot
    if (!SameHalfwords(s_oam_snap, s_shown_oam, 256) ||
        memcmp(s_high_snap, s_shown_high, sizeof s_high_snap) != 0)
        return true;
    s_seen_oam_gen = s_snap_oam_gen;  // rewritten with the same table
    return false;
}

static bool PresentNeeded(const Ppu *ppu, const LineTables *t)
{
    SnesDsPresentStats *ps = &g_snesds_present_stats;
    s_capture_fp = CaptureFingerprint(t);
    if (!s_front) { ++ps->first; return true; }
    if (s_present_request) { ++ps->requested; return true; }
#if SNESDS_3D_LAYER
    if (s_3d_swap_queued) { ++ps->swap3d; return true; }
    if (s_3d_layer != s_shown_3d_layer) { ++ps->layer3d; return true; }
#endif
#if SNESDS_OBJ_TABLES > 1
    if (s_bands || s_bands_next) { ++ps->raster; return true; }
#endif
    if (s_bg2_raster) { ++ps->raster; return true; }
    if (s_capture_fp != s_shown_fp) { ++ps->capture; return true; }
    if (CgramChanged(ppu)) { ++ps->cgram; return true; }
    if (SpritesChanged(t)) { ++ps->obj; return true; }
    if (VisibleVramDirty(t)) {
#if SNESDS_3D_LAYER && SNESDS_PRESENT_DEFER_VRAM
        if (s_3d_layer >= 0 && s_vram_waits < SNESDS_PRESENT_DEFER_VRAM) {
            ++s_vram_waits;
            ++ps->deferred;
            return false;
        }
#endif
        ++ps->vram;
        return true;
    }
    return false;
}

// Called with the frame Prepare is about to publish.
static void RecordPresent(const Ppu *ppu)
{
    s_shown_fp = s_capture_fp;
    s_present_request = false;
    s_vram_waits = 0;
    memcpy(s_shown_cgram, ppu->cgram, sizeof s_shown_cgram);
    s_seen_cgram_gen = g_sr_ppu_cgram_gen;
    memcpy(s_shown_oam, s_oam_snap, sizeof s_shown_oam);
    memcpy(s_shown_high, s_high_snap, sizeof s_shown_high);
    s_seen_oam_gen = s_snap_oam_gen;
#if SNESDS_3D_LAYER
    s_shown_3d_layer = s_3d_layer;
#endif
    ++g_snesds_present_stats.presented;
}
#endif

void SnesDs_VideoHwSetSplitCrop(int top, int lower)
{
#if SNESDS_OBJ_TABLES > 1
    s_split_top = (uint8_t)top;
    s_split_lower = (uint8_t)lower;
#else
    (void)top;
    (void)lower;
#endif
}

void SnesDs_VideoHwSetViewport(int world_top, int bg3_top, int bg3_hud_rows, int bg3_hud_top,
                               bool bg2_fixed, int (*sprite_crop)(uint16_t, uint16_t))
{
    s_sprite_crop = NULL;
    s_bg2_fixed = false;
    // Raster transitions and split-screen bands retain their native crop.
    if (s_bands || !g_snes || PPU_mode(g_snes->ppu) != 1) {
        kCropTop = s_default_crop_top;
        s_bg3_crop_top = -1;
        s_bg3_hud_rows = 0;
    } else {
        kCropTop = world_top;
        s_bg3_crop_top = bg3_top;
        s_bg3_hud_rows = bg3_hud_rows;
        s_bg3_hud_top = bg3_hud_top;
        s_bg2_fixed = bg2_fixed;
        if (bg3_hud_rows && (world_top != bg3_hud_top || (bg2_fixed && world_top != s_default_crop_top)))
            s_sprite_crop = sprite_crop;
    }
}

#if SNESDS_PRESENT_SKIP_LATE
static void SkipLine(const Ppu *ppu, int line)
{
    (void)ppu;
    (void)line;
}
#if SNESDS_SCANOUT_SPANS
static bool SkipSpan(const Ppu *ppu, int line, unsigned count, const uint8_t *const m[4])
{
    (void)ppu;
    (void)line;
    (void)count;
    (void)m;
    return true;
}
#endif
#endif

#if SNESDS_VIDEO_SPLIT_LCD
bool SnesDs_TryPrefetchRom(uint32_t offset)
{
#if SNESDS_ROM_PAGING
    // Leave 40 visible scanlines (~2.54 ms) before the next VBlank.
    // Test ownership last in case VBlank intervened.
    return REG_VCOUNT <= 192 - 40 && s_pending && SnesDs_RomPrefetch(offset);
#else
    (void)offset;
    return false;
#endif
}
#endif

void SnesDs_VideoHwBeginScanout(void)
{
#if SNESDS_PRESENT_SKIP_LATE
    // Behind schedule with a frame still to be shown: let the game run on. HDMA and line
    // IRQs run as usual. Prepare keeps the pending picture, and the dirty bits, a queued
    // 3D swap and a present request stay for the next capture.
    extern bool g_snesds_pace_late;
    if (s_pending && g_snesds_pace_late) {
        s_regs_valid = false;
        g_sr_ppu_scanout_line = SkipLine;
#if SNESDS_SCANOUT_SPANS
        g_sr_ppu_scanout_span = SkipSpan;
#endif
        ++g_snesds_present_stats.late;
        return;
    }
#endif
#if SNESDS_OBJ_TABLES > 1
#if SNESDS_VIDEO_SPLIT_LCD
    s_views = (SnesDsViews){0};
    s_capture_views = SnesDs_SplitViews(&s_views) && ValidViews(s_views);
    // Stats update and backlight IPC belong on the main thread.
    if (s_system_panel != s_views.system_panel) {
        if (s_views.system_panel == kSnesDsSubOff) powerOff(PM_BACKLIGHT_BOTTOM);
        else if (s_system_panel == kSnesDsSubOff) powerOn(PM_BACKLIGHT_BOTTOM);
        s_system_panel = s_views.system_panel;
        SnesDs_StatsShow(s_system_panel == kSnesDsSubDebug);
    }
    s_bands = !s_capture_views && (s_bands_next || s_views.bands);
#else
    s_bands = s_bands_next;
#endif
#endif
    // The staging buffers and back line table belong to the vblank handler until the
    // previous frame is shown.
    if (s_pending) {
        extern u32 g_snesds_idle_ticks;
        u32 SnesDs_Clock(void);
        const u32 t0 = SnesDs_Clock();
        // The IRQ may publish the frame between this test and the wait.
        // Keep a VBlank already delivered in that gap. A stale flag only
        // causes another check of the volatile ownership flag.
        while (s_pending) swiIntrWait(INTRWAIT_KEEP_FLAGS, IRQ_VBLANK);
        g_snesds_idle_ticks += SnesDs_Clock() - t0;
    }
#if SNESDS_RASTER_ROM_BYTES
    // No pending frame remains. The IRQ can only restart the front.
    // Never lend a palette table still owned by an HBlank channel.
    if (!s_front || !s_front->use_raster_subtract) SnesDs_RomRasterStorage(s_raster);
#endif
    s_regs_valid = false;
    s_bg2_raster = false;
#ifdef SNESDS_RASTER_COMPOSITE
    s_output_back = kTiled;
#endif
    g_sr_ppu_scanout_line = ScanoutLine;
#if SNESDS_SCANOUT_SPANS && !defined(SNESDS_RASTER_COMPOSITE)
    g_sr_ppu_scanout_span = ScanoutSpan;
#endif
}

static bool SameLayerSource(const FrameRegs *a, const FrameRegs *b, int layer)
{
    return a->bgXsc[layer] == b->bgXsc[layer] &&
           PPU_bgTileAdr(a, layer) == PPU_bgTileAdr(b, layer);
}

// Some Mode 1 raster bands draw only BG2, with their own map and graphics.
// That band can reuse the same DS BG slot with a different BGxCNT.
static const FrameRegs *FindBg2Band(const LineTables *t, const FrameRegs *main)
{
    const FrameRegs *band = NULL;
    for (int k = 0; k < kLines; k++) {
        if (t->src[k] != k) continue;
        const FrameRegs *r = &t->regs[k];
        const uint8_t on = r->screenEnabled[0] & 0x17u;
        if (PPU_mode(r) != 1 || PPU_forcedBlank(r) || !(on & 2u) ||
            SameLayerSource(r, main, 1))
            continue;
        if (on != 2u || (r->bgmode & 0x20u) || (band && !SameLayerSource(band, r, 1)))
            return NULL;
        band = r;
    }
    return band;
}

static uint16_t PrepareBg2Band(const FrameRegs *band)
{
    s_bg2_band_bytes = 0;
    if (!band) {
        s_bg2_band_key = 0;
        s_bg2_band_win.bpp = 0;
        return 0;
    }
    const MapGeom geom = LayerGeom(band, 1);
    const uint32_t key = geom.map_word | (uint32_t)geom.size << 15 | 1u << 31;
    if (s_bg2_band_key != key || MapDirty(&geom)) {
        const uint16_t *vram = g_snes->ppu->vram;
        const int entries = geom.blocks * 1024;
        for (int i = 0; i < entries; i++) {
            const uint16_t e = vram[(geom.map_word + i) & 0x7fffu];
            s_bg2_band_map[i] = (uint16_t)((e & 255u) | s_map_hi_lut[e >> 8] << 8);
        }
        s_bg2_band_bytes = (uint16_t)(entries * sizeof(uint16_t));
        DC_FlushRange(s_bg2_band_map, s_bg2_band_bytes);
        s_bg2_band_key = key;
        g_snesds_video_hw_stats.maps_converted++;
    }
    SyncWindow(&s_bg2_band_win, PPU_bgTileAdr(band, 1), 4, 1024,
               (volatile uint32_t *)((uint8_t *)BG_GFX + kBg2BandTiles), false, false);
    static const uint16_t kSize[4] = {BG_32x32, BG_64x32, BG_32x64, BG_64x64};
    s_m7_valid = false;
    return (uint16_t)(kSize[geom.size] | BG_MAP_BASE(kMapM7 / 2048) |
                      BG_TILE_BASE(kBg2BandTiles / 16384));
}

// If BG2 could not be split, it normally keeps the high priority. Recover
// the low priority on rows without any visible high tiles, independently of
// which priorities appear elsewhere in the map.
static bool PrepareBg2PriorityBands(const LineTables *t, const FrameRegs *bg2,
                                    const MapGeom *map, bool low_rows[kLines])
{
    const uint16_t *vram = g_snes->ppu->vram;
    const unsigned tile_base = PPU_bgTileAdr(bg2, 1);
    unsigned prior_first = UINT32_MAX, prior_last = UINT32_MAX, prior_y = UINT32_MAX;
    bool prior_low = false, any_low = false;
    for (int k = 0; k < kLines; ++k) {
        const int row = t->src[k];
        const FrameRegs *r = &t->regs[row];
        if (PPU_forcedBlank(r) || PPU_mode(r) != 1 || !(r->screenEnabled[0] & 2u) ||
            !SameLayerSource(bg2, r, 1) || (r->bgmode & 0x20u) || (r->mosaic & 2u))
            continue;

        const uint32_t scroll = t->scroll[row][1];
        const unsigned x = scroll & 0x3ffu;
        const unsigned ty = ((scroll >> 16) + (unsigned)k) >> 3;
        const unsigned first = x >> 3, last = (x + 255u) >> 3;
        if (first != prior_first || last != prior_last || ty != prior_y) {
            prior_first = first;
            prior_last = last;
            prior_y = ty;
            const unsigned bottom = (map->size & 2) && (ty & 32u)
                ? (map->size & 1 ? 2048u : 1024u) : 0;
            const unsigned map_row = map->map_word + bottom + (ty & 31u) * 32u;
            prior_low = true;
            for (unsigned tx = first; tx <= last; ++tx) {
                const unsigned right = (map->size & 1) && (tx & 32u) ? 1024u : 0;
                const uint16_t entry = vram[(map_row + right + (tx & 31u)) & 0x7fffu];
                if ((entry & 0x2000u) && !TileEmpty(tile_base, 4, entry & 0x3ff)) {
                    prior_low = false;
                    break;
                }
            }
        }
        low_rows[k] = prior_low;
        any_low |= prior_low;
    }
    return any_low;
}

static bool SubscreenBg2Frame(const FrameRegs *r)
{
    return (r->bgmode & 0x37u) == 1u && !PPU_interlace(r) &&
           (r->screenEnabled[0] & 7u) == 1u && r->screenEnabled[1] == 2u &&
           !r->screenWindowed[0] && !r->screenWindowed[1] &&
           (r->cgwsel & 0xf2u) == 2u && r->cgadsub == 1u;
}

// BG3 supplies an opaque addend, with its empty texels holding the fixed colour.
// Either both main backgrounds or only BG2 take the addend.
static bool SubscreenBg3Line(const FrameRegs *r)
{
    return !PPU_forcedBlank(r) && PPU_mode(r) == 1 &&
           (r->screenEnabled[0] & 7u) == 3u && r->screenEnabled[1] == 4u &&
           !r->screenWindowed[0] && !r->screenWindowed[1] &&
           (r->cgwsel & 0xf2u) == 2u && (r->cgadsub == 3u || r->cgadsub == 2u);
}

static bool OpaqueBg2Map(const FrameRegs *r, const MapGeom *g)
{
    const uint16_t *vram = g_snes->ppu->vram;
    const unsigned base = PPU_bgTileAdr(r, 1);
    uint32_t checked[32] = {0};
    for (unsigned i = 0; i < (unsigned)g->blocks * 1024u; ++i) {
        const unsigned tile = vram[(g->map_word + i) & 0x7fffu] & 0x3ffu;
        const uint32_t bit = 1u << (tile & 31u);
        if (checked[tile >> 5] & bit) continue;
        checked[tile >> 5] |= bit;
        if (!Opaque4bppTile(vram, base + tile * 16u)) return false;
    }
    return true;
}

typedef struct {
    const FrameRegs *source;
    unsigned priority;
    uint16_t in_front, behind;
    bool bg2_only;
} SubscreenPlan;

static SubscreenPlan PlanSubscreenBg3(const LineTables *t, const bool present[3][2],
                                     const bool obj_present[4], const FrameRegs *bg2,
                                     const MapGeom *bg2_map)
{
    SubscreenPlan plan = {0};
    for (int k = 0; k < kLines; k++) {
        if (t->src[k] != k) continue;
        const FrameRegs *r = &t->regs[k];
        if (!SubscreenBg3Line(r)) continue;
        if (plan.source && (!SameLayerSource(plan.source, r, 2) ||
                            plan.source->fixedColor != r->fixedColor ||
                            plan.source->cgadsub != r->cgadsub))
            return (SubscreenPlan){0};
        if (r->cgadsub == 2u && (!bg2 || !SameLayerSource(bg2, r, 1) ||
                               (r->bgmode & 0x20u) || (r->mosaic & 2u)))
            return (SubscreenPlan){0};
        plan.source = r;
    }
    if (!plan.source) return plan;
    if (plan.source->cgadsub == 2u) {
        // DS BG1 (SNES BG2) and DS BG2 (the addend) are adjacent at a tied
        // priority. Opaque BG2 hides the addend wherever a higher plane wins.
        if (LowBg(&s_layering, 1) >= 0 || !OpaqueBg2Map(bg2, bg2_map))
            return (SubscreenPlan){0};
        plan.bg2_only = true;
        plan.priority = s_layering.bg[1][present[1][1]];
        return plan;
    }

    // Leave foreground BG and sprite priorities intact. Insert the addend just
    // behind OBJ, then give the lower main BGs one additional priority level.
    for (int p = 0; p < 4; p++)
        if (obj_present[p] && s_layering.obj[p] > plan.priority) plan.priority = s_layering.obj[p];
    for (int ds = 0; ds < 4; ds++) {
        if (ds == 2) continue;
        const int layer = ds == 3 ? s_layering.low_layer[1] : ds;
        if (layer < 0) continue;
        const unsigned p = s_layering.bg[layer][ds < 2 && present[layer][1]];
        if (p < plan.priority) plan.in_front |= 1u << ds;
        else if (p < 3) plan.behind |= 1u << ds;
        else return (SubscreenPlan){0};
    }
    // The DS blends two adjacent pixels. Two foreground BGs could hide the
    // addend from the first one, so leave that arrangement to the regular path.
    if (plan.in_front & (plan.in_front - 1)) return (SubscreenPlan){0};
    return plan;
}

static bool FixedSubtractLine(const FrameRegs *r)
{
    return !PPU_forcedBlank(r) && PPU_mode(r) == 1 &&
           (r->screenEnabled[0] & 7u) == 3u && !r->screenWindowed[0] &&
           !(r->cgwsel & 0xf2u) && r->cgadsub == 0x83u && r->fixedColor != 0;
}

static uint16_t FindFixedSubtract(const LineTables *t)
{
    uint16_t color = 0;
    for (int k = 0; k < kLines; k++) {
        if (t->src[k] != k) continue;
        const FrameRegs *r = &t->regs[k];
        if (!FixedSubtractLine(r)) continue;
        if (color && color != r->fixedColor) return 0;
        color = r->fixedColor;
    }
    return color;
}

static uint16_t SubtractColor(uint16_t a, uint16_t b)
{
    uint16_t result = 0;
    for (unsigned shift = 0; shift < 15; shift += 5) {
        const int d = ((a >> shift) & 31) - ((b >> shift) & 31);
        if (d > 0) result |= (uint16_t)(d << shift);
    }
    return result;
}

// Stream only the first eight BG palettes, keeping the HBlank transfer short
// and preserving the separate BG3 palette. Leave frames with visible OBJ
// colour math to the existing path.
static void PrepareRasterSubtract(LineTables *t, int lines, bool enable)
{
    t->use_raster_subtract = false;
    if (!enable) return;
    bool applies = false, obj_math = false;
    for (int k = 0; k < lines; k++) {
        if (t->src[k] != k) continue;
        const FrameRegs *r = &t->regs[k];
        const uint16_t color = r->fixedColor;
        const unsigned shade = color & 31u;
        if (PPU_mode(r) != 1 || (r->cgadsub & 0xe7u) != 0xa3u ||
            (r->cgwsel & 0xf2u) || r->screenWindowed[0] ||
            color != shade * 0x421u)
            return;
        applies |= color != 0;
        obj_math |= (r->cgadsub & r->screenEnabled[0] & 0x10u) != 0;
    }
    if (!applies) return;
    if (obj_math)
        for (int i = 0; i < 128; i++)
            if (!(s_oam_stage[i * 4] & ATTR0_DISABLED) && (s_oam_stage[i * 4 + 2] & 0x4000u))
                return;

#if SNESDS_RASTER_ROM_BYTES
    SnesDs_RomRasterStorage(NULL);
#endif
    uint32_t (*rows)[kRasterPaletteWords] = s_raster[s_back].palette;
    uint8_t shade_row[32];
    memset(shade_row, 0xff, sizeof shade_row);
    for (int k = 0; k < lines; k++) {
        const uint16_t color = t->regs[t->src[k]].fixedColor;
        const unsigned shade = color & 31u;
        if (shade_row[shade] != 255u) {
            memcpy(rows[k], rows[shade_row[shade]], sizeof rows[k]);
            continue;
        }
        shade_row[shade] = (uint8_t)k;
        for (int i = 0; i < kRasterPaletteWords; i++) {
            const uint16_t low = SubtractColor(s_bg_pal_stage[i * 2], color);
            const uint16_t high = SubtractColor(s_bg_pal_stage[i * 2 + 1], color);
            rows[k][i] = low | (uint32_t)high << 16;
        }
    }
    if (lines == kLines) memcpy(rows[kLines], rows[kLines - 1], sizeof rows[kLines]);
    DC_FlushRange(rows, (lines == kLines ? kLines + 1u : 1u) * sizeof rows[0]);
    t->use_raster_subtract = true;
}

static uint16_t AddColor(uint16_t a, uint16_t b)
{
    uint16_t result = 0;
    for (unsigned shift = 0; shift < 15; shift += 5) {
        const unsigned sum = ((a >> shift) & 31u) + ((b >> shift) & 31u);
        result |= (uint16_t)((sum > 31 ? 31 : sum) << shift);
    }
    return result;
}

// The 4bpp main backgrounds share CGRAM entries. A uniform palette adjustment
// works when all active BGs take the addend. OBJ palettes 0–3 stay unmodified.
static uint32_t FixedAddFrame(const FrameRegs *r)
{
    const uint8_t bg = r->screenEnabled[0] & 7u;
    if (PPU_forcedBlank(r) || PPU_mode(r) != 1 || !r->fixedColor ||
        (r->cgwsel & 0xf2u) || (r->cgadsub & 0xc0u) ||
        r->screenWindowed[0] || (r->cgadsub & bg) != bg)
        return 0;
    const unsigned targets = r->cgadsub & ((r->screenEnabled[0] & 0x17u) | 0x20u);
    return targets ? r->fixedColor | targets << 16 : 0;
}

// Alternate text maps select palettes 8–15 only on the subtracting scanlines.
// The Mode 7 map space is unused during these all-text effects.
static bool PrepareSubtractMaps(const MapGeom geom[3], const Layering *layers, bool enable)
{
    const int owners[4] = {0, 1, layers->low_layer[0], layers->low_layer[1]};
    unsigned pages = 0;
    if (enable)
        for (int bg = 0; bg < 4; bg++)
            if (owners[bg] >= 0) pages += geom[owners[bg]].blocks;
    if (!pages || pages > (kMapOffset[3] - kMapM7) / 2048) {
        memset(s_subtract_map, 0, sizeof s_subtract_map);
        return false;
    }

    unsigned base = kMapM7 / 2048;
    for (int bg = 0; bg < 4; bg++) {
        s_subtract_map[bg].bytes = 0;
        if (owners[bg] < 0) {
            s_subtract_map[bg].key = 0;
            continue;
        }
        const unsigned blocks = geom[owners[bg]].blocks;
        if (s_map_upload[bg].count || s_subtract_map[bg].key != s_map_key[bg] || s_subtract_map[bg].base != base) {
            for (unsigned j = 0; j < blocks * 1024; j++)
                s_subtract_stage[bg][j] = s_map_stage[bg][j] | 0x8000u;
            s_subtract_map[bg].base = (uint16_t)base;
            s_subtract_map[bg].key = s_map_key[bg];
            s_subtract_map[bg].bytes = (uint16_t)(blocks * 2048);
            DC_FlushRange(s_subtract_stage[bg], s_subtract_map[bg].bytes);
        }
        base += blocks;
    }
    s_m7_valid = false;
    return true;
}

// SNES colour math -> DS alpha blending (one setting per frame, from the frame's mode 1
// registers). The SNES adds the subscreen pixel to an eligible main-screen pixel,
// halved if CGADSUB bit 6 (ppu.c final_color); the DS blends a first-target pixel with
// the second-target pixel directly behind it, (a*EVA + b*EVB)/16. So:
//  - first targets: CGADSUB-enabled BGs on the main screen but not the subscreen. A
//    layer on both half-adds with itself, which is the identity.
//  - second targets: the subscreen's BGs and OBJ. Where nothing behind is a second
//    target the DS leaves the pixel alone, as the SNES does with a zero fixed colour.
//  - half-add: EVA = EVB = 8; add: 16/16 (the DS clamps at 31 like the SNES).
// Not mapped (blending stays off): subtract, fixed-colour addend, a non-zero fixed colour
// (the empty-subscreen case), clip/prevent windows, OBJ math, mode 7.
static void SnesDs_Blend(const FrameRegs *r, const Layering *layering, bool mode7)
{
    s_bldcnt = 0;
    s_bldalpha = 0;
    const uint8_t math = r->cgadsub & 0x3f, main_on = r->screenEnabled[0],
                  sub_on = r->screenEnabled[1];
    if (mode7 || !(r->cgwsel & 2) || (r->cgadsub & 0x80) || (r->cgwsel & 0xf0) ||
        r->fixedColor != 0)
        return;
    uint16_t first = 0, second = 0;
    const bool mode2 = TwoLayerMode(PPU_mode(r));
    for (int l = 0; l < (mode2 ? 2 : 3); l++) {
        const int low = LowBg(layering, l);
        const uint16_t ds = (uint16_t)(1u << l | (low >= 0 ? 1u << low : 0u));
        if ((math & 1u << l) && (main_on & 1u << l) && !(sub_on & 1u << l)) first |= ds;
        if (sub_on & 1u << l) second |= ds;
    }
    if (sub_on & 0x10) second |= 1u << 4;  // OBJ
    if (!first || !second) return;
    const uint16_t w = (r->cgadsub & 0x40) ? 8 : 16;
    s_bldcnt = (uint16_t)(first | BLEND_ALPHA | second << 8);
    s_bldalpha = (uint16_t)(w | w << 8);
}

#if SNESDS_VIDEO_MODE3
// Mode 3 fixed-colour subtraction of white turns every target pixel black, which the
// DS brightness decrease reproduces exactly at full strength. A zero colour is the
// identity and needs no effect. Other colours, halving, the subscreen operand,
// windowed math and OBJ math are not mapped. The capture omits the colour window's
// enables. As with mosaic, the end-of-frame registers decide: with no colour
// window, "inside" is nowhere and "outside" everywhere, so clip and prevent
// become never or always.
static void PrepareMode3Subtract(const LineTables *t, const FrameRegs *r, const Layering *layers,
                                 const Ppu *ppu)
{
    uint8_t cgwsel = r->cgwsel;
    if (!(ppu->windowsel >> 20 & 10u)) cgwsel = (uint8_t)((cgwsel & 0x0fu) | (cgwsel & 0x50u) * 3u);
    if (PPU_mode(r) != 3 || (r->cgadsub & 0xc0u) != 0x80u || (cgwsel & 0xf2u) ||
        (r->fixedColor & 0x7fffu) != 0x7fffu)
        return;
    for (int k = 0; k < kLines; k++) {
        const FrameRegs *o = &t->regs[k];
        if (t->src[k] != k || PPU_forcedBlank(o)) continue;
        if (PPU_mode(o) != 3 || o->cgadsub != r->cgadsub || o->cgwsel != r->cgwsel ||
            o->fixedColor != r->fixedColor)
            return;  // the colour math changes down the frame
    }
    unsigned targets = r->cgadsub & 0x20u;  // the backdrop
    for (int l = 0; l < 2; l++) {
        if (!(r->cgadsub & r->screenEnabled[0] & 1u << l)) continue;
        const int low = LowBg(layers, l);
        targets |= 1u << l | (low >= 0 ? 1u << low : 0u);
    }
    if (!targets) return;
    s_bldcnt = (uint16_t)(BLEND_FADE_BLACK | targets);
    s_bldy = 16;
}
#endif

typedef struct {
    int x, y, size;
} ObjBounds;

static ObjBounds WindowObjBounds(const uint16_t *o)
{
    int x = o[1] & 0x1ffu;
    int y = o[0] & 0xffu;
    if (x >= 256) x -= 512;
    if (y >= kLines) y -= 256;
    return (ObjBounds){x, y, 8 << (o[1] >> 14)};  // PrepareObj emits square sprites
}

static bool WindowHitsObj(const LineTables *t, int lines, ObjBounds obj)
{
    for (int k = obj.y < 0 ? 0 : obj.y; k < lines && k < obj.y + obj.size; k++) {
        const FrameRegs *r = &t->regs[t->src[k]];
        if (!FixedWindowLine(r, false)) continue;
        for (uint32_t windows = r->window_h; windows; windows >>= 16) {
            const uint16_t range = (uint16_t)windows;
            if (!range) continue;
            const int start = range >> 8;
            int end = range & 255u;
            if (!end) end = 256;
            if (start < obj.x + obj.size && end > obj.x) return true;
        }
    }
    return false;
}

// Keep excluded sprites that overlap the beam above the addend. Sprites
// outside the windows can move with the backgrounds and keep their priority.
static bool PlaceWindowObj(const LineTables *t, int lines)
{
    ObjBounds bounds[128];
    bool behind[128] = {false};
    for (int i = 0; i < 128; i++) {
        const uint16_t *o = &s_oam_stage[i * 4];
        bounds[i] = (o[0] & ATTR0_DISABLED) ? (ObjBounds){0} : WindowObjBounds(o);
        behind[i] = bounds[i].size && ((o[2] & ATTR2_PALETTE(4)) || !WindowHitsObj(t, lines, bounds[i]));
    }
    // Preserve overlapping OBJ order from back to front. An excluded
    // sprite that originally covered a front sprite must also stay in front.
    for (int priority = 1; priority >= 0; priority--) {
        for (int i = 127; i >= 0; i--) {
            const uint16_t attr = s_oam_stage[i * 4 + 2];
            if (!bounds[i].size || behind[i] || (attr >> 10 & 3u) != (unsigned)priority) continue;
            const ObjBounds a = bounds[i];
            const int order = priority * 128 + i;
            for (int j = 0; j < 128; j++) {
                const uint16_t other = s_oam_stage[j * 4 + 2];
                if (!behind[j] || (other >> 10 & 3u) * 128 + j >= (unsigned)order) continue;
                const ObjBounds b = bounds[j];
                if (a.x >= b.x + b.size || b.x >= a.x + a.size ||
                    a.y >= b.y + b.size || b.y >= a.y + a.size)
                    continue;
                if (other & ATTR2_PALETTE(4)) return false;
                behind[j] = false;
            }
        }
    }
    for (int i = 0; i < 128; i++)
        if (behind[i]) {
            s_oam_stage[i * 4 + 2] += ATTR2_PRIORITY(2);
            MarkSprite(i, 2);
        }
    return true;
}

static void PrepareFixedWindow(LineTables *t, int lines, int bg, FixedPlane plan)
{
    t->use_fixed_window = false;
    t->window_moves = false;
    t->window_obj_math = false;
    const FrameRegs *first = plan.first;
    if (!first) return;
    const bool placed = plan.mode2;
    const bool obj_math = !placed && (first->cgadsub & 0x10u) != 0;
    if (obj_math && !PlaceWindowObj(t, lines)) return;
    t->use_fixed_window = true;
    t->window_moves = plan.moves;
    t->window_obj_math = obj_math;
    t->window_bg = (uint8_t)bg;
    t->window_h = first->window_h;
    t->window_color = first->fixedColor;
    // A fixed-colour plane owns this slot until normal mapping resumes.
    if (s_map_key[bg] != UINT32_MAX) {
        for (int i = 0; i < 1024; i++) s_map_stage[bg][i] = 0xf000;
        s_map_upload[bg].count = 0;
        MarkWords(&s_map_upload[bg], 0, 512);
        s_map_key[bg] = UINT32_MAX;
    }
    const unsigned plane = 1u << bg;
    // The plane replaces a pixel below it that is no second target, so sprites behind it
    // take the colour as well.
    const unsigned second = (0x2fu & ~plane) | (obj_math || placed ? 0x10u : 0);
    s_bldcnt = BLEND_ALPHA | plane | (second << 8);
    s_bldalpha = 0x1010;
}

typedef struct {
    uint8_t inside, outside;
    uint8_t left, right;
#if SNESDS_VIDEO_MODE2
    uint16_t second;
#endif
} MainLayerWindow;

static bool DecodeMainLayerWindow(const FrameRegs *r, const Layering *layers,
                                  MainLayerWindow *out)
{
    *out = (MainLayerWindow){.inside = 0x3f, .outside = 0x3f, .left = 1, .right = 0};
    const bool mode2 = TwoLayerMode(PPU_mode(r));
    if (PPU_forcedBlank(r) || (PPU_mode(r) != 1 && !mode2)) return true;
    const unsigned selected = r->screenWindowed[0] & r->screenEnabled[0] & (mode2 ? 0x13u : 0x17u);
    int window = -1;
#if SNESDS_VIDEO_MODE2
    unsigned rule = 0;
#endif
    for (int layer = 0; layer < 5; ++layer) {
        if (!(selected & (1u << layer))) continue;
        const unsigned flags = r->layer_window_select >> (4 * layer) & 15u;
        const unsigned enables = flags & 10u;
        if (!enables) continue;
        int selected_window = enables == 2u ? 0 : 1;
        if (enables == 10u) {
#if SNESDS_VIDEO_MODE2
            if (!mode2) return false;
            selected_window = 2;
            const unsigned op = r->layer_window_select >> (20 + 2 * layer) & 3u;
            if (window == 2 && rule != (flags | op << 4)) return false;
            rule = flags | op << 4;
#else
            return false;
#endif
        }
        if (window >= 0 && window != selected_window) return false;
        window = selected_window;
        // For a combined mask (window 2), both inversions are
        // applied by Mode2Window and bit 4 of the nibble is clear.
        const bool inverted = (flags & (1u << (2 * window))) != 0;
        unsigned planes = 1u << layer;
        const int low = layer < 3 ? LowBg(layers, layer) : -1;
        if (low >= 0) planes |= 1u << low;
        if (inverted) out->outside &= (uint8_t)~planes;
        else out->inside &= (uint8_t)~planes;
    }
#if SNESDS_VIDEO_MODE2
    if (window == 2) {
        Mode2Ranges ranges;
        if (!Mode2Window(rule & 15u, rule >> 4, r->layer_window_bounds, &ranges)) return false;
        out->left = ranges.left;
        out->right = ranges.right;
        out->second = WindowRange(ranges.left2, ranges.right2);
        return true;
    }
#endif
    if (window >= 0) {
        out->left = (uint8_t)(r->layer_window_bounds >> (16 * window));
        out->right = (uint8_t)(r->layer_window_bounds >> (16 * window + 8));
    }
    return true;
}

static void PrepareMainLayerWindow(LineTables *t, const Layering *layers, bool available)
{
    t->use_layer_window = false;
    t->layer_window_inside = t->layer_window_outside = 0x3f;
    if (!available) return;

    // HBlank DMA moves the boundary. DS inside/outside masks are set at VBlank.
    // Empty and full intervals can instead enable or suppress planes directly.
    MainLayerWindow active = {.inside = 0x3f, .outside = 0x3f};
    bool seen = false, partial = false;
    for (int k = 0; k < kLines; ++k) {
        if (t->src[k] != k) continue;
        const FrameRegs *r = &t->regs[k];
        MainLayerWindow window;
        if ((r->screenWindowed[1] & r->screenEnabled[1]) ||
            !DecodeMainLayerWindow(r, layers, &window))
            return;
        if (window.inside == window.outside) continue;
        seen = true;
        if (window.left > window.right || (window.left == 0 && window.right == 255)) continue;
        if (partial && (window.inside != active.inside || window.outside != active.outside))
            return;
        active = window;
        partial = true;
    }
    t->use_layer_window = seen;
    t->layer_window_inside = active.inside;
    t->layer_window_outside = active.outside;
}

#ifdef SNESDS_FRAMETIME  // test builds: per-SNES-frame Prepare ticks + what it rebuilt
uint32_t g_snesds_prep_ticks;  // accumulated this SNES frame; main.c logs + clears
uint8_t g_snesds_prep_flags;   // b0-2 map_changed, b3 vram dirty, b4 split, b5 not uniform, b6 cgram
#endif
// Reproject the main-screen BG2 enable on the same scanline as its fixed
// scroll. A town dialogue uses HDMA to expose the box just on its own rows.
static void ProjectScreenBg2(LineTables *t)
{
    int first = 0, last = SR_PPU_NATIVE_HEIGHT - 1;
    while (!s_bg2_main[first]) ++first;
    while (!s_bg2_main[last]) --last;
    const int bottom = s_default_crop_top + kLines - 1;
    const int lift = first >= SR_PPU_NATIVE_HEIGHT / 2 && last > bottom ? last - bottom : 0;
    const int dialogue_top = first - s_default_crop_top - lift;

    // Walk backward so a line can still read its original capture if the
    // projected layer enable splits an otherwise identical run of lines.
    for (int k = kLines - 1; k >= 0; --k) {
        const int top = s_default_crop_top + (k >= dialogue_top ? lift : 0);
        const int src = t->src[k];
        if (k && src == t->src[k - 1] && (!lift || k != dialogue_top)) {
            const int prev_top = s_default_crop_top + (k - 1 >= dialogue_top ? lift : 0);
            if (s_bg2_main[k + top] == s_bg2_main[k - 1 + prev_top]) {
                t->src[k] = UINT8_MAX;
                continue;
            }
        }
        if (src != k) {
            t->regs[k] = t->regs[src];
            memcpy(t->scroll[k], t->scroll[src], 3 * sizeof t->scroll[k][0]);
        }
        FrameRegs *r = &t->regs[k];
        if (PPU_mode(r) == 1) {
            r->screenEnabled[0] = (r->screenEnabled[0] & ~2u) | s_bg2_main[k + top];
            if (lift && k >= dialogue_top) {
                // The box and its lower BG3 text move together. The HUD
                // uses its own origin, and the town continues to use its camera.
                const uint32_t delta = (uint32_t)lift << 16;
                t->scroll[k][1] = (t->scroll[k][1] + delta) & 0x03ff03ffu;
                t->scroll[k][2] = (t->scroll[k][2] + delta) & 0x03ff03ffu;
            }
        }
        t->src[k] = (uint8_t)k;
    }
    t->changes = 0;
    for (int k = 1; k < kLines; ++k) {
        if (t->src[k] == UINT8_MAX) t->src[k] = t->src[k - 1];
        else ++t->changes;
    }
}

#if SNESDS_RASTER_ROW_INDEX
// Prepare is single-threaded. The interrupt reads only the published tables.
// Include an end sentinel, even if every row has different registers.
_Static_assert(kCaptureRows <= UINT8_MAX, "source row index must hold the end sentinel");
static uint8_t s_register_rows[kCaptureRows + 1];
#endif

#if SNESDS_SPARSE_AFFINE
// BG3 is affine in DS mode 1. Only BG0..2 consume HOFS/VOFS and
// only rows enabling a layer constrain its scroll and control word.
// Use a single setting if all visible rows agree. DISPCNT (including
// windows and OBJ) must still match every row exactly.
static void PrepareAffineControls(LineTables *t)
{
    unsigned seen = 0, change = 0;
    uint32_t scroll[3] = {0};
    uint16_t control[4] = {0};
    bool moving = false, reconfigure = false;
#if SNESDS_RASTER_ROW_INDEX
    for (int r = 0, k; (k = s_register_rows[r++]) < kLines;) {
#else
    for (int k = 0; k < kLines; ++k) {
        if (t->src[k] != k) continue;
#endif
        const unsigned show = t->dispcnt[k];
        change |= show ^ t->dispcnt[0];
        for (int l = 0; l < 4; ++l) {
            unsigned flag = DISPLAY_BG0_ACTIVE << l;
            if (!(show & flag)) continue;
            const uint16_t cnt = (uint16_t)(t->bgcnt[k][l >> 1] >> (16 * (l & 1)));
            if (seen & flag) {
                reconfigure |= control[l] != cnt;
                if (l < 3) moving |= scroll[l] != t->scroll[k][l];
            } else {
                control[l] = cnt;
                if (l < 3) scroll[l] = t->scroll[k][l];
            }
        }
        seen |= show;
    }
    if (!moving) memcpy(t->scroll[0], scroll, sizeof scroll);
    if (!reconfigure) {
        t->bgcnt[0][0] = control[0] | ((uint32_t)control[1] << 16);
        t->bgcnt[0][1] = control[2] | ((uint32_t)control[3] << 16);
    }
#if !SNESDS_VIDEO_M7_SPLIT_ADD
    unsigned pending_scroll = 0;
#endif
#if SNESDS_RASTER_ROW_INDEX
    for (int r = 0, k = 0, end; k < kLines; k = end) {
        end = s_register_rows[++r];
#else
    for (int k = 0, end; k < kLines; k = end) {
        for (end = k + 1; end < kLines && t->src[end] != end; ++end) {}
#endif
        if (change) {
            const unsigned val = t->dispcnt[k];
            for (int j = k + 1; j < end; ++j) t->dispcnt[j] = val;
        }
        if (moving) {
#if SNESDS_VIDEO_M7_SPLIT_ADD
            // Split addition can replace DISPCNT with window masks later.
            ExpandTextScroll(t->scroll, k, end);
#else
            // Only affine BG3 has independent origins. Use the final DS
            // enables, including any layers forced on for blending.
            const unsigned show = t->dispcnt[k];
            const bool text = (show & (7u * DISPLAY_BG0_ACTIVE)) ||
                              (show & 7u) != (MODE_1_2D & 7u);
            StageMode7Scroll(t->scroll, kLines, SNESDS_MODE7_RASTER_COPIES,
                             &pending_scroll, k, end, text);
#endif
        }
        if (reconfigure) {
            const unsigned a = t->bgcnt[k][0], b = t->bgcnt[k][1];
            for (int j = k + 1; j < end; ++j) {
                t->bgcnt[j][0] = a;
                t->bgcnt[j][1] = b;
            }
        }
    }
    t->raster_dispcnt = change != 0;
    t->raster_bgcnt = reconfigure;
    t->raster_scroll = moving;
}
#endif

#if SNESDS_VIDEO_M7_SPLIT_ADD
// DS alpha uses the next visible pixel as its second operand. If the entire
// front row is opaque, mask off the layer behind it to expose the backdrop.
static bool OpaqueFrontRow(const FrameRegs *r, unsigned scroll, unsigned line)
{
    const MapGeom g = LayerGeom(r, 0);
    const uint16_t *vram = g_snes->ppu->vram;
    const unsigned y = (scroll >> 16) + line, x = scroll & 1023u;
    const unsigned bottom = (g.size & 2) && (y & 256) ? (g.size & 1 ? 2048 : 1024) : 0;
    const unsigned row = g.map_word + bottom + ((y >> 3) & 31u) * 32;
    for (unsigned tx = x >> 3; tx <= (x + 255) >> 3; ++tx) {
        const unsigned right = (g.size & 1) && (tx & 32) ? 1024 : 0;
        const unsigned tile = vram[(row + right + (tx & 31)) & 0x7fff];
        const unsigned py = (y & 7) ^ (tile & 0x8000 ? 7 : 0);
        const unsigned addr = (PPU_bgTileAdr(r, 0) + (tile & 1023) * 16 + py) & 0x7fff;
        const unsigned bits = vram[addr] | vram[addr + 8];
        if (((bits | (bits >> 8)) & 255) != 255) return false;
    }
    return true;
}

// A tiled header (BG0-2) followed by one affine field (BG3). Require
// unchanging controls and at most one scrolling tiled plane so all streams
// fit the available DMA channels. Reject unsupported transitions
// before modifying any table. Subtractive windows stay unblended.
static bool PrepareSplitAdd(LineTables *t)
{
    if (!t->use_m7_window || t->raster_bgcnt || s_bg_pal_stage[0]) return false;
    const unsigned common = MODE_1_2D | DISPLAY_SPR_2D | DISPLAY_BG_EXT_PALETTE |
                            DISPLAY_SPR_ACTIVE | DISPLAY_WIN0_ON | DISPLAY_WIN1_ON;
    unsigned first = 0;
    for (int i = 0; s_register_rows[i] < kLines; ++i) {
        const unsigned k = s_register_rows[i];
        const FrameRegs *r = &t->regs[k];
        if (PPU_forcedBlank(r) || r->cgwsel != 0x10 || r->screenWindowed[0]) return false;
        if (PPU_mode(r) == 7) {
            if (!k || t->dispcnt[k] != (common | DISPLAY_BG3_ACTIVE)) return false;
            if (!first) first = k;
        } else if (first || PPU_mode(r) != 1 || PPU_bigTiles(r, 0) ||
                   t->dispcnt[k] != (common | DISPLAY_BG0_ACTIVE | DISPLAY_BG1_ACTIVE | DISPLAY_BG2_ACTIVE) ||
                   (t->raster_scroll && (t->scroll[k][1] != t->scroll[0][1] ||
                                          t->scroll[k][2] != t->scroll[0][2]))) return false;
        if (r->cgadsub != 0x23 && !(first && r->cgadsub == 0xa1)) return false;
    }
    if (!first) return false;

#if SNESDS_VIDEO_M7_STEP_DMA
    SplitRaster *split = &s_raster[s_back].split;
    bool exact = true, zero = false;
    const uint16_t pa = t->affine[first][0], pc = t->affine[first][1];
#endif
    // BG3 has a two-line startup delay. Leave it running under the header.
    // WININ/WINOUT select the visible layers even where no colour is added.
    // DMA writes a pair of palette entries. Keep colour 1 intact.
    const unsigned upper = (unsigned)s_bg_pal_stage[1] << 16;
    for (int i = 0; s_register_rows[i] < kLines; ++i) {
        const unsigned start = s_register_rows[i], end = s_register_rows[i + 1];
        const FrameRegs *r = &t->regs[start];
        const bool track = PPU_mode(r) == 7;
        const unsigned show = track ? 0x18 : 0x17;
        const unsigned color = r->window_h && r->cgadsub == 0x23 ? r->fixedColor : 0;
        const unsigned scroll = t->scroll[t->raster_scroll ? start : 0][0];
        for (unsigned k = start; k < end; ++k) {
            unsigned inside = show | 0x20;
            if (!track && color && r->window_h == 0xff0000ffu &&
                (t->bgcnt[0][0] & 3u) <= ((t->bgcnt[0][0] >> 16) & 3u) &&
                OpaqueFrontRow(r, scroll, k)) inside &= ~2u;
            const uint32_t mask = inside | (inside << 8) | (show << 16);
#if SNESDS_VIDEO_M7_STEP_DMA
            // Pack directly while resolving the windows. Under the mask
            // hold the initial scale and angle with no vertical advance.
            uint32_t *p = t->affine[k];
            if (track) {
                zero |= (uint16_t)(p[0] | p[1]) == 0;
                exact &= SetMode7RowStep(p, k + 1 < kLines ? t->affine[k + 1] : NULL);
            }
            split->matrix[k][0] = track ? p[0] : pa;
            split->matrix[k][1] = track ? p[1] : pc;
            split->windows[k][0] = p[4];
            split->windows[k][1] = kLines | kLines << 16;
            split->windows[k][2] = mask;
#if SNESDS_M7_CAPTURE
            // The eligibility check excludes OBJ windows. Their unused
            // six mask bits ride DMA 1 at no additional transfer cost.
            // HBlank 191 should have installed row zero (63) by VBlank.
            const uint32_t tag = !k ? 63 : kLines - k < 62 ? kLines - k : 62;
            split->windows[k][2] |= tag << 24;
#endif
            split->backdrop[k] = upper | color;
            split->scroll[k] = scroll;
#else
            t->affine[k][5] = kLines | kLines << 16;
            t->affine[k][6] = mask;
            t->backdrop[k] = upper | color;
            t->split_scroll[k] = scroll;
#if SNESDS_VIDEO_M7_AUTO_STEP
            SetMode7RowStep(t->affine[k], track && k + 1 < kLines ? t->affine[k + 1] : NULL);
#endif
#endif
        }
    }
#if SNESDS_VIDEO_M7_STEP_DMA
    if (zero) ++g_snesds_video_hw_stats.zero_matrix_frames;
    if (exact) {
        t->compact = first;
        FlushRasterTable(split->matrix, sizeof split->matrix[0], true);
        FlushRasterTable(split->windows, sizeof split->windows[0], true);
        FlushRasterTable(split->backdrop, sizeof split->backdrop[0], true);
        FlushRasterTable(split->scroll, sizeof split->scroll[0], true);
    } else {
        // A single discontinuity requires absolute DMA for the whole field.
        for (unsigned k = 0; k < kLines; ++k) {
            if (k < first) SetMode7RowStep(t->affine[k], NULL);
            t->affine[k][5] = split->windows[k][1];
            t->affine[k][6] = split->windows[k][2];
            t->backdrop[k] = split->backdrop[k];
            t->split_scroll[k] = split->scroll[k];
        }
    }
#endif
    t->dispcnt[0] |= DISPLAY_BG3_ACTIVE;
    t->raster_dispcnt = false;
    s_bldcnt = BLEND_ALPHA | BLEND_SRC_BG0 | BLEND_SRC_BG1 | BLEND_SRC_BG3 | BLEND_DST_BACKDROP;
    s_bldalpha = 0x1010;
    return true;
}
#endif

#if SNESDS_VIDEO_M7_STEP_DMA
static uint8_t CompactFixedWindows(const LineTables *t)
{
    if (t->raster_bgcnt || t->use_raster_subtract) return 0;
    FixedRaster *r = &s_raster[s_back].fixed;
    for (unsigned k = 0; k < kLines; ++k) {
        // Non-split window Y and masks were set to constants by Prepare.
        if (t->affine[k][4] != t->affine[0][4]) return 0;
        memcpy(r->affine[k], t->affine[k], sizeof r->affine[k]);
    }
    FlushRasterTable(r->affine, sizeof r->affine[0], true);
    if (t->raster_scroll) {
        memcpy(r->controls, t->scroll, kLines * sizeof t->scroll[0]);
        FlushRasterTable(r->controls, sizeof t->scroll[0], true);
    }
    if (t->raster_dispcnt) {
        const FixedRasterLayout layout = FixedLayout(kRasterRows, t->raster_scroll, true);
        uint32_t *display = r->controls + layout.display;
        memcpy(display, t->dispcnt, kLines * sizeof t->dispcnt[0]);
        FlushRasterTable(display, sizeof t->dispcnt[0], true);
    }
    return kLines;
}
#endif

static void FlushUpdates(const WordUpdates *plan, const void *buffer)
{
    for (unsigned i = 0; i < plan->count; ++i) {
        const UploadSpan s = plan->spans[i];
        const unsigned bytes = (s.end - s.first) * 4u;
        if (bytes >= kDmaBytes) DC_FlushRange((const uint8_t *)buffer + s.first * 4u, bytes);
    }
}

void SnesDs_VideoHwPrepare(void)
{
#ifdef SNESDS_FRAMETIME
    extern u32 SnesDs_Clock(void);
    const u32 ft0 = SnesDs_Clock();
    uint8_t ff = 0;
#endif
    g_sr_ppu_scanout_line = NULL;
#if SNESDS_SCANOUT_SPANS && !defined(SNESDS_RASTER_COMPOSITE)
    g_sr_ppu_scanout_span = NULL;
#endif
#ifdef SNESDS_RASTER_COMPOSITE
    if (s_output_back != kTiled) {
        g_snesds_video_hw_stats.frames++;
        s_pending = true;
        return;
    }
#endif
    const Ppu *ppu = g_snes ? g_snes->ppu : NULL;
    if (!ppu || !s_regs_valid) return;  // no scanout this frame: keep the last picture
    LineTables *t = &s_tables[s_back];
#if SNESDS_PRESENT_ON_CHANGE
    if (!PresentNeeded(ppu, t)) {
        // Keep the picture on screen. The scanout's dirty bits, OBJ conversions (none, or
        // this would present) and back table are taken up by the next present.
        s_regs_valid = false;
        s_obj_snapped = false;
        ++g_snesds_present_stats.skipped;
        return;
    }
#endif
    SnesDsVideoHwStats *st = &g_snesds_video_hw_stats;
    st->frames++;
    if (s_bg2_raster) ProjectScreenBg2(t);

    // Pick, per SNES layer, the first line that shows it; convert it from those registers.
    const FrameRegs *src[3] = {NULL, NULL, NULL}, *m7 = NULL, *obj = NULL;
    uint8_t modes_seen = 0;
    bool subscreen_bg3 = false;
#if SNESDS_VIDEO_SPARSE_UPDATES && !defined(SNESDS_RASTER_COMPOSITE)
    bool fixed_candidate = false;
#endif
    unsigned bg2_conflicts = 0;
#if SNESDS_RASTER_ROW_INDEX
    int row_count = 0;
#endif
#if SNESDS_VIDEO_SPLIT_LCD
    t->panel = s_views.panel;
    t->panel_key = s_views.panel_key;
    t->system_panel = s_views.system_panel;
    t->paired = s_capture_views && s_obj_snapped && s_obj_split;
    const int capture = t->paired ? kCaptureRows : kLines;
#else
    const int capture = kLines;
#endif
    const int register_lines = t->changes ? capture : 1;
    for (int k = 0; k < register_lines; k++) {
        if (t->src[k] != k) continue;  // repeats an earlier line
#if SNESDS_RASTER_ROW_INDEX
        s_register_rows[row_count++] = (uint8_t)k;
#endif
        const FrameRegs *r = &t->regs[k];
        const int mode = PPU_mode(r);
        modes_seen |= 1u << mode;
        if (PPU_forcedBlank(r)) continue;
        if (!obj && (r->screenEnabled[0] & 0x10)) obj = r;
        if (mode == 7 && !m7 && (r->screenEnabled[0] & 1)) m7 = r;
        const bool mode2 = TwoLayerMode(mode);
        if (mode != 1 && !mode2) continue;
        if (!mode2) subscreen_bg3 |= (r->screenEnabled[1] & 4u) != 0;
#if SNESDS_VIDEO_SPARSE_UPDATES && !defined(SNESDS_RASTER_COMPOSITE)
        // Text layers may not borrow the plane's tile, from the first frame that shows the plane.
        if (FixedWindowLine(r, mode == 2)) fixed_candidate = true;
#endif
        for (int l = 0; l < (mode2 ? 2 : 3); l++) {
            if (!(r->screenEnabled[0] & (1 << l))) continue;
            if (!src[l]) src[l] = r;
            else if (!SameLayerSource(src[l], r, l)
#if SNESDS_VIDEO_MODE3
                     || LayerBpp(PPU_mode(src[l]), l) != LayerBpp(mode, l)
#endif
            ) {
                if (l == 1) bg2_conflicts++;
                else st->layer_conflicts++;
            }
        }
    }
#if SNESDS_RASTER_ROW_INDEX
    s_register_rows[row_count] = capture;
#endif
    for (int m = 0; m < 8; m++)
        if (modes_seen & (1u << m)) st->mode_frames[m]++;
#if SNESDS_VIDEO_MODE3
    // An 8bpp BG1 fills BG3's staging area and the standard palette.
    const bool bg1_8bpp = src[0] && LayerBpp(PPU_mode(src[0]), 0) == 8;
    if (bg1_8bpp) {
        if (src[2]) st->layer_conflicts++;
        src[2] = NULL;
        subscreen_bg3 = false;
    }
#else
    const bool bg1_8bpp = false;
#endif
#if SNESDS_VIDEO_MODE0
    // Mode 0 layers show only in a frame with no Mode 1, 2 or 3 layer: they use the same tile areas.
    const FrameRegs *m0 = NULL;
    if ((modes_seen & 1u) && !src[0] && !src[1] && !src[2])
        for (int k = 0; k < kLines && !m0; k++) {
            const FrameRegs *r = &t->regs[k];
            if (t->src[k] == k && PPU_mode(r) == 0 && !PPU_forcedBlank(r) && (r->screenEnabled[0] & 0xfu)) m0 = r;
        }
    uint8_t m0_bg[kM0Layers] = {0, 0, 0};
    int m0_count = 0;
#endif
    st->last_bgmode = t->regs[0].bgmode;
    st->last_main = t->regs[0].screenEnabled[0];
    st->last_sub = t->regs[0].screenEnabled[1];

    for (int i = 0; i < 4; ++i) s_map_upload[i].count = 0;
    s_bg3_upload.count = 0;
#if SNESDS_VIDEO_BG_STAGE_D
    for (unsigned i = 0; i < kTextStages; ++i) s_text_upload[i].count = 0;
#endif
#if SNESDS_VIDEO_SPARSE_UPDATES
    s_m7_upload[0].count = s_m7_upload[1].count = 0;
#else
    s_m7_upload.end = 0;
#endif
    memset(s_layer_cnt, 0, sizeof s_layer_cnt);
    MapGeom geom[3];
    if (!s_obj_snapped) SnapObj(ppu, obj ? obj : &t->regs[0]);

    // BG tiles, tilemaps and Mode 7 can share VRAM with OBJ. Give them the complete
    // set of writes, while retaining only post-snapshot writes for next frame's OBJ.
    uint32_t obj_late[kObjWindows][16];
    for (int w = 0; w < kObjWindows; w++) {
        if (!(s_obj_live >> w & 1)) continue;
        const unsigned block = (s_obj_win[w].base_word & 0x7fffu) >> 8;
        memcpy(obj_late[w], &g_sr_ppu_vram_dirty[block], sizeof obj_late[w]);
    }
    for (int w = 0; w < kObjWindows; w++) {
        if (!(s_obj_live >> w & 1)) continue;
        const unsigned block = (s_obj_win[w].base_word & 0x7fffu) >> 8;
        for (int b = 0; b < 16; b++) g_sr_ppu_vram_dirty[block + b] |= s_obj_prior[w][b];
    }
    bool map_changed[3] = {false, false, false}, present[3][2] = {{0}}, obj_present[4] = {0};
    for (int l = 0; l < 3; l++) {
        if (!src[l]) continue;
        geom[l] = LayerGeom(src[l], l);
        map_changed[l] = MapDirty(&geom[l]);
        ScanLayer(src[l], l, LayerBpp(PPU_mode(src[l]), l), &geom[l], map_changed[l]);
        present[l][0] = s_scan[l].count[0] != 0;
        present[l][1] = s_scan[l].count[1] != 0;
    }
    if (obj) {
        for (int i = 0; i < 128; i++) {
            const int y = s_oam_snap[i * 2] >> 8;
            if (y >= 0xe0 && y < 0xf0) continue;  // parked off-screen
            obj_present[(s_oam_snap[i * 2 + 1] >> 12) & 3] = true;
        }
    }
    const FrameRegs *mode1 = src[0] ? src[0] : src[1] ? src[1] : src[2] ? src[2] : &t->regs[0];
    const bool mode2_order = TwoLayerMode(PPU_mode(mode1)) && !src[2];
    s_layering = AssignLayering(mode2_order, PPU_bg3priority(mode1), present, obj_present, !m7,
                                !m7 && !src[2] && !subscreen_bg3, true, KEEP_BG1_LOW(mode1));
    const Layering *L = &s_layering;
    const int split = L->low_layer[1];
    const bool sub_bg2 = !t->changes && !m7 && src[0] && split < 0 &&
        !(ppu->mosaic & 3u) && SubscreenBg2Frame(mode1) &&
        OpaqueMainBg(mode1, &geom[0], t->scroll[0][0]);
    if (sub_bg2) {
        src[1] = mode1;
        geom[1] = LayerGeom(mode1, 1);
        map_changed[1] = MapDirty(&geom[1]);
        s_scan[1].key = 0;  // BG2's main-screen priority scan resumes when it returns
    }
    bool gpu = false;
#ifdef SNESDS_GPU_COMPOSITE
    // BG0 wins ties, so reserve priority 3 for the GPU underlay. BG3's
    // transparent texels can represent the backdrop only on its low half.
    if (!src[0] && src[1] && src[2] && !m7 && !present[2][1] &&
        L->bg[1][0] < 3 && L->bg[1][1] < 3 && L->bg[2][0] < 3) {
        const MapGeom gpu_geom = LayerGeom(&t->regs[0], 0);
        if (GpuCompositeEligible(t, &gpu_geom) &&
            PrepareGpuTexture(&t->regs[0], &gpu_geom, ppu)) {
            BuildGpuPlane(t, &gpu_geom);
            gpu = true;
        }
    }
    // The 2D path clears the shared dirty bits, including writes that
    // could have affected a texture we skipped this frame.
    if (!gpu) s_gpu_texture_valid = false;
#endif
#if SNESDS_3D_LAYER
    // The game's 3D output replaces SNES BG1 on DS BG0. Use its own slot behind BG1's
    // low half when AssignLayering placed one, else the requested half's DS level, or
    // the other half's when the requested one has no tiles this frame.
    const int half3d = s_3d_layer >= 0 && !gpu && !m7 ? s_3d_layer : -1;
#if SNESDS_3D_REFRESH
    t->use_game3d = half3d >= 0;
#endif
    uint32_t fourth_scroll = DISPLAY_BG3_ACTIVE;  // set if DS BG3's own scroll may change by line
    if (half3d >= 0) {
        // BG1's low half keeps BG1's scroll on its own DS background. The 3D output
        // on DS BG0 must not scroll.
        const int low = LowBg(L, 0);
        bool moves = false;
        for (int k = 0; low >= 0 && k < kLines; k++) {
            t->scroll[k][low] = t->scroll[t->src[k]][0];
            moves |= t->scroll[k][low] != t->scroll[0][low];
        }
        if (low == 3 && !moves) fourth_scroll = 0;
        for (int k = 0; k < kRasterRows; k++) t->scroll[k][0] = 0;
    }
#endif
    const SubscreenPlan addend = !m7 && !src[2] && subscreen_bg3
        ? PlanSubscreenBg3(t, present, obj_present, src[1], &geom[1]) : (SubscreenPlan){0};
    const FrameRegs *sub = addend.source;
    if (sub) {
        src[2] = sub;
        geom[2] = LayerGeom(sub, 2);
        map_changed[2] = MapDirty(&geom[2]);
        s_scan[2].key = 0;  // main-screen priority counts must be rebuilt after using the addend
    }
    const bool common_tiles = SNESDS_VIDEO_SPARSE_UPDATES && src[0] && src[1] && !bg1_8bpp &&
        s_scan[0].key && s_scan[1].key && !PPU_bigTiles(src[0], 0) && !PPU_bigTiles(src[1], 1) &&
        PPU_bgTileAdr(src[0], 0) == PPU_bgTileAdr(src[1], 1);
#if SNESDS_VIDEO_SPARSE_UPDATES && !defined(SNESDS_RASTER_COMPOSITE)
    // The displayed and prepared frame can have different owners. No
    // direct write may borrow a page while the previous scan still reads
    // it. BeginScanout waits until the last pending frame has committed.
    const LineTables *front = s_front;
    const bool available = front && !front->use_affine && !front->use_fixed_window &&
        !m7 && !fixed_candidate && !(modes_seen & ~6u);
    TextSource text[2] = {0};
    for (int l = 0; l < 2; ++l) {
        if (!src[l]) continue;
        text[l].active = true;
        text[l].base = PPU_bgTileAdr(src[l], l);
        if (s_scan[l].key && !PPU_bigTiles(src[l], l))
            text[l].needed = s_scan[l].referenced;
    }
    t->text_spare = PrepareTextPages(&s_idle_text, s_bg_win, s_synced_tiles,
        ppu, ppu->surfaceBindingGeneration, g_sr_ppu_vram_dirty,
        front ? front->text_spare : 0, available, text, common_tiles,
        (kFixedTile - kTilesM7) / 32u);
#endif
    for (int l = 0; l < 3; l++)
        if (src[l]) PrepareBg(src[l], l, LayerBpp(PPU_mode(src[l]), l), &geom[l], map_changed[l],
                              LowBg(L, l), (sub || gpu) && l == 2, common_tiles);
#if SNESDS_VIDEO_MODE0
#if SNESDS_VIDEO_SPLIT_LCD
    t->effect = t->paired && m7 && m0 && s_views.main.extend ? s_views.effect : NULL;
    t->effect_changes = 0;
    t->effect_key = s_views.effect_key;
#endif
    if (m0) {
        m0_count = PrepareMode0(m0, m0_bg);
        // Sprites against the layer groups: OBJ3 in front of everything, OBJ2 in front of
        // BG1/BG2, OBJ1 and OBJ0 in front of BG3/BG4 only.
        static const uint8_t kObjLevel[4] = {2, 2, 1, 0};
        memcpy(s_layering.obj, kObjLevel, sizeof s_layering.obj);
    } else if (src[0] || src[1] || src[2]) {
        for (int a = 0; a < kM0Layers; a++) s_m0_win[a].bpp = 0;
    }
    const uint32_t m0_pal_key = m0 ? 1u | (uint32_t)m0_bg[0] << 4 | (uint32_t)m0_bg[1] << 8 |
                                         (uint32_t)m0_bg[2] << 12 | (uint32_t)m0_count << 16 : 0u;
#endif
#if SNESDS_VIDEO_MODE2_TILT
    t->use_tilt = PrepareTilt(t, src[1], &geom[1], modes_seen == 1u << 2 && src[1] && !bg2_conflicts &&
                              split < 0 && L->low_layer[0] != 1 && present[1][0] && !present[1][1]);
    // BG2's blending and windows follow it to DS BG3, as they do for a low half there.
    if (t->use_tilt) s_layering.low_layer[1] = 1;
#endif
    uint16_t subtract = !m7 && !sub && !sub_bg2 && src[0] && src[1] && split != 2
        ? FindFixedSubtract(t) : 0;
    if (!PrepareSubtractMaps(geom, L, subtract != 0)) subtract = 0;
    const FrameRegs *bg2_band = bg2_conflicts && !m7 && !sub_bg2 && !subtract && src[0] && src[1]
        ? FindBg2Band(t, src[1]) : NULL;
    if (!bg2_band) st->layer_conflicts += bg2_conflicts;
    const uint16_t bg2_band_cnt = PrepareBg2Band(bg2_band);
    // The standard BG palette starts from CGRAM. SNES BG3's 4-colour palettes go to
    // extended palette slot 2. Rebuild and upload when CGRAM or the colour math changes.
    const uint16_t fallback = gpu ? ppu->cgram[0] & 0x7fffu : sub ? sub->fixedColor : 0;
    const uint16_t bg2_backdrop = sub_bg2 ? (mode1->fixedColor | 0x8000u) : 0;
    const uint32_t fixed_add = !t->changes && !m7 && !sub_bg2 && !sub ? FixedAddFrame(mode1) : 0;
#if SNESDS_VIDEO_MODE0
    // A layer remap changes the source, but the physical palettes
    // remain valid for comparison. Only new slots need full writes.
#if SNESDS_VIDEO_SPLIT_LCD
    if (t->paired && (!m7 || !SharedTextSource(m0, m0_bg, m0_count))) {
        // Unsupported layouts retain the ordinary main-engine path.
        t->paired = false;
        for (row_count = 0; s_register_rows[row_count] < kLines; ++row_count) {}
        s_register_rows[row_count] = kLines;
    }
    const uint16_t *colors = t->paired ? s_main_cgram : ppu->cgram;
    const uint32_t color_gen = t->paired ? s_main_gen : g_sr_ppu_cgram_gen;
    if (t->paired) {
        s_sub_palette_dirty |= s_m0_pal_key != m0_pal_key;
        memcpy(s_sub_layers, m0_bg, sizeof s_sub_layers);
        s_sub_count = m0_count;
    } else {
        t->lcd[0].layout = t->lcd[1].layout = 0;
        t->lcd[0].affine_key = t->lcd[1].affine_key = 0;
    }
#endif
    const bool remapped = s_m0_pal_key != m0_pal_key;
    if (!s_cgram_valid) s_m0_slots_initialized = 0;
    s_m0_pal_key = m0_pal_key;
#else
    const bool remapped = false;
#endif
#if !SNESDS_VIDEO_SPLIT_LCD
    const uint16_t *colors = ppu->cgram;
    const uint32_t color_gen = g_sr_ppu_cgram_gen;
#endif
    if (!s_cgram_valid || remapped || color_gen != s_cgram_gen ||
        s_subscreen_fallback != fallback || s_subtract_color != subtract ||
        s_bg2_backdrop != bg2_backdrop || s_fixed_add != fixed_add) {
        s_subtract_color = subtract;
        s_subscreen_fallback = fallback;
        s_bg2_backdrop = bg2_backdrop;
        s_fixed_add = fixed_add;
        s_cgram_gen = color_gen;
        const bool force = !s_cgram_valid;
        s_cgram_valid = true;
#ifdef SNESDS_FRAMETIME
        ff |= 0x40;
#endif
        // Compare final DS colours. CGRAM generation counts writes, including
        // repeats, and one change can affect several different DS palettes.
        const unsigned targets = fixed_add >> 16;
        const uint16_t add = (uint16_t)fixed_add;
        const uint16_t *bg = colors;
        if (subtract || (targets & 0x23u) || sub_bg2) {
            for (int i = 0; i < 256; i++) s_adjusted[i] = bg[i] & 0x7fff;
            if (subtract)
                for (int i = 0; i < 128; i++)
                    s_adjusted[128 + i] = SubtractColor(s_adjusted[i], subtract);
            if (targets & 3u)
                for (int i = 1; i < 128; i++)
                    s_adjusted[i] = AddColor(s_adjusted[i], add);
            if (targets & 0x20u) s_adjusted[0] = AddColor(s_adjusted[0], add);
            if (sub_bg2) s_adjusted[0] = bg2_backdrop & 0x7fffu;
            bg = s_adjusted;
        }
        StageColors(&s_bg_colors, s_bg_pal_stage, bg, 256, force);
        const uint16_t *obj_colors = colors + 128;
        if (targets & 0x10u) {
            for (int i = 0; i < 128; ++i) s_adjusted[i] = obj_colors[i] & 0x7fff;
            for (int i = 64; i < 128; ++i) s_adjusted[i] = AddColor(s_adjusted[i], add);
            obj_colors = s_adjusted;
        }
        StageColors(&s_obj_colors, s_obj_pal_stage, obj_colors, 128, force);
        const uint16_t *ext = colors;
        bool add_ext = (targets & 4u) != 0;
#if SNESDS_VIDEO_MODE0
        if (m0_count) { ext += m0_bg[0] * 32; add_ext = false; }
        for (int slot = 1; slot < m0_count; ++slot)
            StageColors(&s_m0_colors[slot - 1], s_m0_ext_stage[slot - 1],
                        colors + m0_bg[slot] * 32, 32, slot >= s_m0_slots_initialized);
        if (m0_count > s_m0_slots_initialized) s_m0_slots_initialized = m0_count;
#endif
        s_ext_colors.count = force ? kPaletteFull : 0;
        for (unsigned p = 0; p < 8; ++p) {
            for (unsigned c = 0; c < 4; ++c) {
                uint16_t color = ext[p * 4 + c] & 0x7fff;
                if (add_ext && c) color = AddColor(color, add);
                StageColor(&s_ext_colors, s_ext_pal_stage, p * 5 + c, color);
            }
            StageColor(&s_ext_colors, s_ext_pal_stage, p * 5 + 4, fallback);
        }
        // A short list uses CPU halfword stores. Only DMA sources need a flush.
        if (s_bg_colors.count == kPaletteFull
#ifdef SNESDS_GPU_COMPOSITE
            || s_bg_colors.count
#endif
        ) DC_FlushRange(s_bg_pal_stage, sizeof s_bg_pal_stage);
        if (s_obj_colors.count == kPaletteFull)
            DC_FlushRange(s_obj_pal_stage, sizeof s_obj_pal_stage);
    }

    // A uniform frame loads line 0 once and runs no HBlank DMA for these tables (see
    // HblankRestart), so only line 0 is filled. Otherwise repeated lines copy the line
    // before them.
    bool bg2_low_rows[kLines] = {false};
    bool bg2_priority_bands = false;
    unsigned bg2_low_priority = L->bg[1][1];
    if (!m7 && src[2] && !sub && !sub_bg2 && !subtract && !bg2_band &&
        present[1][0] && present[1][1] && LowBg(L, 1) < 0) {
        bool low_present[3][2];
        memcpy(low_present, present, sizeof low_present);
        low_present[1][1] = false;
        const Layering low = AssignLayering(false, PPU_bg3priority(mode1), low_present,
                                            obj_present, true, false, false, KEEP_BG1_LOW(mode1));
        if (memcmp(low.low_layer, L->low_layer, sizeof L->low_layer) == 0 &&
            memcmp(low.obj, L->obj, sizeof L->obj) == 0 &&
            memcmp(low.bg[0], L->bg[0], sizeof L->bg[0]) == 0 &&
            memcmp(low.bg[2], L->bg[2], sizeof L->bg[2]) == 0 &&
            low.bg[1][0] != L->bg[1][1]) {
            bg2_low_priority = low.bg[1][0];
            bg2_priority_bands = PrepareBg2PriorityBands(t, src[1], &geom[1], bg2_low_rows);
            if (bg2_priority_bands && !t->changes) t->changes = 1;
        }
    }
#if SNESDS_VIDEO_M7_TILE0
    if (m7 && !t->changes) t->changes = 1;
#endif
    const bool uniform = t->changes == 0;
#if SNESDS_VIDEO_SPLIT_LCD
    const int lines = uniform ? 1 : t->paired ? kCaptureRows : kLines;
#else
    const int lines = uniform ? 1 : kLines;
#endif
#if SNESDS_VIDEO_MODE0
    if (m0)
        for (int k = 0; k < lines; k++) {
            if (t->src[k] != k || PPU_mode(&t->regs[k]) != 0) continue;
            const uint32_t by_layer[4] = {t->scroll[k][0], t->scroll[k][1], t->scroll[k][2], t->scroll[k][3]};
            for (int slot = 0; slot < m0_count; slot++) t->scroll[k][slot] = by_layer[m0_bg[slot]];
        }
#endif
#if SNESDS_SPARSE_AFFINE
    const bool sparse = m7 && !uniform && !gpu && L->low_layer[0] < 0 && L->low_layer[1] < 0;
#else
    const bool sparse = false;
#endif
    // Sparse tiled frames often have just one HUD or window split. With
    // no independently changing rows, decide each DMA stream from the
    // captured runs before copying their values over the rest of the screen.
#if SNESDS_3D_LAYER
    // The layers DS BG2 and BG3 scroll with. BG1's low half has its scroll already.
    const int8_t low_scroll[2] = {half3d >= 0 && L->low_layer[0] == 0 ? -1 : L->low_layer[0],
                                  half3d >= 0 && L->low_layer[1] == 0 ? -1 : L->low_layer[1]};
#endif
    const bool text_runs = !uniform && !m7 && !gpu && !bg2_priority_bands &&
        t->changes < kLines / 2;
    if (!sparse && !text_runs) {
        for (int k = 1; k < lines; k++)
            if (t->src[k] != k) memcpy(t->scroll[k], t->scroll[k - 1], 3 * sizeof t->scroll[0][0]);
        for (int bg = 2; bg < 4; bg++) {
#if SNESDS_3D_LAYER
            const int layer = low_scroll[bg - 2];
#else
            const int layer = L->low_layer[bg - 2];
#endif
            if (layer >= 0)
                for (int k = 0; k < lines; k++) t->scroll[k][bg] = t->scroll[k][layer];
        }
    }
    // The first affine frame after tiled BG1 must flush both full planes,
    // even if the SNES did not touch VRAM while the DS page was borrowed.
    if (m7) PrepareMode7(m7, !s_m7_valid);
#if SNESDS_VIDEO_SPLIT_LCD
    if (t->paired) {
        t->use_affine = true;
        s_bands_next = false;
        PrepareViews(t, m0_bg, m0_count);
        goto finish_picture;
    }
#endif
    SnesDs_Blend(mode1, L, m7 != NULL);
#if SNESDS_VIDEO_M7_WINDOW
    // A fixed colour added to the floor inside the colour window, on some Mode 7 line.
    const FrameRegs *m7_window = NULL;
#if SNESDS_RASTER_ROW_INDEX
    for (int row = 0; m7 && row < row_count && !m7_window; ++row) {
        const int k = s_register_rows[row];
#else
    for (int k = 0; m7 && k < kLines && !m7_window; k++) {
#endif
        const FrameRegs *r = &t->regs[k];
        if (t->src[k] == k && PPU_mode(r) == 7 && !PPU_forcedBlank(r) && r->window_h &&
            (r->cgadsub & 0xc1u) == 0x01u) m7_window = r;
    }
    t->use_m7_window = m7_window != NULL;
#if SNESDS_RASTER_ROW_INDEX
    // The window alone repeats with the source. Matrix words in the same
    // DMA record are independent even when no other register changed.
    for (int row = 0; row < row_count; ++row) {
        const int start = s_register_rows[row], end = s_register_rows[row + 1];
        const FrameRegs *r = &t->regs[start];
        const uint32_t window = m7_window && (r->cgadsub & 0xc1u) == 0x01u ? r->window_h : 0;
        for (int k = start; k < end; ++k) t->affine[k][kM7WindowWord] = window;
    }
#else
    for (int k = 0; k < kLines; k++) {
        const FrameRegs *r = &t->regs[t->src[k]];
        t->affine[k][kM7WindowWord] = m7_window && (r->cgadsub & 0xc1u) == 0x01u ? r->window_h : 0;
    }
#endif
    if (m7_window) {
        // The fixed colour's mean level as the DS coefficient, in sixteenths towards white.
        const unsigned c = m7_window->fixedColor;
        const unsigned level = (c & 31u) + (c >> 5 & 31u) + (c >> 10 & 31u);
        s_bldy = (uint16_t)((level * 16u + 46u) / 93u);
        s_bldcnt = BLEND_FADE_WHITE | BLEND_SRC_BG3 | (m7_window->cgadsub & 0x20u ? BLEND_SRC_BACKDROP : 0);
    }
#endif
    int window_bg = -1;
    if (!m7 && !sub && !sub_bg2 && !subtract) {
        if (split < 0) window_bg = 3;
        else if (!src[2] && L->low_layer[0] < 0) window_bg = 2;
    }
#if SNESDS_VIDEO_MODE2_TILT
    // A tilted BG2 is on DS BG3 and leaves its own text layer free.
    if (t->use_tilt) window_bg = L->low_layer[0] < 0 ? 2 : 1;
#endif
    // Decide the entire plan before sprite attributes use the new priorities.
    const bool allow_mode2 = SNESDS_VIDEO_MODE2 && modes_seen == (1u << 2);
    const FixedPlane plane = PlanFixedPlane(t->regs, t->src, lines, window_bg,
        allow_mode2,
#if SNESDS_3D_LAYER
        half3d >= 0,
#else
        false,
#endif
        &s_layering, present);
#if SNESDS_3D_LAYER
    const unsigned priority3d = half3d < 0 ? 0u : L->layer3d >= 0 ? (unsigned)L->layer3d
        : L->bg[0][present[0][half3d] || !present[0][!half3d] ? half3d : !half3d];
#endif
    memset(s_oam_changed, s_front ? 0 : 0xff, sizeof s_oam_changed);
    PrepareObj(&s_obj_regs);
#if SNESDS_OBJ_TABLES > 1
    // A frame that swapped sprite tables part-way down is a split screen: the next one
    // shows a band of each half, if the game gave the bands.
    s_bands_next = s_obj_split && (s_split_top || s_split_lower);
#endif
    PrepareFixedWindow(t, lines, window_bg, plane);
    if (gpu) {
        s_bldcnt = BLEND_ALPHA | BLEND_SRC_BG2 | BLEND_DST_BG0;
        s_bldalpha = 0x1010;
    }
    if (sub_bg2) {
        s_bldcnt = BLEND_ALPHA | 1u | ((2u | 0x20u) << 8);
        s_bldalpha = 0x1010;
    }
    if (sub) {
        s_bldcnt = addend.bg2_only ? BLEND_ALPHA | 2u | (4u << 8)
                                   : BLEND_ALPHA | 4u | addend.in_front | ((4u | addend.behind) << 8);
        s_bldalpha = 0x1010;
    }
    PrepareRasterSubtract(t, lines, !m7 && !sub && !sub_bg2 && !subtract && !t->use_fixed_window);
    PrepareMainLayerWindow(t, L, !m7 && !sub && !sub_bg2 && !t->use_fixed_window &&
                                 !t->use_raster_subtract);
#if SNESDS_VIDEO_MODE3
    if (!m7 && !gpu) PrepareMode3Subtract(t, mode1, L, ppu);
#endif
#if SNESDS_VIDEO_SPLIT_LCD
finish_picture:
#endif
    s_obj_snapped = false;
    // Dirty bits are cleared once per frame, so anything not converted this frame may
    // now be stale: reconvert it in full the next time it is shown.
    uint32_t any_dirty = 0;
    for (int i = 0; i < 128; i++) any_dirty |= g_sr_ppu_vram_dirty[i];
#ifdef SNESDS_FRAMETIME
    ff |= (uint8_t)(map_changed[0] | map_changed[1] << 1 | map_changed[2] << 2 | (any_dirty != 0) << 3 |
                    (split >= 0) << 4 | !uniform << 5);
#endif
    if (any_dirty) {
#if SNESDS_VIDEO_SPARSE_UPDATES && !defined(SNESDS_RASTER_COMPOSITE)
        // Consume both pre- and post-OBJ writes before clearing this frame.
        InvalidateIdleTiles(&s_idle_text, g_sr_ppu_vram_dirty);
#endif
        for (int l = 0; l < 3; l++) {
            if (src[l]) continue;
#if SNESDS_VIDEO_MODE0
            if (l < m0_count) continue;  // a Mode 0 layer converted this frame
#endif
            s_bg_win[l].bpp = 0;
            s_scan[l].key = 0;
            if (l != 2 || L->low_layer[0] < 0) s_map_key[l] = 0;
        }
#if SNESDS_VIDEO_MODE2_TILT
        if (split < 0 && s_map_key[3] != kTiltMapKey) s_map_key[3] = 0;
#else
        if (split < 0) s_map_key[3] = 0;
#endif
        memset(g_sr_ppu_vram_dirty, 0, sizeof g_sr_ppu_vram_dirty);
        for (int w = 0; w < kObjWindows; w++) {
            // A window no snapshot converted this frame may be stale: convert it whole next time.
            if (!(s_obj_live >> w & 1)) { s_obj_win[w].bpp = 0; continue; }
            uint32_t *bits = &g_sr_ppu_vram_dirty[(s_obj_win[w].base_word & 0x7fffu) >> 8];
            for (int b = 0; b < 16; b++) bits[b] |= obj_late[w][b];
        }
    }
    // Subtract maps and the Mode 7 snapshot share storage between frames.
    s_m7_valid = m7 != NULL;

#if SNESDS_VIDEO_SPLIT_LCD
    if (t->paired) {
        if (!s_front || !s_front->paired) SeedSubDisplay();
        goto flush_picture;
    }
#endif
    // Per-line DISPCNT and BGxCNT.
    t->use_affine = m7 != NULL;
#if SNESDS_VIDEO_M7_SPLIT_ADD
    t->split_add = false;
#if SNESDS_VIDEO_M7_STEP_DMA
    t->compact = 0;
#endif
#endif
#if SNESDS_RASTER_ROW_INDEX
    for (int k = 0, row = 0; k < lines; k = (sparse || text_runs) ? s_register_rows[++row] : k + 1) {
#else
    for (int k = 0; k < lines; k++) {
#endif
        if (t->src[k] != k) {  // same registers as the line before
            if (sparse || text_runs) continue;
            t->dispcnt[k] = t->dispcnt[k - 1];
            if (gpu) t->scroll[k][0] = 0;
            t->window_dma[k] = t->window_dma[k - 1];
            t->bgcnt[k][0] = t->bgcnt[k - 1][0];
            t->bgcnt[k][1] = t->bgcnt[k - 1][1];
            if (bg2_priority_bands && !t->use_fixed_window) {
                const unsigned priority = bg2_low_rows[k] ? bg2_low_priority : L->bg[1][1];
                t->bgcnt[k][0] = (t->bgcnt[k][0] & ~(3u << 16)) | (priority << 16);
            }
            continue;
        }
        const FrameRegs *r = &t->regs[k];
        const int mode = PPU_mode(r);
        const uint8_t on = PPU_forcedBlank(r) ? 0 : r->screenEnabled[0];
        // Without extended palettes an 8bpp text layer indexes CGRAM directly.
        uint32_t dispcnt = MODE_1_2D | DISPLAY_SPR_2D | (bg1_8bpp ? 0 : DISPLAY_BG_EXT_PALETTE);
        uint16_t cnt[4] = {s_layer_cnt[0], s_layer_cnt[1], s_layer_cnt[2], s_layer_cnt[3]};
        if (mode == 7) {
            if (on & 1) dispcnt |= DISPLAY_BG3_ACTIVE;
            cnt[3] = (cnt[3] & ~BG_WRAP_ON) | (PPU_m7largeField(r) ? 0 : BG_WRAP_ON);
#if SNESDS_VIDEO_MODE0
        } else if (mode == 0 && m0) {
            for (int slot = 0; slot < m0_count; slot++) {
                if (on & (1u << m0_bg[slot])) dispcnt |= DISPLAY_BG0_ACTIVE << slot;
                cnt[slot] |= BG_PRIORITY(m0_bg[slot] < 2 ? 1 : 2);
            }
#endif
        } else if (mode == 1 || TwoLayerMode(mode)) {
            // Priorities from AssignLayering. A layer drawn only by its low half uses the
            // low half's level. A line can show only layers converted at its depth.
            for (int l = 0; l < (mode == 1 ? 3 : 2); l++) {
                if ((on & (1 << l)) && src[l] && SameLayerDepth(mode, src[l], l))
                    dispcnt |= DISPLAY_BG0_ACTIVE << l;
                const bool high = present[l][1] || !present[l][0];
                cnt[l] |= BG_PRIORITY(L->bg[l][high]);
            }
            for (int bg = 2; bg < 4; bg++) {
                const int layer = L->low_layer[bg - 2];
                if (layer < 0 || !(on & (1 << layer)) || !SameLayerDepth(mode, src[layer], layer)) continue;
                dispcnt |= DISPLAY_BG0_ACTIVE << bg;
                cnt[bg] |= BG_PRIORITY(L->bg[layer][0]);
                if (bg == 3) dispcnt = (dispcnt & ~(uint32_t)7) | MODE_0_2D;
            }
            if (bg2_band && (on & 0x17u) == 2u && SameLayerSource(r, bg2_band, 1)) {
                cnt[1] = bg2_band_cnt;
                if (split == 1) dispcnt &= ~DISPLAY_BG3_ACTIVE;
            }
        }
#if SNESDS_VIDEO_M7_WINDOW
        // Both windows on every line, empty where the SNES window is: with no window
        // enabled the DS applies the brightening to the whole line.
        if (t->use_m7_window) dispcnt |= DISPLAY_WIN0_ON | DISPLAY_WIN1_ON;
#endif
        if (gpu) {
            dispcnt |= DISPLAY_BG0_ACTIVE | ENABLE_3D;
            cnt[0] = BG_PRIORITY(3);
            t->scroll[k][0] = 0;
        }
#if SNESDS_3D_LAYER
        if (half3d >= 0 && (mode == 1 || mode == 2) && (on & 1)) {
            dispcnt |= DISPLAY_BG0_ACTIVE | ENABLE_3D;
            cnt[0] = (uint16_t)((cnt[0] & ~3u) | BG_PRIORITY(priority3d));
        }
#endif
#if SNESDS_VIDEO_MODE2_TILT
        // The affine layer takes the place of BG2's text layer. Without extended
        // palettes its pixels index CGRAM. The other layers have 16-colour tiles.
        if (t->use_tilt)
            dispcnt = (dispcnt & ~(uint32_t)(7u | DISPLAY_BG1_ACTIVE | DISPLAY_BG_EXT_PALETTE)) | MODE_3_2D;
#endif
        if (subtract && FixedSubtractLine(r)) {
            for (int bg = 0; bg < 4; bg++)
                if (bg < 2 || L->low_layer[bg - 2] >= 0)
                    cnt[bg] = (cnt[bg] & ~BG_MAP_BASE(31)) | BG_MAP_BASE(s_subtract_map[bg].base);
        }
        if (sub && SubscreenBg3Line(r)) {
            dispcnt |= DISPLAY_BG2_ACTIVE;
            for (int l = 0; l < 4; l++) cnt[l] += (addend.behind >> l) & 1u;
            cnt[2] = s_layer_cnt[2] | BG_PRIORITY(addend.priority);
        }
        if (sub_bg2) {
            dispcnt |= DISPLAY_BG1_ACTIVE;
            // On a tie BG0 stays in front of BG1, and OBJ stays above both.
            // Lower-priority sprites cannot come between the blend operands.
            cnt[1] = s_layer_cnt[1] | (cnt[0] & 3u);
        }
        const bool window_on = t->use_fixed_window && FixedWindowLine(r, plane.mode2);
        // Mode 2 keeps one control word for every line, so that only the window and
        // the layer enables need HBlank DMA.
        const bool window_cnt = window_on || (plane.mode2 && mode == 2);
        if (mode == 1 && (window_cnt || t->window_obj_math)) {
            for (int bg = 0; bg < 4; bg++) cnt[bg] += 2;
        }
        if (window_cnt) {
            const int bg = t->window_bg;
            cnt[bg] = BG_TILE_BASE(kFixedTile / 16384) | BG_MAP_BASE(kMapOffset[bg] / 2048) | BG_PRIORITY(1);
        }
        if (window_on) {
            const int bg = t->window_bg;
            if (bg == 3) dispcnt = (dispcnt & ~(uint32_t)7) | MODE_0_2D;
            dispcnt |= DISPLAY_BG0_ACTIVE << bg;
            if ((uint16_t)r->window_h) dispcnt |= DISPLAY_WIN0_ON;
            if (r->window_h >> 16) dispcnt |= DISPLAY_WIN1_ON;
        }
        t->window_dma[k] = t->window_moves ? r->window_h : (uint32_t)r->fixedColor << 16;
        if (on & 0x10) dispcnt |= DISPLAY_SPR_ACTIVE;
        if (t->use_layer_window) {
            MainLayerWindow window;
            (void)DecodeMainLayerWindow(r, L, &window);
            t->window_dma[k] = 0;
            if (window.inside != window.outside) {
                if (window.left > window.right)
                    dispcnt &= ~((uint32_t)(~window.outside & 0x1fu) << 8);
                else if (window.left == 0 && window.right == 255)
                    dispcnt &= ~((uint32_t)(~window.inside & 0x1fu) << 8);
                else {
                    dispcnt |= DISPLAY_WIN0_ON;
                    t->window_dma[k] = WindowRange(window.left, window.right);
#if SNESDS_VIDEO_MODE2
                    if (window.second) {
                        dispcnt |= DISPLAY_WIN1_ON;
                        t->window_dma[k] |= (uint32_t)window.second << 16;
                    }
#endif
                }
            }
        }
#ifdef SNESDS_LAYER_MASK  // test builds: show only these DISPCNT layer bits (0x1f00)
        dispcnt &= ~(uint32_t)0x1f00 | (SNESDS_LAYER_MASK);
#endif
        if (bg2_priority_bands && bg2_low_rows[k] && !t->use_fixed_window)
            cnt[1] = (cnt[1] & ~3u) | BG_PRIORITY(bg2_low_priority);
        t->dispcnt[k] = dispcnt;
        t->bgcnt[k][0] = cnt[0] | (uint32_t)cnt[1] << 16;
        t->bgcnt[k][1] = cnt[2] | (uint32_t)cnt[3] << 16;
    }

    // Brightness from the first line (no per-line fades yet). Forced blank on that line
    // blacks the whole screen: a DS line with no layers would show the backdrop colour.
    // Mode 2 can use forced blank around a short visible band for
    // VRAM transfers. Use the brightness of its first visible layer.
    const FrameRegs *brightness = mode2_order ? mode1 : &t->regs[0];
    s_forced_blank = PPU_forcedBlank(brightness);
    s_brightness = s_forced_blank ? -16 : PPU_brightness(brightness) * 16 / 15 - 16;
    // A HUD scroll split can leave all the control registers constant.
    // Use HBlank DMA for a register group only if one of its values changes.
#if SNESDS_RASTER_ROW_INDEX
    const uint8_t *runs = text_runs ? s_register_rows : NULL;
#else
    const uint8_t *runs = NULL;
#endif
    if (text_runs) {
        const TextRaster change = StageTextControls(t->src, runs, lines, t->scroll, t->bgcnt,
            t->dispcnt, t->use_fixed_window || t->use_layer_window ? t->window_dma : NULL,
#if SNESDS_3D_LAYER
            fourth_scroll, low_scroll);
#else
            DISPLAY_BG3_ACTIVE, L->low_layer);
#endif
        t->raster_scroll = change.scroll;
        t->raster_bgcnt = change.bgcnt;
        t->raster_dispcnt = change.dispcnt;
    } else
#if SNESDS_SPARSE_AFFINE
    if (sparse) {
        PrepareAffineControls(t);
#if SNESDS_VIDEO_M7_SPLIT_ADD
        t->split_add = PrepareSplitAdd(t);
#endif
    } else
#endif
    {
        t->raster_scroll = !uniform;
        uint32_t bgcnt_change = 0, dispcnt_change = 0;
        for (int k = 1; k < lines; ++k) {
            bgcnt_change |= (t->bgcnt[k][0] ^ t->bgcnt[0][0]) |
                            (t->bgcnt[k][1] ^ t->bgcnt[0][1]);
            dispcnt_change |= t->dispcnt[k] ^ t->dispcnt[0];
        }
        t->raster_bgcnt = bgcnt_change != 0;
        t->raster_dispcnt = dispcnt_change != 0;
    }
    PlanBlankLines(t, runs);
    if (t->raster_dispcnt && !t->use_affine) {
        if (runs) EnableRunsEarly(t->dispcnt, (unsigned)lines, runs);
        else EnableLayersEarly(t->dispcnt, (unsigned)lines);
    }
    t->window_dma[kLines] = t->window_dma[kLines - 1];
#if SNESDS_SPARSE_AFFINE
#if SNESDS_VIDEO_M7_SPLIT_ADD
    if (t->use_affine && !t->split_add) {
#if SNESDS_VIDEO_M7_AUTO_STEP
        bool active = Mode7LayerOn(t, 0);
#endif
        for (int k = 0; k < kLines; ++k) {
            t->affine[k][5] = kLines | kLines << 16;
            t->affine[k][6] = 0x001f3f3f;
#if SNESDS_VIDEO_M7_AUTO_STEP
            // Title and menu planes can have a different layout from a
            // split field. Never advance through an inactive line or wrap.
            const bool next = k + 1 < kLines && Mode7LayerOn(t, k + 1);
            SetMode7RowStep(t->affine[k], active && next ? t->affine[k + 1] : NULL);
            active = next;
#endif
        }
#if SNESDS_VIDEO_M7_STEP_DMA
        t->compact = CompactFixedWindows(t);
#endif
    }
#endif
#endif
#if SNESDS_VIDEO_M7_TILE0
    // Indexed rows are now expanded for every changing control word.
    // The track edge can move even within a run of identical registers.
    t->fill_words = 0;
    t->fill_mask_dma = false;
    if (m7) PrepareMode7Fill(t);
    else s_fill_map_ready = false;
#endif
    t->raster_affine = t->use_affine;
#if !SNESDS_VIDEO_M7_TILE0 && !SNESDS_VIDEO_M7_WINDOW
    if (t->use_affine) t->raster_affine = !SetAffineLineStep(t);
#endif
#if SNESDS_TILED_RASTER_VRAM
    if (LocalTextRaster(t)) StageTextRaster(t);
    else
#endif
#if SNESDS_VIDEO_M7_STEP_DMA
    if (!t->compact)
#endif
    {
#if SNESDS_SPARSE_AFFINE
#if SNESDS_VIDEO_M7_SPLIT_ADD
        if (t->split_add) {
            FlushRasterTable(t->backdrop, sizeof t->backdrop[0], true);
            if (t->raster_scroll) FlushRasterTable(t->split_scroll, sizeof t->split_scroll[0], true);
        } else
#else
        if (sparse) {
            // PrepareAffineControls already mirrored the visible ranges
            // and wrote the row-zero guard. Publish the entire DMA source.
            if (t->raster_scroll) DC_FlushRange(t->scroll, sizeof t->scroll);
        } else
#endif
#endif
        if (t->raster_scroll) FlushRasterTable(t->scroll, sizeof t->scroll[0], t->use_affine || SNESDS_REPEAT_TILED_RASTER);
        if (t->raster_affine) {
#if SNESDS_VIDEO_M7_VRAM_G
            PlanAffineUpload(t);
#endif
#if SNESDS_VIDEO_M7_TILE0
            if (t->fill_words)
                FlushRasterTable(s_raster[s_back].fill, t->fill_words * sizeof(uint32_t), true);
            else
#endif
                FlushRasterTable(&t->affine, sizeof t->affine[0], true);
        }
        if (t->raster_bgcnt) FlushRasterTable(&t->bgcnt, sizeof t->bgcnt[0], t->use_affine || SNESDS_REPEAT_TILED_RASTER);
        if (t->raster_dispcnt) FlushRasterTable(&t->dispcnt, sizeof t->dispcnt[0], t->use_affine || SNESDS_REPEAT_TILED_RASTER);
    }
    if (!uniform && (t->use_fixed_window || t->use_layer_window))
        FlushRasterTable(t->window_dma, sizeof t->window_dma[0], SNESDS_REPEAT_TILED_RASTER);
#if SNESDS_VIDEO_SPLIT_LCD
flush_picture:
#endif
    FlushUpdates(&s_bg3_upload, s_bg3_tile_stage);
    for (int l = 0; l < 4; l++)
        FlushUpdates(&s_map_upload[l], s_map_stage[l]);
    for (int half = 0; half < SNESDS_OBJ_TABLES; half++) {
        WordUpdates *plan = &s_obj_upload[half];
        plan->count = 0;
        for (uint32_t rows = s_obj_changes[half].rows; rows; rows &= rows - 1u) {
            const unsigned row = __builtin_ctz(rows);
            MarkMask(plan, s_obj_changes[half].tiles[row], row * 256u, 8);
        }
        FlushUpdates(plan, s_obj_tile_stage[half]);
    }
    s_regs_valid = false;
#if SNESDS_PRESENT_ON_CHANGE
    RecordPresent(ppu);
#if SNESDS_3D_LAYER
    // Only a frame whose every shown line puts the 3D layer in BG1's place, with neither
    // half of BG1 on another DS BG, hides BG1. Its tile and map writes then wait for the
    // next present for another reason; they stay dirty until converted.
    s_shown_bg1_hidden = half3d >= 0 && !KEEP_BG1_LOW(mode1) && L->low_layer[0] != 0 &&
        L->low_layer[1] != 0 && !sub && !sub_bg2 && !(modes_seen & ~6u);
#endif
#endif
#if defined(SNESDS_GPU_COMPOSITE) || SNESDS_3D_LAYER
    const int irq = enterCriticalSection();
#endif
#ifdef SNESDS_GPU_COMPOSITE
    s_gpu_back = gpu;
    if (gpu) glFlush(0);
#endif
#if SNESDS_3D_LAYER
    // The 3D engine swaps at the first VBlank after this command, the one that
    // commits this frame: the 3D picture and the other layers change together.
    SnesDs_VideoHwIssue3dSwap();
#endif
    s_pending = true;
#if defined(SNESDS_GPU_COMPOSITE) || SNESDS_3D_LAYER
    leaveCriticalSection(irq);
#endif
#ifdef SNESDS_FRAMETIME
    g_snesds_prep_ticks += SnesDs_Clock() - ft0;
    g_snesds_prep_flags |= ff;
#endif
}

static int VideoUploadChannel(bool keep_raster)
{
    if (!keep_raster) {
        HblankStop();
        return 3;
    }
    // The front frame can repeat its raster tables if an upload runs late.
    // Keep its channels armed until the back frame is ready to publish.
    for (int ch = 3; ch >= 0; --ch)
        if (!dmaBusy(ch)) return ch;
    return -1;
}

SNESRECOMP_HOT_DISPATCH(CopyVideoWords)
static void CopyVideoWords(int channel, const void *source, void *destination, unsigned bytes)
{
    if (channel >= 0) {
        dmaCopyWords(channel, source, destination, bytes);
        return;
    }
    // A split Mode 7 scene can already use all four DMA channels.
    const uint32_t *src = source;
    volatile uint32_t *dst = destination;
#if SNESDS_FAST_RESIDENT && defined(__arm__) && !defined(__thumb__)
    // Only staged, word-aligned video memory is copied here. Keep the
    // raster DMA channels armed and issue one burst per cache line.
    unsigned blocks = bytes >> 5;
    if (blocks) {
        __asm__ volatile (
            "1: ldmia %[s]!, {r3-r10}\n\t"
            "stmia %[d]!, {r3-r10}\n\t"
            "subs %[count], %[count], #1\n\t"
            "bne 1b"
            : [s] "+&r"(src), [d] "+&r"(dst), [count] "+&r"(blocks)
            :
            : "r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10", "cc", "memory");
        bytes &= 31u;
    }
#else
    while (bytes >= 32) {
        const uint32_t a = src[0], b = src[1], c = src[2], d = src[3];
        const uint32_t e = src[4], f = src[5], g = src[6], h = src[7];
        dst[0] = a; dst[1] = b; dst[2] = c; dst[3] = d;
        dst[4] = e; dst[5] = f; dst[6] = g; dst[7] = h;
        src += 8;
        dst += 8;
        bytes -= 32;
    }
#endif
    for (unsigned i = 0; i < bytes / sizeof *dst; ++i)
        dst[i] = src[i];
}

static void CopyUpdates(int channel, const WordUpdates *plan, const void *src, void *dst)
{
    for (unsigned i = 0; i < plan->count; ++i) {
        const UploadSpan s = plan->spans[i];
        const unsigned bytes = (s.end - s.first) * 4u;
        CopyVideoWords(bytes >= kDmaBytes ? channel : -1, (const uint8_t *)src + s.first * 4u,
                       (uint8_t *)dst + s.first * 4u, bytes);
    }
}

#if SNESDS_VIDEO_SPLIT_LCD
#include "video_split.inc"
#endif

static void UploadVideo(int channel)
{
#ifdef SNESDS_GPU_COMPOSITE
    if (s_gpu_back) {
        if (!s_gpu_front || s_bg_colors.count) {
            if (!s_gpu_front && !s_bg_colors.count) DC_FlushRange(s_bg_pal_stage, 128 * sizeof(uint16_t));
            vramSetBankG(VRAM_G_LCD);
            CopyVideoWords(channel, s_bg_pal_stage, VRAM_G, 128 * sizeof(uint16_t));
            vramSetBankG(VRAM_G_TEX_PALETTE_SLOT0);
        }
    }
#endif
#if SNESDS_VIDEO_SPLIT_LCD
    const bool paired = s_tables[s_back].paired;
    const bool fresh = !s_front || !s_front->paired;
    if (paired) UploadSubDisplay(channel, fresh);
#endif
#if SNESDS_VIDEO_BG_STAGE_D
    for (unsigned layer = 0; layer < kTextStages; ++layer) {
        const unsigned base = layer == kTextBand ? kBg2BandTiles : kTileBase[layer];
        CopyUpdates(channel, &s_text_upload[layer], (const void *)TextStage(layer),
                    (uint8_t *)BG_GFX + base);
    }
#endif
    CopyUpdates(channel, &s_bg3_upload, s_bg3_tile_stage, (uint8_t *)BG_GFX + kTileBase[2]);
#if SNESDS_VIDEO_SPARSE_UPDATES
    const unsigned planes = Mode7NeedsTextPage(&s_tables[s_back]) ? 1 : 2;
    for (unsigned plane = 0; plane < planes; ++plane) {
        const PlaneUpdates *p = &s_m7_upload[plane];
        const uint8_t *stage = (const uint8_t *)s_subtract_stage + plane * kMode7PlaneBytes;
        uint8_t *dest = (uint8_t *)BG_GFX + (plane ? kTilesM7 : kMapM7);
        for (unsigned i = 0; i < p->count; ++i) {
            const unsigned first = p->ranges[i].first, size = p->ranges[i].end - first;
            CopyVideoWords(size >= kSmallUpload ? channel : -1, stage + first, dest + first, size);
#if SNESDS_VIDEO_SPLIT_LCD
            if (paired && !fresh)
                CopyVideoWords(size >= kSmallUpload ? channel : -1, stage + first,
                               (uint8_t *)BG_GFX_SUB + (plane ? kSubTiles7 : kMapM7) + first, size);
#endif
        }
    }
#else
    if (s_m7_upload.end) {
        const unsigned start = s_m7_upload.first;
        const unsigned bytes = s_m7_upload.end - start;
        const uint8_t *stage = (const uint8_t *)s_subtract_stage + start;
        CopyVideoWords(channel, stage, (uint8_t *)BG_GFX + kMapM7 + start, bytes);
        CopyVideoWords(channel, stage + kMode7PlaneBytes, (uint8_t *)BG_GFX + kTilesM7 + start, bytes);
    }
#endif
    for (int l = 0; l < 4; l++)
        CopyUpdates(channel, &s_map_upload[l], s_map_stage[l], (uint8_t *)BG_GFX + kMapOffset[l]);
    for (int i = 0; i < 4; i++)
        if (s_subtract_map[i].bytes)
            CopyVideoWords(channel, s_subtract_stage[i], (uint8_t *)BG_GFX + s_subtract_map[i].base * 2048,
                           s_subtract_map[i].bytes);
    for (int half = 0; half < SNESDS_OBJ_TABLES; half++)
        CopyUpdates(channel, &s_obj_upload[half], s_obj_tile_stage[half],
                    (uint8_t *)SPRITE_GFX + half * sizeof s_obj_tile_stage[0]);
    if (s_bg2_band_bytes)
        CopyVideoWords(channel, s_bg2_band_map, (uint8_t *)BG_GFX + kMapM7, s_bg2_band_bytes);
#if SNESDS_VIDEO_SPLIT_LCD
    if (paired) CopyVideoWords(channel, s_oam_stage, OAM, 1024);
    else
#endif
        WriteSpriteWords((volatile uint32_t *)OAM, s_oam_stage, s_oam_changed);
    if (s_bg_colors.count == kPaletteFull)
        CopyVideoWords(channel, s_bg_pal_stage, BG_PALETTE, sizeof s_bg_pal_stage);
    else if (s_bg_colors.count)
        WriteColors(&s_bg_colors, s_bg_pal_stage, BG_PALETTE, 256, 256);
    if (s_obj_colors.count == kPaletteFull)
        CopyVideoWords(channel, s_obj_pal_stage, SPRITE_PALETTE, sizeof s_obj_pal_stage);
    else if (s_obj_colors.count)
        WriteColors(&s_obj_colors, s_obj_pal_stage, SPRITE_PALETTE, 256, 256);
    s_bg_colors.count = s_obj_colors.count = 0;

    bool extended = s_ext_colors.count != 0;
#if SNESDS_VIDEO_MODE0
    extended |= s_m0_colors[0].count || s_m0_colors[1].count;
#endif
    if (extended) {
        vramSetBankF(VRAM_F_LCD);
        WriteColors(&s_ext_colors, s_ext_pal_stage, VRAM_F, 5, 40);
        s_ext_colors.count = 0;
#if SNESDS_VIDEO_MODE0
        for (int i = 0; i < 2; ++i) {
            WriteColors(&s_m0_colors[i], s_m0_ext_stage[i], VRAM_F + (16 - 8 * i) * 256, 4, 32);
            s_m0_colors[i].count = 0;
        }
#endif
        vramSetBankF(VRAM_F_BG_EXT_PALETTE_SLOT23);
    }
#if SNESDS_VIDEO_SPLIT_LCD
    if (paired && s_tables[s_back].effect_changes) UploadViewEffect(&s_tables[s_back]);
#endif
}

static bool Commit(bool keep_raster)
{
#ifdef SNESDS_RASTER_COMPOSITE
    if (s_output_back != kTiled) {
        HblankStop();
        s_output_front = s_output_back;
        videoSetMode(s_output_front == kBitmapB ? MODE_FB1 : MODE_FB3);
        setBrightness(1, 0);
        return true;
    }
#endif
    LineTables *next = &s_tables[s_back];
    if (!s_uploaded) {
        UploadVideo(VideoUploadChannel(keep_raster));
        s_uploaded = true;
    }
    // A VBlank that began on time can still run long. Keep the pending
    // frame and the active DMA stream until we can publish from row zero.
    if (keep_raster && !RasterPublishWindow(REG_VCOUNT)) {
#if SNESDS_REPEAT_TILED_RASTER
        ++g_snesds_video_hw_stats.late_upload;
#endif
        return false;
    }
    // Allow at least 32 lines before the register deadline for the final
    // 16 KiB DMA (about seven lines on hardware). Retry with the same
    // staged bytes on a late VBlank, without exposing them to tiled BG1.
    if (Mode7NeedsTextPage(next) && REG_VCOUNT > kLastRasterPublishLine - 32) {
        HblankRestart(s_front, keep_raster);
        return false;
    }
#ifdef SNESDS_GPU_COMPOSITE
    if (s_gpu_back) g_snesds_gpu_frames++;
    s_gpu_front = s_gpu_back;
#endif
#ifdef SNESDS_RASTER_COMPOSITE
    s_output_front = kTiled;
#endif
    setBrightness(1, s_brightness);
    REG_BLDCNT = s_bldcnt;
    REG_BLDALPHA = s_bldalpha;
#if SNESDS_VIDEO_MODE3
    REG_BLDY = s_bldy;
#endif
    if (next->use_fixed_window) {
        REG_WIN0H = (uint16_t)next->window_h;
        REG_WIN1H = (uint16_t)(next->window_h >> 16);
        REG_WIN0V = kLines;
        REG_WIN1V = kLines;
        REG_WININ = 0x3f3f;  // all layers and colour math inside either window
        REG_WINOUT = 0x1fu & ~(1u << next->window_bg);
        if (next->window_moves) BG_PALETTE[241] = next->window_color;
    } else if (next->use_layer_window) {
        REG_WIN0V = kLines;
#if SNESDS_VIDEO_MODE2
        REG_WIN1V = kLines;
        REG_WININ = next->layer_window_inside * 0x101u;
#else
        REG_WININ = next->layer_window_inside;
#endif
        REG_WINOUT = next->layer_window_outside;
    }
#if SNESDS_VIDEO_M7_WINDOW
    else if (next->use_m7_window) {
        REG_WIN0V = kLines;
        REG_WIN1V = kLines;
        REG_WININ = 0x3f3f;  // every layer, and the brightening, inside either window
        REG_WINOUT = 0x1f;   // every layer and no effect outside
        REG_BLDY = s_bldy;
    }
#endif
    if (!HblankRestart(next, keep_raster)) return false;
#if SNESDS_VIDEO_M7_STEP_DMA
    if (next->compact && next->split_add) ++g_snesds_video_hw_stats.step_frames;
#endif
    s_front = next;
    s_back ^= 1;
    s_uploaded = false;
    return true;
}

// Every vblank: upload a prepared frame if there is one, else just restart the HBlank
// tables. The game loop never waits for vblank unless it is ahead of the display.
#ifdef SNESDS_REPLAY_CHECKPOINT
volatile uint32_t g_snesds_vblank_overruns;
#endif

#if SNESDS_HW_TRACE
#if SNESDS_HW_TRACE_SAMPLE
// Check readable line controls against the active table. The affine origin
// registers are write-only. Never infer an origin from a successful check.
uint16_t SnesDs_VideoHwSampleRaster(void)
{
    const LineTables *t = s_front;
    if (!t || !t->use_affine) return 0xffff;
    const unsigned line = REG_VCOUNT;
    if (line >= kLines || (REG_DISPSTAT & DISP_IN_HBLANK)) return 0xffff;
    const uint32_t display = REG_DISPCNT;
    const uint32_t bg01 = REG_BG0CNT | ((uint32_t)REG_BG1CNT << 16);
    const uint32_t bg23 = REG_BG2CNT | ((uint32_t)REG_BG3CNT << 16);
    if ((REG_DISPSTAT & DISP_IN_HBLANK) || line != REG_VCOUNT) return 0xffff;
#if SNESDS_VIDEO_SPLIT_LCD
    if (t->paired) {
        const LcdRaster *lcd = t->lcd;
        const bool text = lcd->words == 16;
        const uint32_t expected = text ? s_raster[t == &s_tables[1]].lcd[0][line * 16] : lcd->bg23;
        unsigned mismatch = ((display ^ t->dispcnt[text ? line : 0]) & 0xff07u) != 0;
        if (bg01 != lcd->bg01) mismatch |= 2;
        if (bg23 != expected) mismatch |= 4;
        return (uint16_t)(line | (mismatch << 8));
    }
#endif
    const unsigned bg = t->raster_bgcnt ? line : 0;
    const unsigned ds = t->raster_dispcnt ? line : 0;
    unsigned mismatch = 0;
    if ((display ^ t->dispcnt[ds]) & 0xff07u) mismatch |= 1;
    if (bg01 != t->bgcnt[bg][0]) mismatch |= 2;
    if (bg23 != t->bgcnt[bg][1]) mismatch |= 4;
    return (uint16_t)(line | (mismatch << 8));
}
#endif

static unsigned TraceDmaMask(void)
{
    unsigned mask = 0;
    for (int ch = 0; ch < 4; ++ch)
        if (DMA_CR(ch) & DMA_ENABLE) mask |= 1u << ch;
    return mask;
}

static void TraceVblank(u32 vblank, unsigned enter, unsigned dma_before,
                         unsigned flags, unsigned mode7_bytes)
{
    const unsigned rearmed = REG_VCOUNT;
    uint32_t origin = 0;
    if (s_front && s_front->use_affine) {
        flags |= SNESDS_TRACE_VIDEO_MODE7;
        if (s_front->raster_affine) flags |= SNESDS_TRACE_VIDEO_RASTER_AFFINE;
        origin = s_front->affine[0][kM7TrackWord + 3];
    }
    SnesDs_HwTraceVideo(vblank, enter, rearmed, flags, dma_before, TraceDmaMask(),
                        origin, mode7_bytes);
}
#endif

#if !SNESDS_VIDEO_M7_KEEP_PRIORITY
_Static_assert(kArm7RamPriority == ARM7_MAIN_RAM_PRIORITY, "EXMEMCNT priority mask");
static int s_original_priority = -1;

// Use the published front, including when a late upload repeats it.
// A prepared frame can still be deferred until the next VBlank.
static void NextPriority(unsigned vblank)
{
    bool affine = s_front && s_front->use_affine;
#ifdef SNESDS_RASTER_COMPOSITE
    affine = affine && s_output_front == kTiled;
#endif
    SetMode7RamPriority(&REG_EXMEMCNT, &s_original_priority, affine,
                        SNESDS_M7_CAPTURE_AB, vblank);
}
#endif

#if SNESDS_M7_CAPTURE
#include "m7_capture.inc"
#endif
static void VblankHandler(void)
{
    extern u32 g_snesds_vblanks;
    g_snesds_vblanks++;
#if SNESDS_VIDEO_SPLIT_LCD
    if (s_halted) return;
#endif
#if SNESDS_3D_TEXTURES
    // First: these few words must land before the 3D engine starts at line 215.
    Apply3dUploads();
#endif
#if SNESDS_3D_REFRESH
    bool published = false;
#endif
    const unsigned enter = REG_VCOUNT;
    // Palette subtraction has only a single DMA source frame. Other
    // tiled streams can survive a late VBlank when replay is enabled.
    const bool keep_raster = (SNESDS_REPEAT_TILED_RASTER && (!s_front || !s_front->use_raster_subtract)) ||
                             (s_front && s_front->use_affine) ||
                             (s_pending && s_tables[s_back].use_affine);
#if SNESDS_M7_CAPTURE
    const LineTables *shown = s_front;
    M7Frame *record = BeginM7Capture(enter, g_snesds_vblanks);
#endif
#if SNESDS_HW_TRACE
    const unsigned dma_before = TraceDmaMask();
#if SNESDS_HW_TRACE_SAMPLE
    g_snesds_trace_irq_start = SnesDs_Clock();
#endif
    unsigned flags = s_pending ? SNESDS_TRACE_VIDEO_PENDING : 0;
    unsigned mode7_bytes = 0;
#endif
#if SNESDS_REPEAT_TILED_RASTER
#if SNESDS_TILED_RASTER_VRAM
    if (s_front && LocalTextRaster(s_front) &&
        ((s_front->raster_scroll && !dmaBusy(1)) || (s_front->raster_dispcnt && !dmaBusy(2))))
        ++g_snesds_video_hw_stats.raster_lost;
#endif
    if (!RasterPublishWindow(enter) || (s_pending && !s_uploaded && enter > kLastMode7UploadLine))
        ++g_snesds_video_hw_stats.late_irq;
#endif
    if (keep_raster && !RasterPublishWindow(enter)) {
        // The duplicate table can finish an active scan after a missed IRQ.
#if SNESDS_M7_CAPTURE
        EndM7Capture(record, shown);
#endif
#if SNESDS_VIDEO_M7_STEP_DMA
        ++g_snesds_video_hw_stats.raster_late;
#endif
#if SNESDS_HW_TRACE
        TraceVblank(g_snesds_vblanks, enter, dma_before, flags | SNESDS_TRACE_VIDEO_DEFERRED, 0);
#endif
        return;
    }
    if (s_pending && (!keep_raster || s_uploaded || enter <= kLastMode7UploadLine)) {
#if SNESDS_HW_TRACE
#if SNESDS_VIDEO_SPARSE_UPDATES
        const bool held_tiles = Mode7NeedsTextPage(&s_tables[s_back]);
        if (!s_uploaded)
            for (unsigned plane = 0; plane < (held_tiles ? 1u : 2u); ++plane)
                for (unsigned i = 0; i < s_m7_upload[plane].count; ++i) {
                    const UploadSpan span = s_m7_upload[plane].ranges[i];
                    mode7_bytes += span.end - span.first;
                }
#else
        if (!s_uploaded && s_m7_upload.end)
            mode7_bytes = 2u * (s_m7_upload.end - s_m7_upload.first);
#endif
#endif
        if (Commit(keep_raster)) {
#ifdef SNESDS_REPLAY_CHECKPOINT
            if (REG_VCOUNT < kLines) ++g_snesds_vblank_overruns;
#endif
            s_pending = false;
#if SNESDS_3D_REFRESH
            published = true;
#endif
            g_snesds_video_hw_stats.commits++;
#if SNESDS_HW_TRACE
#if SNESDS_VIDEO_SPARSE_UPDATES
            if (held_tiles) mode7_bytes += kMode7PlaneBytes;
#endif
            flags |= SNESDS_TRACE_VIDEO_COMMIT;
#endif
        }
    } else {
#ifdef SNESDS_RASTER_COMPOSITE
        if (s_output_front != kTiled) return;
#endif
        // A late VBlank can still restart the front frame's DMA before
        // scanout if there is too little time to upload the next frame.
        HblankRestart(s_front, keep_raster);
    }
#if SNESDS_M7_CAPTURE
    EndM7Capture(record, shown);
#elif !SNESDS_VIDEO_M7_KEEP_PRIORITY
    NextPriority(g_snesds_vblanks);
#endif
#if SNESDS_VIDEO_M7_STEP_DMA
    if (keep_raster && (s_pending || REG_VCOUNT < kLines))
        ++g_snesds_video_hw_stats.raster_late;
#endif
#if SNESDS_HW_TRACE
    if (s_pending) flags |= SNESDS_TRACE_VIDEO_DEFERRED;
    TraceVblank(g_snesds_vblanks, enter, dma_before, flags, mode7_bytes);
#endif
#if SNESDS_3D_REFRESH
    Refresh3d(published);
#endif
}

void SnesDs_VideoHwCommit(void) {}  // kept for the call site; commits happen in vblank

#endif // !SNESDS_VIDEO_DUAL_SCREEN
