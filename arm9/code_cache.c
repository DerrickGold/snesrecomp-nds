#include "snesds_code_cache.h"
#include "hw_trace.h"

// tools/snesds reads both from the linked program (cmd/snesds/codeslots.go).
_Static_assert(sizeof(void *) != 4 || // a host test
               (sizeof(SnesDsCodeCache) == 40 && offsetof(SnesDsCodeCache, slots) == 0 && offsetof(SnesDsCodeCache, count) == 4 &&
                sizeof(SnesDsCodeSlot) == 32 && offsetof(SnesDsCodeSlot, overlay.base) == 0 && offsetof(SnesDsCodeSlot, overlay.capacity) == 4 &&
                offsetof(SnesDsCodeSlot, overlay.loaded_size) == 8 && offsetof(SnesDsCodeSlot, overlay.pins) == 12),
               "cmd/snesds/codeslots.go has another layout");

bool SnesDs_CodeAcquire(SnesDsCodeCache *cache, unsigned page,
                        size_t entry_offset, SnesDsCodeLease *lease)
{
    *lease = (SnesDsCodeLease){0};
    SnesDsCodeSlot *candidate = NULL;
    unsigned candidate_index = 0;
    for (unsigned i = 0; i < cache->count; ++i) {
        SnesDsCodeSlot *slot = &cache->slots[i];
        if (slot->overlay.loaded_size && slot->page == page) {
            candidate = slot;
            ++cache->hits;
            break;
        }
        if (slot->overlay.pins || (candidate &&
            (slot->overlay.loaded_size &&
             (!candidate->overlay.loaded_size || slot->last_used >= candidate->last_used))))
            continue;
        candidate = slot;
        candidate_index = i;
    }

    if (!candidate) {
        ++cache->busy;
        return false;
    }
    if (!candidate->overlay.loaded_size || candidate->page != page) {
        const bool evicts = candidate->overlay.loaded_size != 0;
#if SNESDS_HW_TRACE
        const uint32_t start = SnesDs_Clock();
#endif
        if (!SnesDs_OverlayLoadPage(&candidate->overlay, page, candidate_index)) {
            ++cache->errors;
            return false;
        }
        ++cache->loads;
#if SNESDS_HW_TRACE
        ++g_snesds_trace_overlay_loads;
        g_snesds_trace_overlay_ticks += SnesDs_Clock() - start;
#endif
        if (evicts)
            ++cache->evictions;
        candidate->page = page;
    }

    void *entry = SnesDs_OverlayPin(&candidate->overlay, entry_offset);
    if (!entry) {
        ++cache->errors;
        return false;
    }
    candidate->last_used = ++cache->clock;
    lease->entry = entry;
    lease->overlay = &candidate->overlay;
    return true;
}

void SnesDs_CodeRelease(SnesDsCodeLease *lease)
{
    SnesDs_OverlayUnpin(lease->overlay);
    *lease = (SnesDsCodeLease){0};
}
