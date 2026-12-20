// Two independent engines fed by a single captured PPU scanout. Each engine
// takes at most two HBlank channels. The first stream covers BG2CNT through
// WINOUT including text scroll and both affine origins. The second changes
// only DISPCNT (text BG2 vs affine BG2). A purely affine viewport omits both
// the text prefix and the mode-change stream.
enum {
    kSubMap = 16 * 1024, kSubChars = 64 * 1024,
    kSubTiles7 = 0, kConsoleMap = 22 * 2048, kConsoleFont = 3 * 16384,
};
_Static_assert(kSubMap + 8192 == kMapM7 && kMapM7 + kMode7PlaneBytes == kFillMap &&
               kFillMap + 256 <= 21 * 2048 && 22 * 2048 <= kConsoleMap &&
               kConsoleMap + 2048 <= kConsolePaletteBlock * 2048 &&
               kConsolePaletteBlock * 2048 + kConsolePaletteBytes <= kConsoleFont &&
               kConsoleFont + 16384 <= kSubChars && kSubChars + 65536 == 131072,
               "sub BG ranges must fit bank C");

// The sub engine has one shared 8 KiB text map and one 64 KiB character
// area. Its extended palette slots 0..2 select independent colours for
// the three layers without needing a second copy of their map.
static bool SharedTextSource(const FrameRegs *r, const uint8_t *bg, int count)
{
    for (int i = 1; i < count; ++i)
        if (r->bgXsc[bg[i]] != r->bgXsc[bg[0]] ||
            PPU_bgTileAdr(r, bg[i]) != PPU_bgTileAdr(r, bg[0])) return false;
    return true;
}

static void ViewObjects(uint16_t *dst, SnesDsView v, const uint16_t *oam,
                        const uint8_t *high, const FrameRegs *r, const uint8_t *quad)
{
    const unsigned scale = (kLines << 12) / v.rows;
    const int step = (v.rows * 256 + kLines / 2) / kLines;
    unsigned out = 0;
    for (int i = 0; i < 128; ++i) {
        const unsigned pos = oam[i * 2], name = oam[i * 2 + 1];
        const unsigned hi = high[i >> 2] >> (2 * (i & 3));
        const int size = kPpuSpriteSizes[PPU_objSize(r)][(hi >> 1) & 1];
        int x = (pos & 255) - (int)((hi & 1) << 8), y = pos >> 8;
        if (y + size > 256) y -= 256;
        unsigned flip = name >> 14;
        if (size != 8 && size != 16 && size != 32 && size != 64) continue;
        const bool native = v.extend || v.object_y;
        if (native) {
            if (!ViewNativeOrigin(&v, i, size, &y, pos, name)) continue;
            // Both placement callbacks see the original coordinates.
            y = v.object_y ? v.object_y(x, y, size, name) : y + v.top;
            if (v.first == s_views.main.first && s_views.object_x)
                x = s_views.object_x(i, x, size, name);
            if (x + size <= 0 || y + size <= 0 || y >= kLines) continue;
        } else if (!ViewSprite(v, &x, &y, size, flip, scale)) continue;
        const unsigned q = quad[(name >> 8) & 1];
        const unsigned tile = (q >> 1) * 512 + (q & 1) * 16 + (name & 240) * 2 + (name & 15);
        dst[out] = (native ? 0 : ATTR0_ROTSCALE_DOUBLE) | (y & 255);
        unsigned transform = native ? flip << 12 : ATTR1_ROTDATA(flip);
        dst[out + 1] = ((__builtin_ctz(size) - 3) << 14) | transform | (x & 511);
        dst[out + 2] = tile | ATTR2_PRIORITY(s_layering.obj[(name >> 12) & 3]) |
                       ATTR2_PALETTE((name >> 9) & 7);
        out += 4;
    }
    for (; out < 512; out += 4) dst[out] = ATTR0_DISABLED;
    if (!v.extend && !v.object_y) for (unsigned i = 0; i < 4; ++i) {
        dst[16 * i + 3] = (i & 1) ? -256 : 256;
        dst[16 * i + 7] = dst[16 * i + 11] = 0;
        dst[16 * i + 15] = (i & 2) ? -step : step;
    }
    DC_FlushRange(dst, 1024);
}

