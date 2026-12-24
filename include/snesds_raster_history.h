#ifndef SNESDS_RASTER_HISTORY_H
#define SNESDS_RASTER_HISTORY_H

#include "snesds_raster_grid.h"
#include "snesrecomp/transfer.h"

/* Caller owns zero-initialized history and separate storage per slot.
 * Configure a single source and destination pair. Never retain a result
 * across a command, guest write, reset, state restore or display change. */
typedef struct SnesDsRasterHistory {
    SnesDsTileRaster *slots;
    unsigned count, current;
    SrTransfer *copies;
    unsigned capacity;
    bool active;
} SnesDsRasterHistory;

static inline void SnesDs_RasterForget(SnesDsRasterHistory *h) {
    h->active = false;
    sr_transfer_clear(h->copies, h->capacity);
    for (unsigned i = 0; i < h->count; ++i) h->slots[i].declined = true;
}

/* Keep readbacks on the guest path. Group adjacent draws with identical
 * layout. A group is a candidate, not necessarily a complete picture. */
static inline bool SnesDs_RasterRecord(SnesDsRasterHistory *h, const SrRasterCommand *cmd) {
    if (cmd && cmd->op == SR_RASTER_READ) return false;
    if (!cmd || cmd->op != SR_RASTER_PAINT || !cmd->runs || !cmd->count ||
        cmd->runs[0].bits != 4 || !h->count) {
        SnesDs_RasterForget(h);
        return false;
    }
    const SrIndexedRun *r = cmd->runs;
    SnesDsTileRaster *p = h->slots + h->current;
    if (!h->active || p->base != r->base || p->width != r->width || p->height != r->height) {
        if (!h->active) {
            SnesDs_RasterForget(h);
            h->current = 0;
            h->active = true;
        } else if (++h->current == h->count) h->current = 0;
        for (unsigned i = 0; i < h->capacity; ++i)
            if (h->copies[i].tag == h->current + 1) h->copies[i].tag = 0;
        p = h->slots + h->current;
        SnesDs_TileRasterBegin(p, p->storage, p->capacity);
    }
    return SnesDs_TileRasterCommand(p, cmd);
}

/* Tag a transfer at issue with the newest retained drawing at its source.
 * Only metadata is searched, never pixel contents. */
static inline void SnesDs_RasterCopy(SnesDsRasterHistory *h, uint32_t dst,
                                    uint32_t src, uint32_t bytes) {
    if (!h->active) return;
    unsigned tag = 0, i = h->current;
    for (unsigned k = 0; k < h->count; ++k) {
        if (!h->slots[i].declined && h->slots[i].base == src) {
            tag = i + 1;
            break;
        }
        i = i ? i - 1 : h->count - 1;
    }
    SrTransfer run = {dst, src, bytes, tag};
    sr_transfer_record(h->copies, h->capacity, run);
}

static inline const SnesDsTileRaster *SnesDs_RasterResolve(const SnesDsRasterHistory *h,
        const SrPpuGrid *image, const uint16_t *vram) {
    if (!h->active || !image || image->bits != 4 || image->word >= 32768 ||
        image->grid.cols > 32 || image->grid.rows > 24) return NULL;
    const SrTransfer *t = sr_transfer_find(h->copies, h->capacity, image->word * 2u);
    if (!t || !t->tag || t->tag > h->count ||
        t->bytes < 32u * image->grid.rows * image->grid.cols) return NULL;
    const SnesDsTileRaster *p = &h->slots[t->tag - 1];
    return p->base == t->src && SnesDs_TileRasterMatches(p, image, vram) ? p : NULL;
}
#endif
