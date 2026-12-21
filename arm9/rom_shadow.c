#include "rom_shadow.h"
#include "hw_trace.h"

#if SNESDS_ROM_SHADOW || SNESDS_ROM_PAGING
#include "snesds_shared.h"
#include "snesrecomp/runtime_config.h"
#include "snesrecomp/platform_hooks.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef SNESDS_ROM_RRIP
#define SNESDS_ROM_RRIP 0
#endif
#if SNESDS_ROM_RRIP && !SNESDS_DTCM_ROM_INDEX
#error ROM RRIP requires the split DTCM page index
#endif

#ifndef SNESDS_ROM_PAGE_BYTES
#if SNESDS_STOCK_RESIDENT_IR || SNESDS_STOCK_HYBRID_IR
#define SNESDS_ROM_PAGE_BYTES (4u * 1024u)
#else
#define SNESDS_ROM_PAGE_BYTES (8u * 1024u)
#endif
#endif

// Expanded-memory builds allocate their cache dynamically. Allow matched
// capacity experiments without changing the stock layout's fixed regions.
#ifndef SNESDS_ROM_CACHE_SLOTS
#define SNESDS_ROM_CACHE_SLOTS 48
#endif

// Limit the usable prefix without moving either physical reservation.
// An adapter can store other data in the unused suffix of each run.
#if SNESDS_STOCK_RAM
#ifdef SNESDS_ROM_PRIMARY_BYTES
_Static_assert(SNESDS_ROM_PRIMARY_BYTES <= SNESDS_STOCK_ROM_CACHE_SIZE &&
               SNESDS_ROM_PRIMARY_BYTES % SNESDS_ROM_PAGE_BYTES == 0,
               "primary pager budget must fit its reservation in whole pages");
#else
#define SNESDS_ROM_PRIMARY_BYTES SNESDS_STOCK_ROM_CACHE_SIZE
#endif
#ifdef SNESDS_ROM_SECONDARY_BYTES
_Static_assert(SNESDS_ROM_SECONDARY_BYTES <= SNESDS_STOCK_ROM_CACHE2_SIZE &&
               SNESDS_ROM_SECONDARY_BYTES % SNESDS_ROM_PAGE_BYTES == 0,
               "secondary pager budget must fit its reservation in whole pages");
#else
#define SNESDS_ROM_SECONDARY_BYTES SNESDS_STOCK_ROM_CACHE2_SIZE
#endif
#endif

enum {
    kPageSize = SNESDS_ROM_PAGE_BYTES,
#if SNESDS_STOCK_RAM
    // Two fixed runs of pages (snesds_shared.h): the original reservation, then the
    // main RAM freed by moving the ARM7's sample cache into VRAM.
    kFirstRunSlots = SNESDS_ROM_PRIMARY_BYTES / kPageSize,
    kCacheSlots = kFirstRunSlots + SNESDS_ROM_SECONDARY_BYTES / kPageSize,
#else
    kCacheSlots = SNESDS_ROM_CACHE_SLOTS,
#endif
#if SNESDS_RASTER_ROM_BYTES
    kMaxSlots = kCacheSlots + SNESDS_RASTER_ROM_BYTES / kPageSize,
#else
    kMaxSlots = kCacheSlots,
#endif
    kUncached = UINT8_MAX,
};

typedef struct RomPatch {
    uint32_t offset;
    uint8_t value;
} RomPatch;

typedef struct RomSlot {
    uint32_t page;
#if !SNESDS_ROM_RRIP
    uint64_t last_access;
#endif
} RomSlot;

_Static_assert(kPageSize > 0 && !(kPageSize & (kPageSize - 1u)),
               "ROM cache pages must be a power of two");
_Static_assert(kCacheSlots > 0 && kMaxSlots < kUncached, "ROM cache slots must fit the page table");
#if SNESDS_STOCK_RAM
#if SNESDS_STOCK_RASTER_RESERVE
_Static_assert(SNESDS_STOCK_ROM_CACHE_SIZE % kPageSize == 0,
               "Primary ROM cache must use whole pages below the raster tables");