_Static_assert(SNESDS_MODE7_RASTER_COPIES == 2, "split streams contain two complete scans");

static inline uint32_t ViewWindows(LcdRaster *lcd, const uint32_t *a,
                                   const FrameRegs *effect, unsigned obj,
                                   bool clip, uint32_t *window)
{
    const unsigned mask = 8 | obj;
    if (effect && effect->window_h && (effect->cgadsub & 0xc1u) == 1u) {
        *window = effect->window_h;
        const unsigned c = effect->fixedColor;
        const unsigned sum = (c & 31) + ((c >> 5) & 31) + ((c >> 10) & 31);
        lcd->level = (sum * 16 + 46) / 93;
        lcd->blend = BLEND_FADE_WHITE | BLEND_SRC_BG2 | BLEND_SRC_BG3 |
                     (effect->cgadsub & 32 ? BLEND_SRC_BACKDROP : 0);
    }
    uint32_t masks = ((mask | 32) * 0x101u) | (mask << 16);
    if (clip) {
        const int x = a[2], z = a[3], dx = (int16_t)a[0], dz = (int16_t)a[1];
        if ((uint32_t)(x | z | (x + 255 * dx) | (z + 255 * dz)) >= kM7Limit) {
            int left = 0, right = 256;
            const bool inside = ClipMode7Axis(x, dx, &left, &right) &&
                                ClipMode7Axis(z, dz, &left, &right);
            uint32_t fill = masks | 0x00040404u;
            if (!inside || Mode7FillWindows(window, &fill, left, right))
                masks = ViewFillMasks(masks, fill);
        }
    }
    return masks;
}

// The first pass proved a continuous affine suffix with constant controls.
// Both scans have their mode words already. Only transform, tint and
// exterior coverage can change. The tint follows its own source offset.
static __attribute__((noinline)) void ViewProjected(const LineTables *t, LcdRaster *lcd,
                                                    SnesDsView v, uint32_t *dst,
                                                    unsigned start, const FrameRegs *r)
{
    const bool clip = PPU_m7largeField(r) && PPU_m7charFill(r);
    const unsigned obj = r->screenEnabled[0] & 16;
    const uint32_t (*a)[5] = t->affine + v.first + start;
    for (unsigned i = start; i < (unsigned)kLines - v.top; ++i, ++a, dst += 16) {
        if (i == v.rows) a = t->affine + kSourceRows;
        const unsigned row = i - v.window_y;
        const FrameRegs *effect = row < v.rows ? &t->regs[t->src[v.first + row]] : NULL;
        uint32_t window = 0;
        const uint32_t masks = ViewWindows(lcd, *a, effect, obj, clip, &window);
        ViewField(dst + 9, kLines * 16, *a, window, masks);
    }
}

