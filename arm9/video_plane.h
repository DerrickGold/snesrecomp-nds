// Fixed-colour plane planning. All eligibility checks must succeed before
// changing sprite or background priorities for the frame.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

// The PPU registers that configure a whole frame, sampled on the first DS line. Field
// names match struct Ppu so the PPU_* accessor macros work on it.
typedef struct {
    uint8_t inidisp, obsel, bgmode, m7sel, setini, mosaic;
    uint8_t bgXsc[4];
    uint16_t bgTileAdr;
    uint8_t screenEnabled[2], screenWindowed[2];
    uint8_t cgwsel, cgadsub;  // colour math (see SnesDs_Blend)
    uint16_t fixedColor;
    uint32_t window_h;  // DS window ranges for the SNES colour window
    uint32_t layer_window_select, layer_window_bounds;
} FrameRegs;

typedef struct {
    uint8_t bg[3][2];   // DS priority per SNES layer, [layer][high]
    uint8_t obj[4];     // DS priority per SNES OBJ priority
    int8_t low_layer[2];  // SNES layers with low halves on DS BG2 and BG3, -1 = unused
    int8_t layer3d;     // DS priority of a 3D layer placed in the order, -1 = none
} Layering;

static int LowBg(const Layering *layers, int layer)
{
    if (layers->low_layer[0] == layer) return 2;
    if (layers->low_layer[1] == layer) return 3;
    return -1;
}

static inline bool FixedWindowLine(const FrameRegs *r, bool allow_mode2)
{
    const bool mode1 = PPU_mode(r) == 1;
    if (!mode1 && !(allow_mode2 && PPU_mode(r) == 2 && r->fixedColor)) return false;
    const uint8_t bg = r->screenEnabled[0] & (mode1 ? 7u : 3u);
    return !PPU_forcedBlank(r) && r->window_h &&
           (r->cgadsub & 0xe0u) == 0x20u && (r->cgadsub & bg) == bg;
}

#if SNESDS_VIDEO_MODE2
// The plane goes between the sprites and every background, at DS priority 1. A Mode 2
// frame with the 3D layer can use all four levels already, so pack its backgrounds into
// levels 2 and 3: two of them can share a level if the one in front has the lower DS
// number. Sprites in front of every background stay in front of the plane. One between
// two backgrounds that now share a level moves in front of both while the effect lasts.
static bool PackMode2Plane(Layering *L, const bool present[3][2])
{
    struct { uint8_t level, ds; int8_t *layer3d; uint8_t *bg; } at[5];
    int n = 0;
    const bool slot3d = L->layer3d >= 0;
    if (slot3d) {
        at[n].level = (uint8_t)L->layer3d; at[n].ds = 0; at[n].layer3d = &L->layer3d; at[n++].bg = NULL;
    }
    for (int l = 0; l < 2; l++)
        for (int high = 0; high < 2; high++) {
            // The 3D picture hides BG1's high half on DS BG0.
            if (!present[l][high] || (slot3d && l == 0 && high)) continue;
            const int low = high ? -1 : LowBg(L, l);
            at[n].level = L->bg[l][high]; at[n].ds = (uint8_t)(low >= 0 ? low : l);
            at[n].layer3d = NULL; at[n++].bg = &L->bg[l][high];
        }
    for (int i = 1; i < n; i++)  // front to back
        for (int j = i; j > 0 && at[j].level * 4 + at[j].ds < at[j - 1].level * 4 + at[j - 1].ds; j--) {
            const __typeof__(at[0]) swap = at[j];
            at[j] = at[j - 1];
            at[j - 1] = swap;
        }
    uint8_t packed[5];
    for (int i = 0, level = 2; i < n; i++) {
        if (i && at[i].ds < at[i - 1].ds && ++level > 3) return false;
        packed[i] = (uint8_t)level;
    }
    for (int p = 0; p < 4; p++) {
        int behind = 0;  // the first background this sprite level covers
        while (behind < n && at[behind].level < L->obj[p]) behind++;
        if (behind) L->obj[p] = behind < n ? packed[behind] : 3;
        else if (L->obj[p] > 1) L->obj[p] = 1;
    }
    for (int i = 0; i < n; i++) {
        if (at[i].bg) *at[i].bg = packed[i];
        else *at[i].layer3d = (int8_t)packed[i];
    }
    return true;
}
#endif

typedef struct {
    const FrameRegs *first;
    bool moves, mode2;
} FixedPlane;

static FixedPlane PlanFixedPlane(const FrameRegs *regs, const uint8_t *src, int lines,
                                 int bg, bool mode2, bool has3d, Layering *layers,
                                 const bool present[3][2])
{
    const FixedPlane none = {0};
    if (bg < 0) return none;
    const FrameRegs *first = NULL;
    bool moves = false, changes_colour = false;
    for (int k = 0; k < lines; k++) {
        if (src[k] != k) continue;
        const FrameRegs *r = &regs[k];
        // Both DS windows belong to the plane. Preserve a main-layer mask
        // even when it appears on a different line from the colour effect.
        if (mode2 && !PPU_forcedBlank(r)) {
            unsigned masked = r->screenWindowed[0] & r->screenEnabled[0] & 0x13u;
            for (; masked; masked &= masked - 1u)
                if ((r->layer_window_select >> (4 * __builtin_ctz(masked))) & 10u) return none;
        }
        if (!FixedWindowLine(r, mode2)) continue;
        if (!first) first = r;
        if ((first->cgadsub ^ r->cgadsub) & 0x10u) return none;
        moves |= first->window_h != r->window_h;
        changes_colour |= first->fixedColor != r->fixedColor;
    }
    if (!first) return none;
#if SNESDS_VIDEO_MODE2
    if (mode2) {
        // With an empty BG1 map there is no priority slot for a replacement
        // 3D picture. Do not leave it in front of a partially placed plane.
        if (has3d && !present[0][0] && !present[0][1]) return none;
        if (!PackMode2Plane(layers, present)) return none;
        // A moving window uses the palette DMA channel. Keep the first colour.
        return (FixedPlane){first, moves, true};
    }
#else
    (void)has3d;
    (void)present;
#endif
    if (moves && changes_colour) return none;
    for (int p = 0; p < 4; p++)
        if (layers->obj[p] > 1) return none;
    for (int l = 0; l < 3; l++)
        for (int p = 0; p < 2; p++)
            if (layers->bg[l][p] > 1) return none;
    return (FixedPlane){first, moves, false};
}
