#ifndef SNESDS_ROM_SHADOW_H
#define SNESDS_ROM_SHADOW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

// Also sizes the page map in boot_heap.c.
#ifndef SNESDS_ROM_PAGE_BYTES
#if SNESDS_STOCK_RESIDENT_IR || SNESDS_STOCK_HYBRID_IR
#define SNESDS_ROM_PAGE_BYTES (4u * 1024u)
#else
#define SNESDS_ROM_PAGE_BYTES (8u * 1024u)
#endif
#endif

// The bytes that the pager uses of each fixed run in the 4 MiB layout, in whole
// pages. A port can set less and store other data in the rest. Also for
// boot_heap.c.
#ifndef SNESDS_ROM_PRIMARY_BYTES
#define SNESDS_ROM_PRIMARY_BYTES (SNESDS_STOCK_ROM_CACHE_SIZE / SNESDS_ROM_PAGE_BYTES * SNESDS_ROM_PAGE_BYTES)
#endif
#ifndef SNESDS_ROM_SECONDARY_BYTES
#define SNESDS_ROM_SECONDARY_BYTES (SNESDS_STOCK_ROM_CACHE2_SIZE / SNESDS_ROM_PAGE_BYTES * SNESDS_ROM_PAGE_BYTES)
#endif

#if SNESDS_ROM_SHADOW || SNESDS_ROM_PAGING
typedef struct SnesDsRomShadowStats {
    uint32_t capacity_bytes;
    uint32_t patch_bytes;
    uint32_t loads;
    uint32_t evictions;
    uint32_t populated_slots;
    uint32_t worst_frame_loads;
    uint32_t boot_loads;
#if SNESDS_RASTER_ROM_BYTES
    uint32_t borrowed_bytes, read_ticks;
#endif
} SnesDsRomShadowStats;

extern SnesDsRomShadowStats g_snesds_rom_shadow_stats;

#if SNESDS_ROM_PAGING
#include "snes/rom.h"
/* Takes ownership of file, including on failure. */
bool SnesDs_RomPagedInit(FILE *file, SrRomInfo *info);
bool SnesDs_RomPrefetch(uint32_t offset);
#if SNESDS_RASTER_ROM_BYTES
// Main thread only. Return the entire loan with NULL before staging DMA.
void SnesDs_RomRasterStorage(void *memory);
#endif
#endif
#if SNESDS_ROM_SHADOW
/* raw is the file as loaded at boot. reference is the cart's normalized ROM
 * after the game has applied its boot patches and outlives the pager. */
bool SnesDs_RomShadowInit(const char *path, const uint8_t *raw, size_t raw_size,
                         size_t payload_offset, const uint8_t *reference,
                         size_t reference_size);
#endif
void SnesDs_RomShadowFrameEnd(void);
void SnesDs_RomShadowBootEnd(void);
#endif

#endif
