#ifndef SNESDS_INDEXED_LAYER_H
#define SNESDS_INDEXED_LAYER_H

#include "snesrecomp/indexed_row.h"
#include "snesds_indexed_atlas.h"
#include "snesds_raster_quad.h"

/* A suggested solid rectangle, in whole eight-pixel columns and individual
 * rows. Right and bottom are exclusive. Hints can come from an earlier
 * draw, but only the final resolved layer authorizes their use. */
typedef struct SnesDsBackdrop4 {
    uint8_t left, right, top, bottom, index;
} SnesDsBackdrop4;

/* Clip a translated rectangular sweep inward to complete groups. The
 * caller supplies the layer mapping and checks palette and priority. */
static inline bool SnesDs_Backdrop4(const SnesDsRasterQuad *q, SnesDsBackdrop4 *out) {
    if (!q || !out || q->left != q->lower_left || q->right != q->lower_right ||
        q->right > 256 || q->top >= q->bottom || q->bottom > 192 ||
        !q->ink || q->ink > 15) return false;
    unsigned left = (q->left + 7u) / 8u, right = q->right / 8u;
    if (left >= right) return false;
    *out = (SnesDsBackdrop4){left, right, q->top, q->bottom, q->ink};
    return true;
}

/* One opaque indexed layer with transparent zero, a single palette and
 * no in-layer blending. Input is the complete sparse layer in strict
 * row-major order. Missing lanes are transparent. Hints must be sorted
 * with disjoint vertical ranges. Require all covered cells to exist and
 * all their lanes to be opaque. A cell of the suggested color can then
 * be dropped. Other cells stay in front of the rectangle, even when
 * only one lane differs. On a miss discard the entire plan, including
 * the rectangles. No guest writes are affected. */
static inline bool SnesDs_PlanLayer4(SnesDsAtlas4 *a,
        const SrIndexedBlock4 *blocks, unsigned count,
        const SnesDsBackdrop4 *hints, unsigned n) {
    unsigned need = 0, last = 0, active = 0, previous = 0;
    if (!a) return false;
    if (a->declined || a->used || a->count || (count && !blocks) ||
        (n && !hints) || n > 192 || count > 32u * 192u) goto miss;
    for (unsigned i = 0; i < n; ++i) {
        SnesDsBackdrop4 h = hints[i];
        if (h.left >= h.right || h.right > 32 || h.top < last ||
            h.top >= h.bottom || h.bottom > 192 || !h.index || h.index > 15) goto miss;
        need += (h.right - h.left) * (h.bottom - h.top);
        last = h.bottom;
    }
    for (unsigned i = 0; i < count; ++i) {
        const SrIndexedBlock4 *b = blocks + i;
        unsigned key = b->y * 32u + b->column;
        if (b->column >= 32 || b->y >= 192 || (i && previous >= key)) goto miss;
        previous = key;
        uint32_t pixels = sr_indexed_merge4(&b->row, 0);
        while (active < n && hints[active].bottom <= b->y) ++active;
        if (active < n) {
            SnesDsBackdrop4 h = hints[active];
            if (b->y >= h.top && b->column >= h.left && b->column < h.right) {
                --need;
                if (pixels == h.index * 0x11111111u) continue;
                uint32_t used = pixels | (pixels >> 2);
                if (((used | (used >> 1)) & 0x11111111u) != 0x11111111u) goto miss;
            }
        }
        if (pixels && !SnesDs_AtlasAppend4(a, b->column, b->y, pixels)) goto miss;
    }
    if (need || a->count + n > 1536) goto miss;
    return true;
miss:
    a->declined = true;
    return false;
}
#endif
