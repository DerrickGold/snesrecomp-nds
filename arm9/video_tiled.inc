// Two private pages at the end of the main BG banks. The display fetches
// these registers every line, including while a cartridge read is pending.
// Keep both DMA sources off the external main RAM bus for simple tiled scenes.
enum { kTextRasterBase = 240 * 1024, kTextRasterStride = 8192 };
typedef struct {
    uint32_t scroll[kRasterRows][4];
    uint32_t display[kRasterRows];
} TextRasterPage;
_Static_assert(sizeof(TextRasterPage) <= kTextRasterStride, "tiled raster exceeds one page");
_Static_assert(kTextRasterBase + kTextRasterStride * 2 <= 256 * 1024, "tiled raster exceeds BG VRAM");

static inline bool LocalTextRaster(const LineTables *t)
{
    return !t->use_affine && !t->raster_bgcnt && !t->use_fixed_window &&
           !t->use_layer_window && !t->use_raster_subtract && t->bright_ch < 0 &&
           (t->raster_scroll || t->raster_dispcnt);
}

static inline TextRasterPage *TextPage(const LineTables *t)
{
    return (TextRasterPage *)((uint8_t *)BG_GFX + kTextRasterBase +
                              (t == &s_tables[1] ? kTextRasterStride : 0));
}

// VRAM accepts aligned word writes. The last HBlank installs row zero.
// BeginScanout has waited for publication before the back page is reused.
static inline void StoreTextStream(uint32_t *dst, const uint32_t *src, unsigned words)
{
    const unsigned size = kLines * words;
    for (unsigned i = 0; i < SNESDS_MODE7_RASTER_COPIES; ++i)
        memcpy(dst + i * size, src, size * sizeof *dst);
    memcpy(dst + SNESDS_MODE7_RASTER_COPIES * size, src, words * sizeof *dst);
}

static void StageTextRaster(const LineTables *t)
{
    TextRasterPage *p = TextPage(t);
    if (t->raster_scroll) StoreTextStream(p->scroll[0], t->scroll[0], 4);
    if (t->raster_dispcnt) StoreTextStream(p->display, t->dispcnt, 1);
}

static void StartTextRaster(const LineTables *t)
{
    const TextRasterPage *p = TextPage(t);
    // Use the two internal channels together, leaving DMA0 and DMA3
    // out of the active scan. Install all row-zero state before display.
    HblankStart(2, t->bgcnt[0], 2, &REG_BG0CNT, true);
    HblankStart(1, t->raster_scroll ? p->scroll[0] : t->scroll[0],
                4, &REG_BG0HOFS, !t->raster_scroll);
    HblankStart(2, t->raster_dispcnt ? p->display : t->dispcnt,
                1, &REG_DISPCNT, !t->raster_dispcnt);
}
