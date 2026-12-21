/* Host regression. From the package root, set rt to the snesrecomp-go runtime.
 * cc -std=c11 -Iinclude -I"$rt/include" -I"$rt/src" tools/rom_peek_test.c \
 *    "$rt/src/snes/rom.c" -o build/rom-peek && build/rom-peek
 * Also run with -DSNESDS_SPLIT_ROM_HITS=1 -DSNESDS_DTCM_ROM_INDEX=8.
 * Add -DSNESDS_ROM_RRIP=1 to check re-reference priorities. Use an
 * index of 4 instead of 8 to exercise a dynamically allocated map. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define SNESDS_STOCK_RAM 0
#define SNESDS_ROM_PAGING 1
#define SNESDS_ROM_PAGE_BYTES 4096
#define SNESDS_ROM_CACHE_SLOTS 3
#define SNESRECOMP_PLATFORM_HOOKS 1
#define SNESRECOMP_ROM_PAGING 1
#include "snesds_runtime_config.h"

/* Exercise the real pager and inspect even its private recency state. */
static unsigned io;
#if SNESDS_RASTER_ROM_BYTES
uint32_t SnesDs_Clock(void) { return io; }
#endif
#define fseek(...) (++io, fseek(__VA_ARGS__))
#define fread(...) (++io, fread(__VA_ARGS__))
#include "../arm9/rom_shadow.c"
#undef fseek
#undef fread

enum { pages = 8, length = pages * kPageSize };
static uint8_t image[length], actual[length + 2], expected[length + 2];

static void Check(uint32_t offset, size_t size, bool hit)
{
    uint8_t state[sizeof s], hot[sizeof recent], map[pages];
    SnesDsRomShadowStats stats = g_snesds_rom_shadow_stats;
    const unsigned before = io;
    memcpy(state, &s, sizeof s);
    memcpy(hot, &recent, sizeof recent);
    memcpy(map, s.page_slots, sizeof map);
#if SNESDS_DTCM_ROM_INDEX
    uint8_t index[sizeof rom_index];
    memcpy(index, &rom_index, sizeof index);
#endif
    memset(actual, 0xcd, sizeof actual);
    memset(expected, 0xcd, sizeof expected);
    if (hit) memcpy(expected + 1, image + offset, size);
    assert(sr_platform_rom_peek(offset, actual + 1, size) == hit);
    assert(!memcmp(actual, expected, sizeof actual));
    assert(io == before);
    assert(!memcmp(state, &s, sizeof s) && !memcmp(hot, &recent, sizeof recent));
    assert(!memcmp(map, s.page_slots, sizeof map));
    assert(!memcmp(&stats, &g_snesds_rom_shadow_stats, sizeof stats));
#if SNESDS_DTCM_ROM_INDEX
    assert(!memcmp(index, &rom_index, sizeof index));
#endif
}

#if SNESDS_ROM_RRIP
/* Independently age one step at a time until a victim is available.
 * The first four fills below left pages 7, 0, 1 in that slot order. */
static void CheckReplacement(void)
{
    unsigned occupant[] = {7, 0, 1}, priority[] = {1, 0, 0};
    unsigned loads = 4;
    uint32_t rng = 12;
    for (unsigned step = 0; step < 10000; ++step) {
        rng = rng * 1664525u + 1013904223u;
        const unsigned page = (rng >> 16) % pages;
        unsigned slot = 0;
        while (slot < kCacheSlots && occupant[slot] != page) ++slot;
        if (slot == kCacheSlots) {
            while (priority[0] && priority[1] && priority[2])
                for (unsigned i = 0; i < kCacheSlots; ++i) --priority[i];
            slot = 0;
            while (priority[slot]) ++slot;
            occupant[slot] = page;
            priority[slot] = 1;
            ++loads;
        } else {
            priority[slot] = 2;
        }
        const uint8_t *bytes = Page(page);
        assert(bytes == SlotBytes(slot));
        assert(!memcmp(bytes, image + page * kPageSize, kPageSize));
        assert(g_snesds_rom_shadow_stats.loads == loads);
        assert(g_snesds_rom_shadow_stats.evictions == loads - kCacheSlots);
        for (unsigned i = 0; i < kCacheSlots; ++i) {
            assert(rom_index.priority[i] == priority[i]);
            assert(s.page_slots[occupant[i]] == i);
        }
    }
    /* Cross-page reads must survive eviction and reapply patches. */
    sr_platform_rom_copy(0, actual, length);
    assert(!memcmp(actual, image, length));
}
#endif

