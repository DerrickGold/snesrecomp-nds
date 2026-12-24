#ifndef SNESDS_RASTER_TILES_H
#define SNESDS_RASTER_TILES_H

#include "snesds_raster.h"
#include <string.h>

/* Sparse 8x8 DS tiles. A row holds eight palette indices with x=0
 * in the least significant nibble. Tile zero is implicit and transparent.
 * Storage and the 32x24 index belong to one logical viewport. This is an
 * alternate rendering of logical paints, never a guest memory image. */
typedef struct SnesDsTile4 {
    uint32_t row[8];
} SnesDsTile4;

typedef struct SnesDsTileRaster {
    SnesDsTile4 *storage;
    unsigned count, capacity;
    uint32_t base;
    uint16_t width, height;
    uint8_t index[24][32];
    bool declined;
} SnesDsTileRaster;

static inline void SnesDs_TileRasterBegin(SnesDsTileRaster *p, SnesDsTile4 *storage,
                                           unsigned capacity) {
    memset(p, 0, sizeof *p);
    p->storage = storage;
    p->capacity = capacity > 255 ? 255 : capacity;
    p->declined = !storage || !capacity;
}

/* Consume an entire paint in issue order. Reject on invalid geometry,
 * format changes or capacity exhaustion. Never display a partial result.
 * A caller preserving all original readbacks can separately handle READ. */
static inline bool SnesDs_TileRasterCommand(SnesDsTileRaster *p, const SrRasterCommand *cmd) {
    if (p->declined || !cmd || cmd->op != SR_RASTER_PAINT || !cmd->runs || !cmd->count)
        goto reject;
    for (unsigned i = 0; i < cmd->count; ++i) {
        const SrIndexedRun *r = &cmd->runs[i];
        if (r->bits != 4 || r->even > 15 || r->odd > 15 || r->width > 256 || r->height > 192 ||
            r->y >= r->height || !r->count || r->x + r->count > r->width)
            goto reject;
        if (!p->width) {
            p->base = r->base;
            p->width = r->width;
            p->height = r->height;
        } else if (p->base != r->base || p->width != r->width || p->height != r->height)
            goto reject;

        unsigned pair = r->y & 1u ? r->odd | (r->even << 4) : r->even | (r->odd << 4);
        uint32_t ink = pair * 0x01010101u;
        unsigned end = r->x + r->count;
        for (unsigned x = r->x; x < end; ) {
            unsigned next = (x | 7u) + 1;
            if (next > end) next = end;
            uint8_t *entry = &p->index[r->y >> 3][x >> 3];
            if (!*entry) {
                if (!ink) { x = next; continue; }
                if (p->count == p->capacity) goto reject;
                memset(&p->storage[p->count], 0, sizeof *p->storage);
                *entry = (uint8_t)++p->count;
            }
            uint32_t *bits = &p->storage[*entry - 1].row[r->y & 7];
            uint32_t mask = (0xffffffffu << (4 * (x & 7))) &
                            (0xffffffffu >> (4 * (7 - ((next - 1) & 7))));
            *bits = (*bits & ~mask) | (ink & mask);
            x = next;
        }
    }
    return true;
reject:
    p->declined = true;
    return false;
}

#endif