static void BuildView(LineTables *t, unsigned engine, SnesDsView v, const uint8_t *bg, int count)
{
    LcdRaster *lcd = &t->lcd[engine];
    uint32_t *rows = s_raster[s_back].lcd[engine];
    uint32_t *mode = engine ? t->sub_display : t->dispcnt;
    uint16_t text[3] = {0};
    for (int l = 0; l < count; ++l) {
        text[l] = s_layer_cnt[l] | (bg[l] < 2 ? 1 : 2);
        if (engine) text[l] = (text[l] & 0xc083) | BG_MAP_BASE(kSubMap / 2048) |
                              BG_TILE_BASE(kSubChars / 16384);
    }
    const unsigned base = (engine ? kSubTiles7 : kTilesM7) / 16384;
    const unsigned grass = BG_RS_16x16 | BG_MAP_BASE(kFillMap / 2048) |
                           BG_TILE_BASE(base) | BG_PRIORITY(3) | BG_WRAP_ON;
    const unsigned track = BG_RS_128x128 | BG_MAP_BASE(kMapM7 / 2048) |
                           BG_TILE_BASE(base) | BG_PRIORITY(3);
    const unsigned show = DISPLAY_BG_EXT_PALETTE | DISPLAY_WIN0_ON | DISPLAY_WIN1_ON |
                          DISPLAY_SPR_ACTIVE | DISPLAY_BG2_ACTIVE | DISPLAY_BG3_ACTIVE;
    // Cache controls in each back table only for a single text band
    // followed by an affine band of constant wrapping. Other layouts
    // regenerate all controls. A non-paired frame invalidates both keys.
    unsigned layers = 0, first = 0;
    bool wrap = false, simple = true, uniform = true;
    int light = -16;
    // Capture assigned each line to a register run. Affine transforms
    // can still change on every row within a run.
    for (int k = v.first; k < v.first + v.rows; ++k) {
        if (k != v.first && t->src[k] != k) continue;
        const FrameRegs *r = &t->regs[t->src[k]];
        if (!PPU_forcedBlank(r) && PPU_mode(r) == 7 && (r->screenEnabled[0] & 1)) {
            if (!first) {
                first = k + 1;
                wrap = !PPU_m7largeField(r);
            } else {
                const FrameRegs *base_regs = &t->regs[t->src[first - 1]];
                if (wrap != !PPU_m7largeField(r)) simple = false;
                if (PPU_m7charFill(r) != PPU_m7charFill(base_regs) ||
                    ((r->screenEnabled[0] ^ base_regs->screenEnabled[0]) & 16)) uniform = false;
            }
        } else if (first) simple = false;
        if (PPU_forcedBlank(r)) continue;
        light = PPU_brightness(r) * 16 / 15 - 16;
        if (PPU_mode(r) == 0) layers |= r->screenEnabled[0] & 15;
    }
    // A native view extends a text prefix and an affine suffix. If
    // the source temporarily loses its suffix, hold the final samples.
    const unsigned extra = v.extend ? kLines - v.top - v.rows : 0;
    _Static_assert(kRasterRows >= kSourceRows + kLines / 2, "extension scratch");
    uint32_t (*extension)[5] = t->affine + kSourceRows;
    if (extra && first) v.extend(extension, extra, t->affine + v.first);
    const unsigned layout = simple && first && layers ?
        (v.first | (v.rows << 8) | (first << 16) | ((unsigned)wrap << 24) | ((unsigned)v.top << 25)) : 0;
    const bool reuse = layout && lcd->layout == layout;
    const unsigned cached = reuse ? lcd->runs : 0;
    lcd->runs = 0;
    lcd->layout = layout;
    lcd->brightness = light;
    lcd->bg01 = text[0] | ((uint32_t)text[1] << 16);
    lcd->words = layers ? 16 : 11;
    lcd->blend = lcd->level = 0;
    lcd->bg23 = grass | (track << 16);
    // Advance source rows with an integer error term. The two physical
    // lines for a repeated sample need identical affine origins but their
    // text scroll differs. Emit both scans while the source is in cache.
    const unsigned words = lcd->words, stride = kLines * words;
    const unsigned prior = lcd->affine_key;
    lcd->affine_key = 0;
    if (!layers) {
        mode[0] = show | MODE_2_2D;
        // A single untinted register run depends only on its affine
        // transforms, clipping mode and OBJ enable. The back buffer owns
        // both scans and its guard. VRAM, OBJ and palette uploads still run.
        const unsigned src = t->src[v.first];
        const FrameRegs *r = &t->regs[src];
        if (!v.extend && first && src == t->src[v.first + v.rows - 1] && !r->window_h) {
            _Static_assert(kRasterRows * 11 + kSourceRows * 4 <= kRasterRows * 16,
                           "transform cache overlaps DMA guard");
            lcd->affine_key = v.first | (v.rows << 8) | ((unsigned)r->m7sel << 16) |
                              ((unsigned)(r->screenEnabled[0] & 16) << 20);
            lcd->bg23 = grass | ((track | (wrap ? BG_WRAP_ON : 0)) << 16);
            if (ViewSameTransforms(rows + kRasterRows * 11, t->affine + v.first,
                                   v.rows, prior == lcd->affine_key)) return;
        }
    }
    unsigned end = 0, error = v.rows - 1;
    const unsigned samples = v.extend ? kLines : v.rows;
    for (unsigned i = 0; i < samples; ++i) {
        unsigned y = end;
        end += v.extend ? 1 : ViewLineCount(v.rows, &error);
        const int offset = (int)i - v.top;
        const unsigned k = v.first + (offset < 0 ? 0 : offset < v.rows ? offset : v.rows - 1);
        unsigned src = t->src[k];
        const FrameRegs *r = &t->regs[src];
        unsigned enabled = PPU_forcedBlank(r) ? 0 : r->screenEnabled[0];
        if (PPU_mode(r) == 0) {
            enabled &= ~v.hide;
            if (offset < -(int)v.lead) {
                enabled &= 16 | v.overlay;
                if (!first || i < v.overlay_y || v.first + i + 1 - v.overlay_y >= first)
                    enabled &= 16;
            } else enabled &= ~v.overlay;
        }
        const unsigned obj = enabled & 16;
        const bool field = PPU_mode(r) == 7 && (enabled & 1);
        unsigned cnt = (field ? grass : text[2]) |
                       ((track | (PPU_m7largeField(r) ? 0 : BG_WRAP_ON)) << 16);
        if (!layers) {
            if (field) lcd->bg23 = cnt;
        } else if (!reuse) {
            const unsigned dispcnt = show | DISPLAY_BG0_ACTIVE | DISPLAY_BG1_ACTIVE |
                                     (field ? MODE_2_2D : MODE_1_2D);
            mode[y] = mode[y + kLines] = dispcnt;
            if (y + 1 < end) mode[y + 1] = mode[y + 1 + kLines] = dispcnt;
        }
        uint32_t *dst = rows + y * words;
        if (!field) {
            // Consecutive native text lines in a register run have
            // identical scroll and window values. Compute them once.
            if (v.extend && reuse) {
                if (i < v.top) end = ViewTextEnd(v, i, first);
                else {
                    while (end < v.top + v.rows && t->src[v.first + end - v.top] == src)
                        ++end;
                }
            }
            unsigned mask = obj;
            if (layers && PPU_mode(r) == 0)
                for (int l = 0; l < count; ++l)
                    if (enabled & (1u << bg[l])) mask |= 1u << l;
            const unsigned shift = offset < -(int)v.lead ? v.overlay_y : v.top;
            const unsigned scroll_y = (v.extend ? v.first - shift : k - y) << 16;
            uint32_t header[] = {cnt, t->scroll[src][0] + scroll_y,
                                 t->scroll[src][1] + scroll_y, t->scroll[src][2] + scroll_y};
            if (t->effect && v.extend && first && PPU_mode(r) == 0 && !PPU_forcedBlank(r)) {
                const unsigned next = t->effect->run(t->effect_key, engine, y, end, header, &mask);
                if (next > y && next < end) end = next;
            }
            if (v.extend) i = end - 1;
            const uint32_t windows[] = {0, kLines | kLines << 16, mask << 16};
            if (v.extend && reuse && lcd->runs < kViewTextRuns) {
                const unsigned n = lcd->runs++;
                const ViewTextRun run = {y, end, mask, {header[0], header[1], header[2], header[3]}};
                if (ViewSameText(&lcd->text[n], &run, n < cached)) continue;
            }
            for (; y < end; ++y, dst += words) {
                if (layers) {
                    memcpy(dst, header, sizeof header);
                    memcpy(dst + stride, header, sizeof header);
                    if (!v.extend) {
                        for (int j = 1; j < 4; ++j) header[j] -= 1u << 16;
                    }
                }
                memcpy(dst + words - 3, windows, sizeof windows);
                memcpy(dst + stride + words - 3, windows, sizeof windows);
            }
            continue;
        }
        if (v.extend && reuse && uniform) {
            ViewProjected(t, lcd, v, dst, i - v.top, r);
            break;
        }
        const uint32_t *a = offset < v.rows ? t->affine[k] : extension[offset - v.rows];
        const FrameRegs *effect = r;
        if (v.extend) {
            const unsigned row = i - v.top - v.window_y;
            effect = row < v.rows ? &t->regs[t->src[v.first + row]] : NULL;
        }
        uint32_t window = 0;
        const uint32_t masks = ViewWindows(lcd, a, effect, obj,
                                           PPU_m7largeField(r) && PPU_m7charFill(r), &window);
        for (; y < end; ++y, dst += words) {
            if (layers && !reuse) dst[0] = dst[stride] = cnt;
            ViewField(dst + words - 7, stride, a, window, masks);
        }
    }
    memcpy(rows + 2 * stride, rows, words * sizeof *rows);
    if (layers) mode[2 * kLines] = mode[0];
}

