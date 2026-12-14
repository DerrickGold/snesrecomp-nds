// Included by video_hw.c. A record describes the scan that just ENDED.
// Compare the live bank before replacing it. Copy the old front table
// and display samples after the normal upload, while the game is paused
// inside VBlank. Neither step writes to the flashcart.
#include "m7_capture.h"
extern uint32_t SnesDs_Clock(void);
static volatile bool s_capture_armed;
static M7Probe s_probe;
static uint32_t s_probe_commit;
static bool s_probe_previous;

#if !SNESDS_VIDEO_M7_KEEP_PRIORITY
void SnesDs_M7RestorePriority(void)
{
    SetMode7RamPriority(&REG_EXMEMCNT, &s_original_priority, false, false, 0);
}
#endif

// At the end of a normal refresh HBlank 191 has already installed row
// zero. Check readable controls before stopping or reloading the channels.
static void SampleRasterEnd(M7Frame *f, const LineTables *t)
{
    s_probe.exmem = REG_EXMEMCNT;
    s_probe.kind = s_probe.expected = s_probe.observed = 0;
    const unsigned group = (s_probe.exmem & ARM7_MAIN_RAM_PRIORITY) ? 0 : 1;
    if (t && t->use_affine) {
        if (s_probe_previous && f->commit == s_probe_commit) ++s_probe.held[group];
        if (f->entry < kLines || f->entry > kLastMode7UploadLine) ++s_probe.late[group];
        else {
#if SNESDS_VIDEO_M7_STEP_DMA
            if (t->compact && t->split_add) {
                s_probe.kind = 2;
                s_probe.expected = 0x3f17;
                s_probe.observed = REG_WINOUT & 0x3f3f;
            } else
#endif
            if (t->raster_dispcnt && t->dispcnt[0] != t->dispcnt[kLines - 1]) {
                s_probe.kind = 1;
                s_probe.expected = t->dispcnt[0] & 0xff07u;
                s_probe.observed = f->display & 0xff07u;
            }
            if (s_probe.kind) {
                uint32_t *counts = s_probe.kind == 2 ? s_probe.split : s_probe.fixed;
                ++counts[2 * group];
                if (s_probe.expected != s_probe.observed) ++counts[2 * group + 1];
            }
        }
    }
    s_probe_previous = t && t->use_affine;
    s_probe_commit = f->commit;
    f->probe = s_probe;
}

bool SnesDs_M7DisplayArmed(void) { return s_capture_armed; }

static M7Frame *BeginM7Capture(unsigned enter, unsigned vblank)
{
    M7Frame *f = SnesDs_M7Record();
    if (!f) {
        s_capture_armed = false;
        s_probe_previous = false;
        return NULL;
    }
    const LineTables *t = s_front;
    f->tick = SnesDs_Clock();
    f->vblank = vblank;
    f->commit = g_snesds_video_hw_stats.commits;
    f->entry = enter;
    f->flags = s_pending ? M7_PENDING : 0;
    f->dma = 0;
    for (unsigned i = 0; i < 4; ++i) if (dmaBusy(i)) f->dma |= 1u << i;
    f->display = REG_DISPCNT;
    SampleRasterEnd(f, t);
#if SNESDS_M7_CAPTURE_AB
    f->flags |= M7_AB;
#endif
    f->bg3cnt = REG_BG3CNT | (uint32_t)REG_MASTER_BRIGHT << 16;
    f->staged_errors = 0;
    f->first = kLines;
    f->end = f->layout = 0;
    f->sampled = 0;
    if (!t || !t->use_affine) return f;
    f->flags |= M7_AFFINE;
#if SNESDS_VIDEO_M7_SPLIT_ADD
    if (t->split_add) f->flags |= M7_SPLIT;
#endif
#if SNESDS_VIDEO_M7_VRAM_G
    if (s_capture_vram) f->flags |= M7_VRAM;
#endif
#if SNESDS_VIDEO_M7_STEP_DMA
    f->layout = t->compact;
    if (t->compact && t->split_add) f->flags |= M7_STEPS;
    if (s_capture_vram && t->compact && enter >= kLines && enter <= kLastMode7UploadLine) {
        const volatile uint32_t *v = (const volatile uint32_t *)VRAM_G;
        const unsigned n = t->split_add ? 2 : 4;
        const uint32_t *expected = (const uint32_t *)&s_raster[t == &s_tables[1]];
        for (unsigned i = 0; i < kLines * n; ++i)
            f->staged_errors += v[i] != expected[i];
        f->flags |= M7_CHECKED;
    }
#endif
    return f;
}

static void EndM7Capture(M7Frame *f, const LineTables *t)
{
    if (!f) return;
    const unsigned line = REG_VCOUNT;
    f->published = line;
    if (g_snesds_video_hw_stats.commits != f->commit) f->flags |= M7_COMMIT;
    if (s_pending || !RasterPublishWindow(f->entry) || line < kLines) f->flags |= M7_LATE;
    if (line >= kLines && line <= 230 && t && t->use_affine) {
        const bool pixels = s_capture_armed && !(REG_DISPCAPCNT & DCAP_ENABLE);
        if (pixels) f->flags |= M7_PIXELS;
        const volatile uint16_t *src = (const volatile uint16_t *)VRAM_D;
        for (unsigned i = 0; i < kLines; ++i, src += 256) {
            const uint32_t *p = t->affine[i] + kM7TrackWord;
            const FrameRegs *r = &t->regs[t->src[i]];
            if (PPU_mode(r) == 7 && !PPU_forcedBlank(r) && (r->screenEnabled[0] & 1u)) {
                if (f->first == kLines) f->first = i;
                f->end = i + 1;
            }
            const bool header = (f->flags & M7_STEPS) && i < f->layout;
            if (header) p = t->affine[f->layout] + kM7TrackWord;
            f->row[i].ab = header ? (uint16_t)p[0] : p[0];
            f->row[i].cd = header ? (uint16_t)p[1] : p[1];
            f->row[i].x = p[2];
            f->row[i].y = p[3];
            for (unsigned j = 0; j < 4; ++j)
                f->row[i].pixels[j] = pixels ? src[j * 80] : 0;
        }
        f->flags |= M7_TABLE;
    } else if (t && t->use_affine) f->flags |= M7_SHORT;
    f->exit = REG_VCOUNT;
#if !SNESDS_VIDEO_M7_KEEP_PRIORITY
    NextPriority(f->vblank);
#endif
    f->sampled = SnesDs_Clock() - f->tick;
    // Keep a landmark image even when the user marks a flash just as
    // the game leaves an affine screen.
    s_capture_armed = s_front && RasterPublishWindow(f->exit);
    if (s_capture_armed)
        REG_DISPCAPCNT = DCAP_ENABLE | DCAP_BANK(DCAP_BANK_VRAM_D) |
                         DCAP_SIZE(DCAP_SIZE_256x192) | DCAP_MODE(DCAP_MODE_A) |
                         DCAP_SRC_A(DCAP_SRC_A_COMPOSITED);
}