int main(void)
{
    assert(!SnesDs_RomPrefetch(0));
    assert(!sr_platform_rom_peek(0, actual, 1));
    FILE *file = tmpfile();
    assert(file);
    for (unsigned i = 0; i < length; ++i)
        image[i] = (uint8_t)(i * 23u + (i / kPageSize) * 91u);
    assert(fwrite(image, 1, length, file) == length);
    SrRomInfo info;
    assert(SnesDs_RomPagedInit(file, &info));
    assert(!sr_platform_rom_peek(0, NULL, 1));
    assert(sr_platform_rom_peek(length, NULL, 0));
    Check(length + 1u, 0, false);
    Check(length, 1, false);
    Check(UINT32_MAX, 2, false);
    Check(1, SIZE_MAX, false);
    Check(0, 1, false);
    assert(sr_platform_rom_read8(2 * kPageSize) == image[2 * kPageSize]);
    assert(sr_platform_rom_read8(0) == image[0]);
    Check(0, kPageSize, true);
    Check(kPageSize - 1, 2, false);
    Check(kPageSize - 1, kPageSize + 2, false); /* missing middle */
    assert(sr_platform_rom_read8(kPageSize) == image[kPageSize]);
    Check(23, 17, true);
    Check(kPageSize - 1, 2, true);
    Check(2 * kPageSize - 1, 3, true); /* noncontiguous cache slots */
    Check(0, 3 * kPageSize, true);
    Check(0, 3 * kPageSize + 1, false);
    image[2 * kPageSize - 1] ^= 0xffu;
    image[2 * kPageSize] ^= 0xffu;
    assert(sr_platform_rom_patch(2 * kPageSize - 1, image + 2 * kPageSize - 1, 2));
    Check(2 * kPageSize - 1, 2, true);
    assert(!SnesDs_RomPrefetch(length));
    assert(SnesDs_RomPrefetch(2 * kPageSize));
    /* Neither a peek nor a hint should promote page two. */
    assert(sr_platform_rom_read8(length - 1) == image[length - 1]);
    Check(2 * kPageSize, 1, false);
    Check(length - 1, 1, true);
    Check(length - 1, 2, false);
    assert(g_snesds_rom_shadow_stats.loads == 4 && g_snesds_rom_shadow_stats.evictions == 1);
#if SNESDS_ROM_RRIP
    CheckReplacement();
#endif
    unsigned loads = g_snesds_rom_shadow_stats.loads;
    assert(SnesDs_RomPrefetch(2 * kPageSize));
    Check(2 * kPageSize, 1, true); /* patched data */
    assert(SnesDs_RomPrefetch(2 * kPageSize + 1));
    assert(g_snesds_rom_shadow_stats.loads == loads + 1);
#if SNESDS_RASTER_ROM_BYTES
    // The last page is the recent-page shortcut. Poisoning returned
    // video memory must not affect peeks, demand loads or patches.
    static uint8_t scratch[SNESDS_RASTER_ROM_BYTES];
    for (unsigned i = 0; i < 32; ++i) {
        SnesDs_RomRasterStorage(scratch);
        assert(s.slot_count == (kMaxSlots < pages ? kMaxSlots : pages));
        for (unsigned j = 0; j < pages; ++j)
            assert(sr_platform_rom_read8(j * kPageSize) == image[j * kPageSize]);
        unsigned slot = s.slot_count - 1;
        unsigned address = s.slots[slot].page * kPageSize;
        assert(sr_platform_rom_read8(address) == image[address]);
        SnesDs_RomRasterStorage(NULL);
        memset(scratch, 0xcd, sizeof scratch);
        assert(s.slot_count == kCacheSlots && g_snesds_rom_shadow_stats.populated_slots == kCacheSlots);
        Check(address, 1, false);
        assert(sr_platform_rom_read8(address) == image[address]);
        sr_platform_rom_copy(0, actual, length);
        assert(!memcmp(actual, image, length));
    }
#endif
    fclose(file);
    free(s.bytes);
    free(s.patches);
#if SNESDS_DTCM_ROM_INDEX
    if (s.page_slots != rom_index.pages)
#endif
        free(s.page_slots);
    return 0;
}