static void PrepareViews(LineTables *t, const uint8_t *bg, int count)
{
    static const uint8_t first[2] = {0, 1};
    ViewObjects(s_oam_stage, s_views.main, s_oam_snap, s_high_snap, &s_obj_regs, first);
    ViewObjects(s_sub_oam, s_views.sub, s_oam_snap2, s_high_snap2, &s_obj_regs2, first);
    if (t->effect) {
        bool reset = !s_front || !s_front->paired || s_front->effect != t->effect ||
                     s_front->effect_key != t->effect_key;
        t->effect_changes = t->effect->prepare(t->effect_key, reset, s_map_stage[0], s_bg3_tile_stage);
    }
    BuildView(t, 0, s_views.main, bg, count);
    BuildView(t, 1, s_views.sub, bg, count);
    // Both full streams and their row-zero guards exceed the 4 KiB
    // data cache many times over. Clean the cache once before publication.
    DC_FlushAll();
    t->raster_affine = true;
    t->raster_bgcnt = t->raster_dispcnt = t->raster_scroll = false;
    t->use_fixed_window = t->use_layer_window = t->use_m7_window = t->use_raster_subtract = false;
    t->fill_words = 0;
    t->fill_mask_dma = false;
    t->bright_ch = -1;
    s_brightness = t->lcd[0].brightness;
    if (!s_fill_map_ready) {
        memset(s_map_stage[3], 0, 256);
        MarkWords(&s_map_upload[3], 0, 64);
        s_map_key[3] = 0;
        s_fill_map_ready = true;
    }
}