#endif
_Static_assert(SNESDS_STOCK_ROM_CACHE2_SIZE <= 256u * 1024u &&
               SNESDS_STOCK_ROM_CACHE2_SIZE % kPageSize == 0,
               "secondary ROM cache must use whole pages within its 256 KiB reservation");
#endif

#if SNESDS_ROM_PAGING
static SNESRECOMP_HOT_DISPATCH_BSS struct {
    uint32_t page;
    const uint8_t *bytes;
} recent;
#endif

static struct {
    FILE *file;
    const uint8_t *reference;
    size_t payload_offset;
    size_t page_count;
    size_t slot_count;
    uint8_t *page_slots;
    RomPatch *patches;
    size_t patch_count;
    uint8_t *bytes;
#if SNESDS_RASTER_ROM_BYTES
    uint8_t *raster;
#endif
    RomSlot slots[kMaxSlots];
#if !SNESDS_ROM_RRIP
    uint64_t access;
#endif
    uint8_t last_slot;
    uint32_t last_frame_loads;
} s;

SnesDsRomShadowStats g_snesds_rom_shadow_stats;

#if SNESDS_DTCM_ROM_INDEX
#if !SNESDS_SPLIT_ROM_HITS || !SNESDS_ROM_PAGING || SNESDS_ROM_SHADOW
#error The small ROM index requires the split paging path
#endif
/* Larger ROMs can still use a dynamically sized page table. */
static SNESRECOMP_HOT_DISPATCH_BSS struct {
    uint8_t *map;
    uint32_t count;
#if SNESDS_ROM_RRIP
    uint8_t priority[kMaxSlots];
#else
    uint32_t ticks;
    uint16_t order[kMaxSlots];
#endif
    uint8_t pages[SNESDS_DTCM_ROM_INDEX];
} rom_index;

#if SNESDS_ROM_RRIP
/* Three re-reference priorities. A newly inserted page gets one chance,
 * a hit gets two. Age only on a full-cache miss with no zero-priority
 * victim. Ties go to the first slot, including when all slots are hot. */
static __attribute__((noinline)) uint8_t VictimSlot(void)
{
    uint8_t victim = 0;
    for (unsigned i = 0; i < s.slot_count; ++i) {
        if (!rom_index.priority[i]) return (uint8_t)i;
        if (rom_index.priority[i] < rom_index.priority[victim])
            victim = (uint8_t)i;
    }
    const uint8_t age = rom_index.priority[victim];
    for (unsigned i = 0; i < s.slot_count; ++i)
        rom_index.priority[i] -= age;
    return victim;
}
#else
/* Fold the order since the last flush into 64-bit timestamps only when
 * eviction needs the full order, or before a 16-bit rank would wrap. */
static __attribute__((noinline)) void FlushAccessOrder(void)
{
    for (size_t i = 0; i < s.slot_count; ++i) {
        if (rom_index.order[i]) {
            s.slots[i].last_access = s.access + rom_index.order[i];
            rom_index.order[i] = 0;
        }
    }
    s.access += rom_index.ticks;
    rom_index.ticks = 0;
}
#endif
#endif

static
#if SNESDS_DTCM_ROM_INDEX
inline __attribute__((always_inline))
#endif
uint8_t *SlotBytes(unsigned slot)
{
#if SNESDS_RASTER_ROM_BYTES
    if (slot >= kCacheSlots) return s.raster + (slot - kCacheSlots) * kPageSize;
#endif
#if SNESDS_STOCK_RAM
    if (slot >= kFirstRunSlots)
        return (uint8_t *)SNESDS_STOCK_ROM_CACHE2_ADDR + (slot - kFirstRunSlots) * kPageSize;
#endif
#if SNESDS_DTCM_ROM_INDEX && SNESDS_STOCK_RAM
    return (uint8_t *)SNESDS_STOCK_ROM_CACHE_ADDR + slot * kPageSize;
#else
    return s.bytes + slot * kPageSize;
#endif
}

