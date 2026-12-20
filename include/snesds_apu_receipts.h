// Opt-in, bounded trace of scalar PORT messages. See diagnostics/APU_RECEIPTS.md.
#pragma once

#include "snesds_shared.h"

// Use the last page between the message ring and the ARM7's private data.
// Expanded builds can also put a 64 KiB benchmark image just after the ring.
#define SNESDS_RECEIPTS_OFFSET (SNESDS_ARM7_PRIVATE_OFFSET - 4096u)
_Static_assert(SNESDS_RECEIPTS_OFFSET >= SNESDS_BENCH_OFFSET, "receipt page overlaps ring");
#ifdef SNESDS_ARM7_BENCH
_Static_assert(SNESDS_RECEIPTS_OFFSET >= SNESDS_BENCH_OFFSET + 65536u, "receipt page overlaps ARAM benchmark");
#endif

enum {
    SNESDS_RECEIPTS_MAGIC = 0x31555041u, // APU1
    SNESDS_RECEIPTS_MAX = 63,            // PORT bits 10-15. Zero means untracked.
    SNESDS_RECEIPT_QUEUED = 1,
    SNESDS_RECEIPT_APPLIED = 2,
    SNESDS_RECEIPT_READ = 4,
    SNESDS_RECEIPT_MATCH = 8,
    SNESDS_RECEIPT_PROVEN = 16,
    SNESDS_RECEIPT_FORCED = 32,
    SNESDS_RECEIPT_REPLACED = 64,
    SNESDS_RECEIPT_CLEARED = 128,
    SNESDS_RECEIPT_COMPUTED = 256,
};

typedef struct {
    uint32_t ring_end, port_value, frame, tick, target_lo, target_hi, ordinal, reserved;
} SnesDsApuWrite;

typedef struct {
    uint32_t ring_end, port_value, queued_tick, applied_cycle;
    uint32_t read_tick, read_cycle, match_cycle, flags;
} SnesDsApuReceipt;

// One writer per 32-byte cache line. No slot reuse, even across APU resets.
typedef struct {
    uint32_t magic, count, dropped, mask, from, to, scalar, packets;
    SnesDsApuWrite writes[SNESDS_RECEIPTS_MAX];
    uint32_t ready, reserved[7];
    SnesDsApuReceipt replies[SNESDS_RECEIPTS_MAX];
} SnesDsApuReceipts;
_Static_assert(sizeof(SnesDsApuWrite) == 32 && sizeof(SnesDsApuReceipt) == 32 &&
               sizeof(SnesDsApuReceipts) == 4096, "unexpected receipt page layout");
