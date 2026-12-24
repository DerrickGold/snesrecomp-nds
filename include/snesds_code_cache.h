#ifndef SNESDS_CODE_CACHE_H
#define SNESDS_CODE_CACHE_H

#include "snesds_overlay.h"

typedef struct {
    SnesDsOverlay overlay;
    unsigned page;
    uint64_t last_used;
} SnesDsCodeSlot;

typedef struct {
    SnesDsCodeSlot *slots;
    unsigned count;
    uint64_t clock;
    unsigned loads, evictions, hits, busy, errors;
} SnesDsCodeCache;

typedef struct {
    SnesDsOverlay *overlay;
    void *entry;
} SnesDsCodeLease;

/* Page XXXX's image for slot N is linked at slot N's base (SnesDs_OverlayLoadPage).
 * Use only on the game thread. Keep the lease until the activation returns. */
bool SnesDs_CodeAcquire(SnesDsCodeCache *cache, unsigned page,
                        size_t entry_offset, SnesDsCodeLease *lease);
void SnesDs_CodeRelease(SnesDsCodeLease *lease);

/* Packaging reads the slots of a cache from the linked program (TOOLS.md "Slots of
 * code pages"). These go at file scope, behind the definition of what they name,
 * and take no memory.
 *
 * SNESDS_CODE_CACHE names a cache of the program. It needs its slots where it is
 * defined, and they stay where they are.
 *
 * A slot has to lie in memory that is set aside for code pages: the code area of
 * the layer (SNESDS_STOCK_CODE_CACHE_ADDR), a whole array of the program that
 * SNESDS_CODE_ARRAY names, or memory above the heap that SNESDS_CODE_AREA names.
 *
 * A test on another machine compiles them, but nothing reads them there. */
#ifdef __arm__
#define SNESDS_CODE_CACHE(cache) \
    extern SnesDsCodeCache __snesds_code_cache_##cache __attribute__((alias(#cache), used))
#define SNESDS_CODE_ARRAY(array) \
    extern __typeof__(array) __snesds_code_area_##array __attribute__((alias(#array), used))
#define SNESDS_CODE_AREA(tag, start, bytes) SNESDS_NAME_MEMORY(__snesds_code_area_##tag, start, bytes)

/* An absolute symbol with a size. */
#define SNESDS_NAME_MEMORY(symbol, start, bytes) \
    __asm__(".global " #symbol "\n.type " #symbol ", %%object\n" \
            ".set " #symbol ", %c0\n.size " #symbol ", %c1" :: "i"(start), "i"(bytes))
#else
#define SNESDS_CODE_CACHE(cache) extern SnesDsCodeCache __snesds_code_cache_##cache
#define SNESDS_CODE_ARRAY(array) extern __typeof__(array) __snesds_code_area_##array
#define SNESDS_CODE_AREA(tag, start, bytes) extern uint8_t __snesds_code_area_##tag[(start) ? (bytes) : 0]
#endif

#endif