static bool InitCache(FILE *file, size_t payload_offset, size_t size,
                      const uint8_t *reference)
{
    const size_t page_count = size / kPageSize;
    const size_t slots = page_count < kCacheSlots ? page_count : kCacheSlots;
#if SNESDS_DTCM_ROM_INDEX
    uint8_t *page_slots = page_count <= sizeof rom_index.pages ? rom_index.pages : malloc(page_count);
#else
    uint8_t *page_slots = malloc(page_count);
#endif
#if SNESDS_STOCK_RAM
    uint8_t *cache = (uint8_t *)SNESDS_STOCK_ROM_CACHE_ADDR;
#else
    uint8_t *cache = malloc(slots * kPageSize);
#endif
    if (!page_slots || !cache) {
#if SNESDS_DTCM_ROM_INDEX
        if (page_slots != rom_index.pages) free(page_slots);
#else
        free(page_slots);
#endif
#if !SNESDS_STOCK_RAM
        free(cache);
#endif
        return false;
    }
#if SNESDS_DTCM_ROM_INDEX
    rom_index.map = page_slots;
    rom_index.count = page_count;
#endif
    memset(page_slots, kUncached, page_count);
    s.reference = reference;
    s.payload_offset = payload_offset;
    s.page_count = page_count;
    s.slot_count = slots;
    s.page_slots = page_slots;
    s.bytes = cache;
    s.file = file;
    s.last_slot = kUncached;
#if SNESDS_ROM_PAGING
    recent.page = UINT32_MAX;
    recent.bytes = NULL;
#endif
    g_snesds_rom_shadow_stats.capacity_bytes = slots * kPageSize;
    return true;
}

#if SNESDS_ROM_SHADOW
bool SnesDs_RomShadowInit(const char *path, const uint8_t *raw, size_t raw_size,
                         size_t payload_offset, const uint8_t *reference,
                         size_t reference_size)
{
    if (s.file || !raw || !reference || payload_offset > raw_size ||
        raw_size - payload_offset != reference_size ||
        reference_size == 0 || reference_size % kPageSize != 0) {
        fprintf(stderr, "ROM shadow requires an unexpanded, page-aligned payload\n");
        return false;
    }

    const uint8_t *payload = raw + payload_offset;
    size_t patch_count = 0;
    for (size_t offset = 0; offset < reference_size; ++offset)
        patch_count += payload[offset] != reference[offset];

    FILE *file = fopen(path, "rb");
    RomPatch *patches = patch_count ? malloc(patch_count * sizeof(*patches)) : NULL;
    if (!file || (patch_count && !patches) || setvbuf(file, NULL, _IONBF, 0) != 0 ||
        !InitCache(file, payload_offset, reference_size, reference)) {
        fprintf(stderr, "ROM shadow could not open the file or allocate its cache\n");
        if (file) fclose(file);
        free(patches);
        return false;
    }

    size_t patch_index = 0;
    for (size_t offset = 0; offset < reference_size; ++offset) {
        if (payload[offset] != reference[offset])
            patches[patch_index++] = (RomPatch){(uint32_t)offset, reference[offset]};
    }
    s.patches = patches;
    s.patch_count = patch_count;
    g_snesds_rom_shadow_stats.patch_bytes = patch_count;
    return true;
}
#endif

#if SNESDS_ROM_PAGING
static bool ReadFile(void *user, size_t offset, void *dest, size_t size)
{
    FILE *file = user;
    return fseek(file, (long)offset, SEEK_SET) == 0 &&
        fread(dest, 1, size, file) == size;
}

bool SnesDs_RomPagedInit(FILE *file, SrRomInfo *info)
{
    if (!file) return false;
    if (s.file || !info) {
        fclose(file);
        return false;
    }
    const long file_size = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
    if (file_size <= 0 ||
        sr_rom_analyze_reader(ReadFile, file, (size_t)file_size, info) != SR_ROM_OK) {
        fclose(file);
        return false;
    }
    const size_t size = info->payload_size;
    if (size < kPageSize || size % kPageSize || (size & (size - 1u)) ||
        !InitCache(file, info->payload_offset, size, NULL)) {
        fprintf(stderr, "Paged ROM requires an unexpanded, page-aligned payload\n");
        fclose(file);
        return false;
    }
    return true;
}
#endif

