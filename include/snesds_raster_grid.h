#ifndef SNESDS_RASTER_GRID_H
#define SNESDS_RASTER_GRID_H

#include "snesds_raster_tiles.h"
#include "snesrecomp/ppu_grid.h"

/* Verify one current raw layer against the top-left rectangle of a
 * sparse texture. The grid and VRAM must be from the same observation.
 * Even empty tiles must agree. A match certifies the indices alone,
 * not the palette, visibility, recent writer or later observations. */
static inline bool SnesDs_TileRasterMatches(const SnesDsTileRaster *p,
        const SrPpuGrid *image, const uint16_t *vram) {
    if (!p || !image || !vram || !p->storage || p->declined ||
        p->count > p->capacity || p->width > 256 || p->height > 192 ||
        image->bits != 4 || image->flip_x || image->flip_y ||
        image->word >= 32768 || (image->word & 15u)) return false;
    const SrIndexedGrid *g = &image->grid;
    if (!g->cols || !g->rows || 8u*g->cols > p->width || 8u*g->rows > p->height ||
        !((g->dx == 1 && g->dy == g->cols) || (g->dy == 1 && g->dx == g->rows)))
        return false;
    for (unsigned y = 0; y < g->rows; ++y) {
        for (unsigned x = 0; x < g->cols; ++x) {
            unsigned id = p->index[y][x];
            if (id > p->count) return false;
            const uint16_t *t = vram + ((image->word + 16u*(x*g->dx + y*g->dy)) & 32767u);
            if (!id) {
                unsigned any = 0;
                for (unsigned j = 0; j < 16; ++j) any |= t[j];
                if (any) return false;
                continue;
            }
            for (unsigned j = 0; j < 8; ++j) {
                uint32_t row = p->storage[id - 1].row[j];
                unsigned lo = t[j], hi = t[j + 8];
                if (!(lo | hi | row)) continue;
                for (unsigned k = 0; k < 8; ++k) {
                    unsigned a = lo >> (7 - k), b = hi >> (7 - k);
                    unsigned c = (a & 1) | ((a >> 7) & 2) | ((b << 2) & 4) | ((b >> 5) & 8);
                    if ((row & 15) != c) return false;
                    row >>= 4;
                }
            }
        }
    }
    return true;
}
#endif
