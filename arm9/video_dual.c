#include "video.h"

#if SNESDS_VIDEO_DUAL_SCREEN
#include <nds.h>

#include "snesds_shared.h"
#include "snes/ppu.h"
#include "snesrecomp/platform_hooks.h"

#if SNESDS_ARM7_PCM_VRAM || SNESDS_VIDEO_SW
#error The dual-screen renderer needs VRAM C and owns hardware video scanout
#endif

// The DS scales the two 112-line SNES viewports independently. Main BG
// has room for two full 256x256 bitmaps for unsplit scenes. Sub BG needs
// only 112 rows per buffer, so its two views fit in one 128 KiB bank.
enum { kWidth = 256, kBand = 112, kDsRows = 192 };
enum { kMainStride = kWidth * 256, kSubStride = kWidth * 128 };
static uint32_t s_row[kWidth];
static volatile bool s_pending;
static bool s_sub_mapped, s_allow_split, s_top_mode7, s_split;
static uint32_t s_first_oam;
static unsigned s_back, s_lines;
static int s_crop;
SnesDsVideoHwStats g_snesds_video_hw_stats;

static inline uint32_t Bgr555(uint32_t rgb)
{
    return 0x8000u | (rgb >> 19 & 31u) | (rgb >> 6 & 0x3e0u) | (rgb << 7 & 0x7c00u);
}

static void DrawLine(const Ppu *ppu, int line)
{
    const unsigned y = (unsigned)(line - 1);
    if (y >= 2 * kBand) return;
    if (!y) s_first_oam = g_sr_ppu_oam_gen;
    if (PPU_mode(ppu) == 7 && !PPU_forcedBlank(ppu)) {
        if (y < kBand) s_top_mode7 = true;
        else if (s_allow_split && s_top_mode7 && s_first_oam != g_sr_ppu_oam_gen)
            s_split = true;
    }

    ppu_renderPlatformLine((Ppu *)ppu, line, s_row);
    volatile uint32_t *main = (volatile uint32_t *)(BG_GFX + s_back * kMainStride + y * kWidth);
    volatile uint32_t *sub = NULL;
    if (y >= kBand) {
        volatile uint16_t *base = s_sub_mapped ? BG_GFX_SUB : VRAM_C;
        sub = (volatile uint32_t *)(base + s_back * kSubStride + (y - kBand) * kWidth);
    }
    for (unsigned x = 0; x < kWidth; x += 2) {
        const uint32_t pair = Bgr555(s_row[x]) | Bgr555(s_row[x + 1]) << 16;
        main[x / 2] = pair;
        if (sub) sub[x / 2] = pair;
    }
    ++s_lines;
}

static void Vblank(void)
{
    extern u32 g_snesds_vblanks;
    ++g_snesds_vblanks;
    if (!s_pending || REG_VCOUNT < kDsRows) return;

    if (!s_sub_mapped) {
        vramSetBankH(VRAM_H_LCD);
        vramSetBankC(VRAM_C_SUB_BG);
        s_sub_mapped = true;
    }

    // Bitmap bases are measured in 16 KiB. Use hardware scaling only;
    // both buffers contain each SNES row once.
    REG_BG3CNT = BG_BMP16_256x256 | BG_BMP_BASE(s_back * 8);
    REG_BG3PA = 256;
    REG_BG3PB = REG_BG3PC = 0;
    REG_BG3PD = s_split ? (kBand * 256 + kDsRows / 2) / kDsRows : 256;
    REG_BG3X = 0;
    REG_BG3Y = s_split ? 0 : s_crop * 256;
    REG_BG3CNT_SUB = BG_BMP16_256x256 | BG_BMP_BASE(s_back * 4);
    REG_BG3PA_SUB = 256;
    REG_BG3PB_SUB = REG_BG3PC_SUB = 0;
    REG_BG3PD_SUB = (kBand * 256 + kDsRows / 2) / kDsRows;
    REG_BG3X_SUB = REG_BG3Y_SUB = 0;
    videoSetMode(MODE_5_2D | DISPLAY_BG3_ACTIVE);
    videoSetModeSub(MODE_5_2D | (s_split ? DISPLAY_BG3_ACTIVE : 0));

    s_back ^= 1;
    s_pending = false;
    ++g_snesds_video_hw_stats.commits;
}

void SnesDs_VideoHwInit(int crop_top)
{
    s_crop = crop_top;
    g_sr_ppu_headless = true;
    vramSetBankA(VRAM_A_MAIN_BG_0x06000000);
    vramSetBankB(VRAM_B_MAIN_BG_0x06020000);
    vramSetBankC(VRAM_C_LCD);
    lcdMainOnTop();
    irqSet(IRQ_VBLANK, Vblank);
    irqEnable(IRQ_VBLANK);
}

void SnesDs_VideoHwSetSplitCrop(int top, int lower)
{
    s_allow_split = top || lower;
}

#if SNESDS_3D_LAYER
void SnesDs_VideoHwSet3dLayer(int bg1_half)
{
    (void)bg1_half;  // the dual-screen renderer has no 3D layer
}

void SnesDs_VideoHwQueue3dSwap(uint32_t flush_mode)
{
    glFlush(flush_mode);  // no frame queue to wait for
}

void SnesDs_VideoHwIssue3dSwap(void) {}
#endif

void SnesDs_VideoHwSetViewport(int world_top, int bg3_top, int bg3_hud_rows, int bg3_hud_top,
                               bool bg2_fixed, int (*sprite_crop)(uint16_t, uint16_t))
{
    (void)world_top;
    (void)bg3_top;
    (void)bg3_hud_rows;
    (void)bg3_hud_top;
    (void)bg2_fixed;
    (void)sprite_crop;
}

void SnesDs_VideoHwBeginScanout(void)
{
    if (s_pending) {
        extern u32 g_snesds_idle_ticks;
        u32 SnesDs_Clock(void);
        const u32 t0 = SnesDs_Clock();
        while (s_pending) swiWaitForVBlank();
        g_snesds_idle_ticks += SnesDs_Clock() - t0;
    }
    s_top_mode7 = s_split = false;
    s_lines = 0;
    g_sr_ppu_scanout_line = DrawLine;
}

void SnesDs_VideoHwPrepare(void)
{
    g_sr_ppu_scanout_line = NULL;
    if (s_lines == 2 * kBand) {
        ++g_snesds_video_hw_stats.frames;
        s_pending = true;
    }
}

void SnesDs_VideoHwCommit(void) {}
#endif