// Keep the regular pager intact unless the port requests a separate
// cold path. In split mode only an uncached or invalid page reaches
// LoadSlot. Both modes share the same fill and patch logic.
#if SNESDS_SPLIT_ROM_HITS
static __attribute__((noinline)) uint8_t LoadSlot(uint32_t page)
#else
#if SNESDS_FAST_RESIDENT
__attribute__((noinline))
#endif
SNESRECOMP_HOT_DISPATCH(Page)
static const uint8_t *Page(uint32_t page)
#endif
{
    if (page >= s.page_count) {
        fprintf(stderr, "ROM shadow page out of range: %lu\n", (unsigned long)page);
        abort();
    }

#if SNESDS_SPLIT_ROM_HITS
    uint8_t slot;
#else
    uint8_t slot = s.page_slots[page];
    if (slot == kUncached)
#endif
    {
        if (g_snesds_rom_shadow_stats.populated_slots < s.slot_count) {
            slot = g_snesds_rom_shadow_stats.populated_slots++;
        } else {
#if SNESDS_ROM_RRIP
            slot = VictimSlot();
#else
#if SNESDS_DTCM_ROM_INDEX
            FlushAccessOrder();
#endif
            slot = 0;
            for (unsigned i = 1; i < s.slot_count; ++i) {
                if (s.slots[i].last_access < s.slots[slot].last_access)
                    slot = i;
            }
#endif
            s.page_slots[s.slots[slot].page] = kUncached;
            if (s.last_slot == slot) s.last_slot = kUncached;
#if SNESDS_ROM_PAGING
            if (recent.page == s.slots[slot].page) recent.page = UINT32_MAX;
#endif
            ++g_snesds_rom_shadow_stats.evictions;
        }

        uint8_t *bytes = SlotBytes(slot);
        const size_t base = (size_t)page * kPageSize;
#if SNESDS_HW_TRACE || SNESDS_RASTER_ROM_BYTES
        extern uint32_t SnesDs_Clock(void);
        const uint32_t start = SnesDs_Clock();
#endif
        if (fseek(s.file, (long)(s.payload_offset + base), SEEK_SET) ||
            fread(bytes, 1, kPageSize, s.file) != kPageSize) {
            fprintf(stderr, "ROM shadow file read failed at %#lx\n", (unsigned long)base);
            abort();
        }
#if SNESDS_HW_TRACE
        g_snesds_trace_rom_ticks += SnesDs_Clock() - start;
#endif
#if SNESDS_RASTER_ROM_BYTES
        g_snesds_rom_shadow_stats.read_ticks += SnesDs_Clock() - start;
#endif
        for (size_t i = 0; i < s.patch_count; ++i) {
            const uint32_t position = s.patches[i].offset - base;
            if (position < kPageSize) bytes[position] = s.patches[i].value;
        }
        if (s.reference && memcmp(bytes, s.reference + base, kPageSize) != 0) {
            fprintf(stderr, "ROM shadow differs from the resident ROM at page %#lx\n",
                    (unsigned long)base);
            abort();
        }
        s.page_slots[page] = slot;
        s.slots[slot].page = page;
        ++g_snesds_rom_shadow_stats.loads;
    }
#if SNESDS_SPLIT_ROM_HITS
    return slot;
}

SNESRECOMP_HOT_DISPATCH(Page)
static const uint8_t *Page(uint32_t page)
{
#if SNESDS_DTCM_ROM_INDEX
    uint8_t slot = page < rom_index.count ? rom_index.map[page] : kUncached;
#if SNESDS_ROM_RRIP
    if (slot == kUncached) {
        slot = LoadSlot(page);
        rom_index.priority[slot] = 1;
    } else {
        rom_index.priority[slot] = 2;
    }
#else
    if (slot == kUncached) slot = LoadSlot(page);
    rom_index.order[slot] = (uint16_t)++rom_index.ticks;
    if (rom_index.ticks == UINT16_MAX) FlushAccessOrder();
#endif
#else
    uint8_t slot = page < s.page_count ? s.page_slots[page] : kUncached;
    if (slot == kUncached) slot = LoadSlot(page);
#endif
#endif
#if !SNESDS_DTCM_ROM_INDEX
    if (s.last_slot != slot) {
        s.slots[slot].last_access = ++s.access;
        s.last_slot = slot;
    }
#endif
    return SlotBytes(slot);
}

