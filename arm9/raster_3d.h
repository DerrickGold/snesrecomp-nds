#ifndef SNESDS_RASTER_3D_H
#define SNESDS_RASTER_3D_H

#include <nds.h>
#include "snesds_raster.h"
#include "snesds_raster_quad.h"

/* The caller supplies writable texture storage and arranges its mapping
 * for submission. One RGB555 8x8 tile per ordered color pair, 32 KiB. */
static inline void SnesDs_RasterTextures(volatile uint16_t *dest, const uint16_t palette[16]) {
    for (unsigned ink = 0; ink < 256; ++ink)
        for (unsigned p = 0; p < 64; ++p)
            *dest++ = 0x8000u | palette[((p ^ (p >> 3)) & 1) ? ink >> 4 : ink & 15u];
}

/* Same 32 KiB footprint as the paired palette. Each tile has a single
 * opaque color. Call while the texture bank is mapped for CPU writes. */
static inline void SnesDs_RasterTextures8(volatile uint16_t *dest, const uint16_t palette[256]) {
    for (unsigned ink = 0; ink < 256; ++ink) {
        uint16_t pixel = 0x8000u | palette[ink];
        for (unsigned p = 0; p < 64; ++p) *dest++ = pixel;
    }
}

static inline int SnesDs_RasterY(unsigned y) {
    return 4096 - (int)(43 * y - ((171 * y) >> 9));
}

/* Inside an opaque untextured GL_QUADS list with identity matrices,
 * full viewport, no edge smoothing, blending or culling. The caller
 * resolves q->ink at the correct palette epoch and supplies depth. */
static inline void SnesDs_RasterEmitQuad(const SnesDsRasterQuad *q, uint16_t rgb, int z) {
    int top = SnesDs_RasterY(q->top), bottom = SnesDs_RasterY(q->bottom);
    glColor(rgb);
    glVertex3v16(-4096 + q->left * 32, top, z);
    glVertex2v16(-4096 + q->right * 32, top);
    glVertex2v16(-4096 + q->lower_right * 32, bottom);
    glVertex2v16(-4096 + q->lower_left * 32, bottom);
}

/* Identity matrices, full 256x192 viewport, opaque texture modulation,
 * no AA or blending. Caller owns VRAM, display layers and swap timing.
 * Draw only after proving the complete list, palette, and display mapping
 * are valid. Never use this to suppress guest memory or queue effects. */
static inline bool SnesDs_RasterSubmitList(const SnesDsRaster *list, unsigned texture_byte_offset) {
    if (list->declined || !list->count || list->count > list->capacity ||
        list->count > 1536 || texture_byte_offset > 512u * 1024 - 32768 ||
        (texture_byte_offset & 7u)) return false;
    glColor(RGB15(31, 31, 31));
    glPolyFmt(POLY_CULL_NONE | POLY_ALPHA(31));
    glBegin(GL_QUADS);
    unsigned previous = 256;
    for (unsigned i = 0; i < list->count; ++i) {
        SnesDsStrip s = list->strips[i];
        if (previous != s.ink) {
            previous = s.ink;
            GFX_TEX_FORMAT = ((unsigned)GL_RGBA << 26) | GL_TEXTURE_WRAP_S |
                             GL_TEXTURE_WRAP_T | (texture_byte_offset / 8u + s.ink * 16u);
        }
        int x = s.left, y = s.top, end = s.right + 1, bottom = s.bottom + 1;
        int l = -4096 + x * 32, r = -4096 + end * 32;
        int t = SnesDs_RasterY(y), b = SnesDs_RasterY(bottom);
        glTexCoord2t16(x * 16 + 8, y * 16 + 8);
        glVertex3v16(l, t, 2048 - 2 * (int)i);
        glTexCoord2t16(end * 16 + 8, y * 16 + 8);
        glVertex2v16(r, t);
        glTexCoord2t16(end * 16 + 8, bottom * 16 + 8);
        glVertex2v16(r, b);
        glTexCoord2t16(x * 16 + 8, bottom * 16 + 8);
        glVertex2v16(l, b);
    }
    glEnd();
    return true;
}

/* Use the submission matching the texture bank contents. A mismatched
 * list must fail before any geometry is emitted. */
static inline bool SnesDs_RasterSubmit(const SnesDsRaster *list, unsigned texture_byte_offset) {
    return (list->bits == 2 || list->bits == 4) && SnesDs_RasterSubmitList(list, texture_byte_offset);
}

static inline bool SnesDs_RasterSubmit8(const SnesDsRaster *list, unsigned texture_byte_offset) {
    return list->bits == 8 && SnesDs_RasterSubmitList(list, texture_byte_offset);
}

#endif
