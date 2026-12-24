#ifndef SNESDS_RASTER_BLOCKS_H
#define SNESDS_RASTER_BLOCKS_H

#include "snesds_raster.h"
#include "snesrecomp/indexed_row.h"

static inline unsigned SnesDs_LeadingBits(uint32_t v) {
#if defined(__GNUC__) || defined(__clang__)
    return v ? (unsigned)__builtin_clz((unsigned)v) : 32;
#else
    unsigned n = 0;
    while (n < 32 && !(v & (0x80000000u >> n))) ++n;
    return n;
#endif
}

/* A complete resolved layer, after any readbacks and later writes have
 * been accounted for. Gaps leave the target untouched. Choose transparent
 * zero only when the layer's compositing rules allow it. Adjacent colors
 * can span block boundaries. Any failure rejects the whole list. */
static inline bool SnesDs_RasterBlocks4(SnesDsRasterRows *rows,
        SnesDsStrip *storage, unsigned capacity, const SrIndexedBlock4 *blocks,
        unsigned count, uint32_t base, unsigned width, unsigned height,
        bool transparent_zero) {
    if (!rows) return false;
    SnesDs_RasterRowsBegin(rows, storage, capacity, false);
    if (!width || width > 256 || (width & 7u) || !height || height > 192 ||
        (count && !storage) || count > width / 8u * height || (count && !blocks)) {
        rows->list.declined = true;
        return false;
    }
    SrIndexedRun run = {base, (uint16_t)width, (uint16_t)height, 0, 0, 0, 4, 0, 0};
    // Shape and order are checked once per cell. Emitted intervals are
    // disjoint, so only the vertical merge and capacity check remain.
    rows->list.width = run.width;
    rows->list.height = run.height;
    rows->list.bits = run.bits;
    rows->list.base = base;
    unsigned next = 0;
    for (unsigned i = 0; i < count; ++i) {
        const SrIndexedBlock4 *block = &blocks[i];
        unsigned x = block->column * 8u, y = block->y;
        unsigned pos = y * 256u + x;
        if (pos < next || x >= width || y >= height) {
            rows->list.declined = true;
            return false;
        }
        next = pos + 8;
        // Put the leftmost lane in the high nibble. The first different
        // color or first hole ends this interval, whichever comes first.
        const uint8_t *p = block->row.pair;
        uint32_t pairs = ((uint32_t)p[0]<<24) | ((uint32_t)p[1]<<16) |
                         ((uint32_t)p[2]<<8) | p[3];
        uint32_t colors = ((pairs & 0x0f0f0f0fu) << 4) | ((pairs >> 4) & 0x0f0f0f0fu);
        uint32_t mask = block->row.mask;
        while (mask) {
            unsigned j = SnesDs_LeadingBits(mask)-24;
            uint32_t rest = colors << (4*j);
            unsigned color = rest >> 28;
            unsigned n = SnesDs_LeadingBits(rest ^ (color * 0x11111111u)) / 4;
            unsigned present = SnesDs_LeadingBits(~(mask << (24+j)));
            if (n > present) n = present;
            mask &= 255u >> (j+n);
            if (transparent_zero && !color) continue;
            if (run.count && run.y == y && (unsigned)run.x + run.count == x+j && run.even == color) {
                run.count += n;
                continue;
            }
            if (run.count && !SnesDs_RasterAddRun(&rows->list, &run, rows->columns)) return false;
            run.x = (uint16_t)(x+j);
            run.y = (uint16_t)y;
            run.count = (uint16_t)n;
            run.even = run.odd = (uint8_t)color;
        }
    }
    rows->row = run.y;
    rows->end = run.x + run.count;
    return !run.count || SnesDs_RasterAddRun(&rows->list, &run, rows->columns);
}
#endif