#if SNESDS_ROM_SHADOW
/* The cart is available before the host starts the shadow. Keep boot reads
 * working, and return values rather than lending a pointer that can be evicted. */
uint8_t sr_platform_rom_shadow_read8(uint32_t offset, uint8_t resident)
{
    if (!s.file) return resident;
    const uint8_t value = Page(offset / kPageSize)[offset % kPageSize];
    if (value != resident) {
        fprintf(stderr, "ROM shadow byte mismatch at %#lx\n", (unsigned long)offset);
        abort();
    }
    return value;
}

void sr_platform_rom_shadow_check_span(uint32_t offset, uint32_t length)
{
    if (!s.file || length == 0) return;
    const uint32_t last = (offset + length - 1) / kPageSize;
    for (uint32_t page = offset / kPageSize; page <= last; ++page)
        (void)Page(page);
}

#endif

#if SNESDS_ROM_PAGING
#if SNESDS_RASTER_ROM_BYTES
_Static_assert(SNESDS_RASTER_ROM_BYTES % kPageSize == 0, "lend whole pages only");

// Only the main thread changes ownership, outside all page accesses.
// The borrowed slots form a suffix, so returning them never moves a
// permanent slot. Drop all aliases before the renderer can write a word.
void SnesDs_RomRasterStorage(void *memory)
{
    if (!s.file || s.raster == memory || s.page_count <= kCacheSlots) return;
    SnesDsRomShadowStats *stats = &g_snesds_rom_shadow_stats;
    while (stats->populated_slots > kCacheSlots) {
        const unsigned slot = --stats->populated_slots;
        const uint32_t page = s.slots[slot].page;
        s.page_slots[page] = kUncached;
        if (recent.page == page) {
            recent.page = UINT32_MAX;
            recent.bytes = NULL;
        }
        if (s.last_slot == slot) s.last_slot = kUncached;
#if SNESDS_DTCM_ROM_INDEX
#if SNESDS_ROM_RRIP
        rom_index.priority[slot] = 0;
#else
        rom_index.order[slot] = 0;
#endif
#endif
        ++stats->evictions;
    }
    s.raster = memory;
    s.slot_count = memory ? (s.page_count < kMaxSlots ? s.page_count : kMaxSlots) : kCacheSlots;
    stats->capacity_bytes = s.slot_count * kPageSize;
    stats->borrowed_bytes = (s.slot_count - kCacheSlots) * kPageSize;
}
#endif

bool SnesDs_RomPrefetch(uint32_t offset)
{
    uint32_t page = offset / kPageSize;
    if (!s.file || page >= s.page_count) return false;
    // Reuse normal eviction and patch handling. A redundant hint must
    // neither promote a resident slot nor change the last demand read.
    if (s.page_slots[page] == kUncached) (void)Page(page);
    return true;
}

#if SNESDS_FAST_RESIDENT
#define ROM_HIT __attribute__((optimize("O2"), target("arm"), section(".itcm.romhit")))
#else
#define ROM_HIT
#endif
ROM_HIT
static inline const uint8_t *ReadPage(uint32_t page)
{
    /* Page() leaves the most recent slot marked as used. Repeated reads from
     * that slot have no cache bookkeeping to do. */
    if (recent.page != page) {
        recent.bytes = Page(page);
        recent.page = page;
    }
    return recent.bytes;
}

ROM_HIT
uint8_t sr_platform_rom_read8(uint32_t offset)
{
    return ReadPage(offset / kPageSize)[offset % kPageSize];
}

#if SNESRECOMP_ROM_WORD_ACCESS
#if SNESDS_SPLIT_ROM_HITS
ROM_HIT
#endif
static __attribute__((noinline)) uint16_t ReadWordMiss(uint32_t offset)
{
    const uint32_t position = offset % kPageSize;
    const uint8_t *src = ReadPage(offset / kPageSize) + position;
    // Copy low first. The high read may evict its slot.
    const uint16_t low = src[0];
    const uint16_t high = position < kPageSize - 1u ? src[1] : sr_platform_rom_read8(offset + 1u);
    return low | (high << 8);
}

