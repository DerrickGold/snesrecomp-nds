// The two emulated stock reservations have guarded tails. Changing a
// pager budget must not move the second region or write into either tail.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define SNESDS_STOCK_RAM 1
#define SNESDS_ROM_PAGING 1
#define SNESDS_ROM_PAGE_BYTES 4096
#define SNESRECOMP_PLATFORM_HOOKS 1
#define SNESRECOMP_ROM_PAGING 1
#include "snesds_runtime_config.h"
#include "snesds_shared.h"

static uint8_t first[SNESDS_STOCK_ROM_CACHE_SIZE], second[SNESDS_STOCK_ROM_CACHE2_SIZE];
#undef SNESDS_STOCK_ROM_CACHE_ADDR
#undef SNESDS_STOCK_ROM_CACHE2_ADDR
#define SNESDS_STOCK_ROM_CACHE_ADDR ((uintptr_t)first)
#define SNESDS_STOCK_ROM_CACHE2_ADDR ((uintptr_t)second)
#include "../arm9/rom_shadow.c"

int main(void)
{
    memset(first, 0xa5, sizeof first);
    memset(second, 0xa5, sizeof second);
    s.bytes = first;
    assert(kCacheSlots == (SNESDS_ROM_PRIMARY_BYTES + SNESDS_ROM_SECONDARY_BYTES) / kPageSize);
    for (unsigned i = 0; i < kCacheSlots; ++i) {
        uint8_t *bytes = SlotBytes(i);
        const unsigned at = i * kPageSize;
        assert(bytes == (at < SNESDS_ROM_PRIMARY_BYTES ? first + at :
                         second + (at - SNESDS_ROM_PRIMARY_BYTES)));
        memset(bytes, 0x3c, kPageSize);
    }
    for (unsigned i = 0; i < sizeof first; ++i)
        assert(first[i] == (i < SNESDS_ROM_PRIMARY_BYTES ? 0x3c : 0xa5));
    for (unsigned i = 0; i < sizeof second; ++i)
        assert(second[i] == (i < SNESDS_ROM_SECONDARY_BYTES ? 0x3c : 0xa5));
    puts("ROM page boundaries and reserved tails passed");
}