static bool ViewChanged(const WordUpdates *plan, unsigned first, unsigned end)
{
    for (unsigned i = 0; i < plan->count; ++i) {
        UploadSpan span = plan->spans[i];
        if (span.first < end && first < span.end) return true;
    }
    return false;
}

bool SnesDs_TextMapChanged(unsigned start, unsigned count)
{
    for (unsigned i = 0; i < 3; ++i)
        if (ViewChanged(&s_map_upload[i], start / 2, (start + count + 1) / 2)) return true;
    return false;
}

bool SnesDs_TextTilesChanged(unsigned start, unsigned count)
{
    return ViewChanged(&s_bg3_upload, start * 16, (start + count) * 16);
}

static void UploadViewEffect(const LineTables *t)
{
    vramSetBankF(VRAM_F_LCD);
    vramSetBankH(VRAM_H_LCD);
    const SnesDsTextTarget main = {
        BG_MAP_RAM(4), BG_MAP_RAM(8), BG_MAP_RAM(20), VRAM_F + 4096, VRAM_F,
        (volatile uint32_t *)BG_TILE_RAM(7)
    };
    const SnesDsTextTarget sub = {
        BG_MAP_RAM_SUB(8), BG_MAP_RAM_SUB(8), BG_MAP_RAM_SUB(20), VRAM_H + 4096, VRAM_H + 8192,
        (volatile uint32_t *)BG_TILE_RAM_SUB(4)
    };
    t->effect->upload(t->effect_changes, &main);
    t->effect->upload(t->effect_changes, &sub);
    vramSetBankH(VRAM_H_SUB_BG_EXT_PALETTE);
    vramSetBankF(VRAM_F_BG_EXT_PALETTE_SLOT23);
}

// Both engines address the two name tables locally as slots 0 and 1.
// Each slot can reference either snapshot's staging buffer. Changing
// its source invalidates all 256 tiles even on a clean guest frame.
static void UploadViewTiles(int channel, bool seed)
{
    static uint8_t installed[2];
    for (unsigned slot = 0; slot < 2; ++slot) {
        unsigned q = s_obj_quad2[slot];
        bool full = seed || installed[slot] != q;
        const ObjChanged *dirty = &s_obj_changes[q >> 1];
        const uint8_t *src = (const uint8_t *)s_obj_tile_stage[q >> 1];
        uint8_t *dst = (uint8_t *)SPRITE_GFX_SUB;
        for (unsigned rows = full ? 0xffffu : dirty->rows; rows; rows &= rows - 1) {
            unsigned row = __builtin_ctz(rows);
            ViewTileSpan span = ViewTiles(row, q, slot, full ? ~0u : dirty->tiles[row]);
            if (span.bytes)
                CopyVideoWords(span.bytes >= kDmaBytes ? channel : -1, src + span.src,
                               dst + span.dst, span.bytes);
        }
        installed[slot] = q;
    }
}