ROM_HIT
uint16_t sr_platform_rom_read16(uint32_t offset)
{
    const unsigned position = offset % kPageSize;
    if (offset / kPageSize != recent.page || position == kPageSize - 1u)
        return ReadWordMiss(offset);
    const uint8_t *p = recent.bytes + position;
    return (uint16_t)(p[0] | (p[1] << 8));
}
#endif

ROM_HIT
void sr_platform_rom_copy(uint32_t offset, void *dest, size_t size)
{
    uint8_t *out = dest;
    const uint32_t position = offset % kPageSize;
    /* HDMA usually copies two or four bytes. These spans need one page
     * lookup and can be copied with byte loads at any alignment. */
    if ((size == 2u || size == 4u) && position <= kPageSize - size) {
        const uint8_t *source = ReadPage(offset / kPageSize) + position;
        out[0] = source[0];
        out[1] = source[1];
        if (size == 4u) {
            out[2] = source[2];
            out[3] = source[3];
        }
        return;
    }
    while (size) {
        const size_t within = offset % kPageSize;
        const size_t available = kPageSize - within;
        const size_t chunk = size < available ? size : available;
        memcpy(out, ReadPage(offset / kPageSize) + within, chunk);
        out += chunk;
        offset += chunk;
        size -= chunk;
    }
}

#if SNESRECOMP_ROM_PEEK
/* Speculative reads must not load a page or change which slot will be
 * evicted next. The main thread owns the pager for both passes. */
bool sr_platform_rom_peek(uint32_t offset, void *dest, size_t size)
{
    const size_t rom_size = s.page_count * kPageSize;
    if (!s.file || offset > rom_size || size > rom_size - offset || (size && !dest))
        return false;
    if (!size) return true;

    size_t page = offset / kPageSize;
    const size_t last = (offset + size - 1u) / kPageSize;
    /* A missing final page must leave even the resident prefix untouched. */
    for (size_t i = page; i <= last; ++i)
        if (s.page_slots[i] == kUncached) return false;

    uint8_t *out = dest;
    size_t within = offset % kPageSize;
    while (size) {
        const size_t available = kPageSize - within;
        const size_t chunk = size < available ? size : available;
        memcpy(out, SlotBytes(s.page_slots[page]) + within, chunk);
        out += chunk;
        size -= chunk;
        ++page;
        within = 0;
    }
    return true;
}
#endif

bool sr_platform_rom_patch(uint32_t offset, const void *bytes, size_t size)
{
    const size_t rom_size = s.page_count * kPageSize;
    if (!s.file || offset > rom_size || size > rom_size - offset ||
        (size && !bytes) || size > SIZE_MAX / sizeof(RomPatch) - s.patch_count)
        return false;
    if (size == 0) return true;

    RomPatch *patches = realloc(s.patches, (s.patch_count + size) * sizeof(*patches));
    if (!patches) return false;
    s.patches = patches;
    const uint8_t *source = bytes;
    for (size_t i = 0; i < size; ++i) {
        const uint32_t position = offset + i;
        const uint8_t slot = s.page_slots[position / kPageSize];
        if (slot != kUncached)
            SlotBytes(slot)[position % kPageSize] = source[i];
        s.patches[s.patch_count++] = (RomPatch){position, source[i]};
    }
    g_snesds_rom_shadow_stats.patch_bytes = s.patch_count;
    return true;
}
#endif

void SnesDs_RomShadowFrameEnd(void)
{
    const uint32_t loads = g_snesds_rom_shadow_stats.loads;
    const uint32_t frame_loads = loads - s.last_frame_loads;
    if (frame_loads > g_snesds_rom_shadow_stats.worst_frame_loads)
        g_snesds_rom_shadow_stats.worst_frame_loads = frame_loads;
    s.last_frame_loads = loads;
}

void SnesDs_RomShadowBootEnd(void)
{
    g_snesds_rom_shadow_stats.boot_loads = g_snesds_rom_shadow_stats.loads;
    s.last_frame_loads = g_snesds_rom_shadow_stats.loads;
}
#endif
