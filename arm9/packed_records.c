#if SNESDS_STOCK_PACKED_IR

#include "snesds_records.h"

#include <stdlib.h>

static void ReadRecords(SnesDsRecords *cache, void *dest, unsigned offset, unsigned size)
{
    if (fseek(cache->file, offset, SEEK_SET) != 0 || fread(dest, 1, size, cache->file) != size) {
        fprintf(stderr, "Could not read packed IR at %u\n", offset);
        abort();
    }
    if (cache->loads) ++*cache->loads;
}

bool SnesDs_PrepareRecords(SnesDsRecords *cache)
{
    if (cache->file) return true;
    cache->file = fopen(cache->path, "rb");
    if (!cache->file || setvbuf(cache->file, NULL, _IONBF, 0) != 0 ||
        fseek(cache->file, 0, SEEK_END) != 0 || ftell(cache->file) != cache->file_bytes) {
        if (cache->file) fclose(cache->file);
        cache->file = NULL;
        return false;
    }
    if (cache->hot_bytes)
        ReadRecords(cache, cache->data, 0, cache->hot_bytes);
    return true;
}

void SnesDs_RunRecord(SnesDsRecords *cache, CpuState *cpu, uint32 descriptor,
                     void (*execute)(CpuState *, const uint8 *))
{
    const unsigned offset = descriptor & 0xfffffu;
    const unsigned bytes = descriptor >> 20;
    if (bytes == 0 || offset >= cache->file_bytes ||
        bytes > cache->file_bytes - offset ||
        bytes > SNESDS_RECORD_PAGE_BYTES - offset % SNESDS_RECORD_PAGE_BYTES) {
        fprintf(stderr, "Invalid packed instruction record for %s\n", cache->path);
        abort();
    }
    if (!cache->file && !SnesDs_PrepareRecords(cache)) {
        fprintf(stderr, "Could not open %s\n", cache->path);
        abort();
    }
    if (offset < cache->hot_bytes) {
        execute(cpu, cache->data + offset);
        return;
    }

    const unsigned page = 1 + offset / SNESDS_RECORD_PAGE_BYTES;
    const unsigned within = offset % SNESDS_RECORD_PAGE_BYTES;
#if SNESDS_STOCK_HYBRID_IR
    if ((cache->file_bytes - cache->hot_bytes) / SNESDS_RECORD_PAGE_BYTES <= cache->slot_count) {
        // When every page has room, give it a stable location without
        // touching the replacement state on each instruction run.
        if (!cache->page_slot[page]) {
            ReadRecords(cache, cache->data + offset - within,
                        offset - within, SNESDS_RECORD_PAGE_BYTES);
            cache->page_slot[page] = 1;
        }
        execute(cpu, cache->data + offset);
        return;
    }
#endif
    unsigned slot = cache->page_slot[page];
    if (slot) {
        --slot;
    } else {
        slot = cache->slot_count;
        for (unsigned i = 0; i < cache->slot_count; ++i)
            if (!cache->slots[i].users && (slot == cache->slot_count || cache->slots[i].last < cache->slots[slot].last))
                slot = i;
        if (slot == cache->slot_count) {
            /* Nested bus callbacks can keep every page in use. Give this
             * execution its own bytes without invalidating an outer cursor. */
            uint8_t record[bytes];
            ReadRecords(cache, record, offset, bytes);
            execute(cpu, record);
            return;
        }
        uint8_t *dest = cache->data + cache->hot_bytes + slot * SNESDS_RECORD_PAGE_BYTES;
        ReadRecords(cache, dest, offset - within, SNESDS_RECORD_PAGE_BYTES);
        cache->page_slot[cache->slots[slot].page] = 0;
        cache->slots[slot].page = page;
        cache->page_slot[page] = slot + 1;
    }

    cache->slots[slot].last = ++cache->clock;
    ++cache->slots[slot].users;
    execute(cpu, cache->data + cache->hot_bytes + slot * SNESDS_RECORD_PAGE_BYTES + within);
    --cache->slots[slot].users;
}

#endif