// Entry can require more than a VBlank of work. Seed the hidden engine
// during preparation. Thereafter the same immutable sparse plans feed
// both destinations until the pair is retired.
static void SeedSubDisplay(void)
{
    uint8_t *bg = (uint8_t *)BG_GFX_SUB;
    memcpy(bg + kSubMap, s_map_stage[0], 8192);
    memcpy(bg + kSubChars, s_bg3_tile_stage, 65536);
    memcpy(bg + kMapM7, s_subtract_stage, kMode7PlaneBytes);
    memcpy(bg + kSubTiles7, (uint8_t *)s_subtract_stage + kMode7PlaneBytes, kMode7PlaneBytes);
    memset(bg + kFillMap, 0, 256);
    UploadViewTiles(-1, true);
}

static void UploadSubDisplay(int channel, bool fresh)
{
    uint8_t *bg = (uint8_t *)BG_GFX_SUB;
    if (!fresh) {
        CopyUpdates(channel, &s_bg3_upload, s_bg3_tile_stage, bg + kSubChars);
        CopyUpdates(channel, &s_map_upload[0], s_map_stage[0], bg + kSubMap);
        UploadViewTiles(channel, false);
    }
    CopyVideoWords(channel, s_sub_oam, OAM_SUB, 1024);
    // The panel borrows the normal palette. Continue mirroring dirty
    // graphics behind it and restore every colour on the first frame back.
    if (!s_tables[s_back].panel && !s_tables[s_back].system_panel &&
        (fresh || s_front->panel || s_front->system_panel || s_sub_palette_dirty)) {
        CopyVideoWords(channel, s_sub_cgram, BG_PALETTE_SUB, 512);
        CopyVideoWords(channel, s_sub_cgram + 128, SPRITE_PALETTE_SUB, 256);
        vramSetBankH(VRAM_H_LCD);
        for (unsigned i = 0; i < s_sub_count; ++i) {
            const uint16_t *colors = s_sub_cgram + 32 * s_sub_layers[i];
            for (unsigned p = 0; p < 8; ++p)
                for (unsigned c = 0; c < 4; ++c)
                    VRAM_H[4096 * i + 256 * p + c] = colors[p * 4 + c];
        }
        vramSetBankH(VRAM_H_SUB_BG_EXT_PALETTE);
    }
}

// Row zero is installed only with all channels stopped. Both engines use
// the same front index. A missed VBlank consumes the two matching repeats.
static void StartViews(const LineTables *t)
{
    const RasterTable *p = &s_raster[t == &s_tables[1]];
    for (unsigned i = 0; i < (t->panel || t->system_panel ? 1u : 2u); ++i) {
        const LcdRaster *v = &t->lcd[i];
        volatile uint32_t *io = i ? &REG_DISPCNT_SUB : &REG_DISPCNT;
        const uint32_t *display = i ? t->sub_display : t->dispcnt;
        io[2] = v->bg01;
        io[3] = v->bg23;
        io[20] = v->blend;
        if (i) {
            setBrightness(2, v->brightness);
            REG_BLDY_SUB = v->level;
        } else REG_BLDY = v->level;
        HblankStart(i, p->lcd[i], v->words, io + (v->words == 16 ? 3 : 8), false);
        HblankStart(i + 2, display, 1, io, v->words != 16);
    }
}

static void RestoreSubConsole(void)
{
    REG_BG0CNT_SUB = s_console_control;
    REG_BG0HOFS_SUB = REG_BG0VOFS_SUB = 0;
    REG_BLDCNT_SUB = 0;
    memcpy(BG_PALETTE_SUB, BG_MAP_RAM_SUB(kConsolePaletteBlock), kConsolePaletteBytes);
    videoSetModeSub(MODE_0_2D | DISPLAY_BG0_ACTIVE);
    setBrightness(2, 0);
}

bool SnesDs_VideoHalt(void)
{
    if (s_halted) return false;
    s_halted = true;
    HblankStop();
    if (s_system_panel == kSnesDsSubOff) powerOn(PM_BACKLIGHT_BOTTOM);
    RestoreSubConsole();
    return true;
}
