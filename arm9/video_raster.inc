// Included by video_hw.c and the host checks in tools/video_blank_test.c.
static void FlushRasterTable(void *table, size_t row_bytes, bool repeat_frame)
{
    uint8_t *rows = table;
    const size_t frame_bytes = kLines * row_bytes;
    if (repeat_frame) {
        // HBlank 191 installs row 0 before the next frame begins. The
        // remaining rows follow if the VBlank IRQ fails to restart DMA.
        for (unsigned i = 1; i < SNESDS_MODE7_RASTER_COPIES; ++i)
            memcpy(rows + i * frame_bytes, rows, frame_bytes);
        const size_t total_bytes = SNESDS_MODE7_RASTER_COPIES * frame_bytes;
        memcpy(rows + total_bytes, rows, row_bytes);
        DC_FlushRange(rows, total_bytes + row_bytes);
    } else {
        memcpy(rows + frame_bytes, rows + frame_bytes - row_bytes, row_bytes);
        DC_FlushRange(rows, frame_bytes + row_bytes);
    }
}

// A DS line with no layers shows the backdrop colour; a blanked SNES line is black. When a
// tiled frame has both visible and blanked lines, one DMA channel whose register group stays
// constant darkens the blanked ones. With no channel free they keep the backdrop.
static void PlanBlankLines(LineTables *t, const uint8_t *runs)
{
    t->bright_ch = -1;
    if (s_forced_blank || !t->changes || t->use_affine) return;
    unsigned blank = 0;
    for (int i = 0, k = 0; k < kLines && !blank; k = runs ? runs[++i] : k+1)
        blank = t->src[k] == k && PPU_forcedBlank(&t->regs[k]);
    if (!blank) return;
    // No layer shows on a blanked line, so its scroll and control words are free: repeat
    // those of its neighbours, and find which groups still change.
    int shown = 0;
    while (shown < kLines && PPU_forcedBlank(&t->regs[t->src[shown]])) ++shown;
    if (shown == kLines) return;
    uint32_t scroll_change = 0, bgcnt_change = 0;
    // Only the text path with no priority bands supplies runs.
    // Visible repeats cannot add changes. Blanked rows still need
    // their neighbour values for every HBlank transfer.
    for (int i = 0, k = 0, end; k < kLines; k = end) {
        end = runs ? runs[++i] : k + 1;
        const int from = !k ? shown : k - 1;
        if (PPU_forcedBlank(&t->regs[t->src[k]])) {
            for (int j = k; j < end; ++j) {
                if (t->raster_scroll || !j) memcpy(t->scroll[j], t->scroll[from], sizeof t->scroll[j]);
                if (t->raster_bgcnt || !j) memcpy(t->bgcnt[j], t->bgcnt[from], sizeof t->bgcnt[j]);
            }
            continue;
        }
        // Priority bands can change BG control even on repeated SNES register rows.
        if (t->raster_bgcnt)
            bgcnt_change |= (t->bgcnt[k][0] ^ t->bgcnt[0][0]) | (t->bgcnt[k][1] ^ t->bgcnt[0][1]);
        if (!t->raster_scroll || t->src[k] != k) continue;
        for (int bg = 0; bg < 4; bg++)
            if (t->dispcnt[k] & DISPLAY_BG0_ACTIVE << bg)
                scroll_change |= t->scroll[k][bg] ^ t->scroll[0][bg];
    }
    t->raster_scroll = scroll_change != 0;
    t->raster_bgcnt = bgcnt_change != 0;
    if (!t->raster_scroll) t->bright_ch = 0;
    else if (!t->use_fixed_window && !t->use_layer_window && !t->use_raster_subtract) t->bright_ch = 1;
    else if (!t->raster_bgcnt) t->bright_ch = 2;
    else return;
    const uint16_t dark = 2u << 14 | 16u;
    const uint16_t normal = s_brightness < 0 ? 2u << 14 | (uint16_t)-s_brightness : (uint16_t)s_brightness;
    for (int i = 0, k = 0, end; k < kLines; k = end) {
        end = runs ? runs[++i] : k + 1;
        uint16_t value = PPU_forcedBlank(&t->regs[t->src[k]]) ? dark : normal;
        for (int j = k; j < end; ++j) t->bright[j] = value;
    }
    // A transition into Mode 7 can defer publication and leave the tiled
    // front frame's HBlank DMA running for another complete scan.
    FlushRasterTable(t->bright, sizeof t->bright[0], true);
}

static inline void StartBlankLines(const LineTables *t)
{
    if (t->bright_ch >= 0) {
        // MASTER_BRIGHT is a halfword. A late tiled restart can land in
        // the picture, or after this line's HBlank transfer has fired.
        unsigned row = REG_VCOUNT;
        if (REG_DISPSTAT & DISP_IN_HBLANK) ++row;
        if (row >= kLines) row = 0;
        REG_MASTER_BRIGHT = t->bright[row];
        dmaSetParams(t->bright_ch, t->bright + row + 1, (void *)&REG_MASTER_BRIGHT,
                     DMA_ENABLE | DMA_REPEAT | DMA_START_HBL | DMA_16_BIT | DMA_DST_RESET | 1u);
    }
}
