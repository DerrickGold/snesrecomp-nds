#ifndef SNESDS_RASTER_H
#define SNESDS_RASTER_H

#include "snesrecomp/raster.h"
#include <stdbool.h>
#include <stddef.h>

/* Inclusive coordinates, two actual palette indices. A zero index still
 * writes. Storage belongs to the caller and must survive submission. */
typedef struct SnesDsStrip {
    uint8_t left, top, right, bottom, ink;
} SnesDsStrip;

typedef struct SnesDsRaster {
    SnesDsStrip *strips;
    unsigned count, capacity;
    uint32_t base;
    uint16_t width, height;
    uint8_t bits;
    bool declined;
} SnesDsRaster;

/* Each list draws into a fresh viewport with a single surface and palette.
 * The caller reserves room for any other geometry and decides whether a
 * complete picture is actually eligible for presentation. */
static inline void SnesDs_RasterBegin(SnesDsRaster *list, SnesDsStrip *storage,
                                     unsigned capacity) {
    SnesDsRaster fresh = {storage, 0, capacity > 1536 ? 1536 : capacity, 0, 0, 0, 0, false};
    *list = fresh;
}

/* Wide lists use one full palette index per strip. Narrow lists still
 * pack two parity indices. The caller selects the matching texture set
 * before the first run, so narrow consumers cannot silently lose bits. */
static inline void SnesDs_RasterBegin8(SnesDsRaster *list, SnesDsStrip *storage,
                                      unsigned capacity) {
    SnesDs_RasterBegin(list, storage, capacity);
    list->bits = 8;
}

static inline unsigned SnesDs_RasterIndex(const SnesDsRaster *list, SnesDsStrip strip,
                                         unsigned x, unsigned y) {
    if (list->bits == 8) return strip.ink;
    return ((x ^ y) & 1) ? strip.ink >> 4 : strip.ink & 15u;
}

/* Check eligibility before either append path can extend a strip. */
static inline bool SnesDs_RasterAccept(SnesDsRaster *list, SrRasterResult result,
                                       const SrIndexedRun *run) {
    if (list->declined) return false;
    if (result == SR_RASTER_EMPTY) return true;
    if (result != SR_RASTER_RUN || !run || !list->strips ||
        (list->bits == 8 ? (run->bits != 8 || run->even != run->odd)
                         : ((run->bits != 4 && run->bits != 2) ||
                            run->even >= (1u << run->bits) || run->odd >= (1u << run->bits))) ||
        run->width > 256 || run->height > 192 ||
        run->y >= run->height || !run->count || run->x + run->count > run->width ||
        (list->count && (list->base != run->base || list->width != run->width ||
          list->height != run->height || list->bits != run->bits))) {
        list->declined = true;
        return false;
    }
    if (!list->count) {
        list->base = run->base;
        list->width = run->width;
        list->height = run->height;
        list->bits = run->bits;
    }
    return true;
}

/* Never publish a prefix on failure. The normal append path preserves
 * paint order. The resolved path also has an index into the preceding row. */
static inline bool SnesDs_RasterAddRun(SnesDsRaster *list, const SrIndexedRun *run,
                                       uint16_t *columns) {
    unsigned ink = list->bits == 8 ? run->even : run->even | (run->odd << 4);
    unsigned right = run->x + run->count - 1u;
    if (columns) {
        unsigned previous = columns[run->x];
        if (previous) {
            SnesDsStrip *above = &list->strips[previous - 1];
            if (above->right == right && above->ink == ink && above->bottom + 1 == run->y) {
                above->bottom = (uint8_t)run->y;
                return true;
            }
        }
    } else if (list->count) {
        SnesDsStrip *last = &list->strips[list->count - 1];
        if (ink == last->ink) {
            if (last->left == run->x && last->right == right && last->bottom + 1 == run->y) {
                last->bottom = (uint8_t)run->y;
                return true;
            }
            if (last->top == run->y && last->bottom == run->y && last->right + 1 == run->x) {
                last->right = (uint8_t)right;
                return true;
            }
        }
    }
    if (list->count >= list->capacity) {
        list->declined = true;
        return false;
    }
    if (columns) columns[run->x] = (uint16_t)(list->count + 1);
    SnesDsStrip rect = {(uint8_t)run->x, (uint8_t)run->y, (uint8_t)right, (uint8_t)run->y, (uint8_t)ink};
    list->strips[list->count++] = rect;
    return true;
}

static inline bool SnesDs_RasterAppend(SnesDsRaster *list, SrRasterResult result,
                                       const SrIndexedRun *run) {
    if (!SnesDs_RasterAccept(list, result, run)) return false;
    return result == SR_RASTER_EMPTY || SnesDs_RasterAddRun(list, run, NULL);
}

/* One list belongs to a single address space and presentation interval.
 * Any missing command, fence, or rejected member poisons the entire list.
 * Start a new list only at a boundary established by the caller. */
static inline bool SnesDs_RasterCommand(SnesDsRaster *list, const SrRasterCommand *command) {
    if (!command || command->op != SR_RASTER_PAINT || !command->count || !command->runs) {
        list->declined = true;
        return false;
    }
    for (unsigned i = 0; i < command->count; ++i)
        if (!SnesDs_RasterAppend(list, SR_RASTER_RUN, &command->runs[i])) return false;
    return true;
}

/* Use only for disjoint, resolved spans in row-major order. The previous
 * strip at each starting column can extend vertically even when unrelated
 * strips were appended in between. Gaps remain untouched. */
typedef struct SnesDsRasterRows {
    SnesDsRaster list;
    uint16_t columns[256]; /* one-based strip indices */
    uint16_t row, end;
} SnesDsRasterRows;

static inline void SnesDs_RasterRowsBegin(SnesDsRasterRows *rows, SnesDsStrip *storage,
                                          unsigned capacity, bool wide) {
    *rows = (SnesDsRasterRows){0};
    if (wide) SnesDs_RasterBegin8(&rows->list, storage, capacity);
    else SnesDs_RasterBegin(&rows->list, storage, capacity);
}

static inline bool SnesDs_RasterRowsAppend(SnesDsRasterRows *rows, const SrIndexedRun *run) {
    SnesDsRaster *list = &rows->list;
    if (!SnesDs_RasterAccept(list, SR_RASTER_RUN, run)) return false;
    if (run->y < rows->row || (run->y == rows->row && run->x < rows->end)) {
        list->declined = true;
        return false;
    }
    rows->row = run->y;
    rows->end = run->x + run->count;
    return SnesDs_RasterAddRun(list, run, rows->columns);
}

#endif
