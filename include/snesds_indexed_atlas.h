#ifndef SNESDS_INDEXED_ATLAS_H
#define SNESDS_INDEXED_ATLAS_H
#include <stdint.h>
#include <stdbool.h>

typedef struct SnesDsAtlasStrip {
    uint16_t texel;
    uint8_t column, y, cells;
} SnesDsAtlasStrip;

typedef struct SnesDsAtlas4 {
    uint32_t *pixels;
    SnesDsAtlasStrip *strips;
    unsigned capacity, limit, used, count;
    bool declined;
} SnesDsAtlas4;

/* Append one resolved eight-pixel group to a 256-wide, 4-bit indexed
 * texture. Preserve submission order and keep strips on one texture row.
 * The caller owns storage and discards the whole plan after a miss. */
static inline bool SnesDs_AtlasAppend4(SnesDsAtlas4 *a, unsigned column,
        unsigned y, uint32_t pixels) {
    if (a->declined) return false;
    if (!a->strips || !a->pixels || column >= 32 || y >= 192 ||
        a->used >= a->capacity || a->used >= 8192) {
        a->declined = true;
        return false;
    }
    if (a->count && (a->used & 31u)) {
        SnesDsAtlasStrip *last = &a->strips[a->count - 1];
        if (y == last->y && column == (unsigned)last->column + last->cells) {
            ++last->cells;
            a->pixels[a->used++] = pixels;
            return true;
        }
    }
    if (a->count >= a->limit || a->count >= 1536) {
        a->declined = true;
        return false;
    }
    SnesDsAtlasStrip *s = &a->strips[a->count++];
    s->column = (uint8_t)column;
    s->y = (uint8_t)y;
    s->cells = 1;
    s->texel = (uint16_t)(8*a->used);
    a->pixels[a->used++] = pixels;
    return true;
}
#endif
