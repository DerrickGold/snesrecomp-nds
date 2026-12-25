#ifndef SNESDS_RUNTIME_CONFIG_H
#define SNESDS_RUNTIME_CONFIG_H

/* The ARM9 linker maps these sections to tightly coupled data memory. */
#define SNESRECOMP_HOT_BSS __attribute__((section(".sbss")))
#define SNESRECOMP_HOT_DATA __attribute__((section(".dtcm")))

/* snesds fit can write a header that takes functions out of ITCM, where others
 * are worth more. It defines SNESDS_COLD_name as "~," for each of them, which
 * moves the attribute out of the place that SNESDS_PLACE picks. */
#ifdef SNESDS_FIT_HEADER
#include SNESDS_FIT_HEADER
#endif
#define SNESDS_SECOND(first, second, ...) second
#define SNESDS_PICK(...) SNESDS_SECOND(__VA_ARGS__)
#define SNESDS_PLACE(name) SNESDS_PICK(SNESDS_COLD_##name, __attribute__((section(".itcm." #name))), )
/* The other way around for bodies of guest routines: they are in main memory
 * unless fit has room and defines SNESDS_WARM_name with the attribute. */
#ifdef SNESDS_FIT_HEADER
#define SR_PROMOTED_CODE(name) SNESDS_PICK(SNESDS_WARM_##name, , )
#endif

/* tools/cold_runtime.mk compiles the runtime units that this platform rarely
 * enters for size and sets SNESDS_COLD_UNIT. The functions in them that a
 * frame does run stay ARM code compiled for speed. */
#if SNESDS_COLD_UNIT && !defined(SNESRECOMP_HOT_OPTIMIZE)
#define SNESRECOMP_HOT_OPTIMIZE __attribute__((target("arm"), optimize("O2")))
#endif

/* Source attributes keep the selected functions in ITCM through LTO. */
#if SNESDS_LTO_ITCM
#define SNESRECOMP_HOT_CODE(name) SNESDS_PLACE(name)
#endif

// Optional placement for ports with space beyond the common ITCM list.
// The first 256 packed handlers use a 1 KiB jump table in DTCM.
#if SNESDS_FAST_RESIDENT
#define SNESRECOMP_HOT_DISPATCH_BSS SNESRECOMP_HOT_BSS
#define SNESRECOMP_HOT_DISPATCH_DATA SNESRECOMP_HOT_DATA
#define SNESRECOMP_ROM_WORD_ACCESS 1
/* The ARM7 runs the sound processor. The copy in the ARM9 runtime never
 * steps opcodes here, so it needs no table of their access cycles. */
#define SNESRECOMP_APU_ACCESS_CYCLES 0
#define SNESRECOMP_HDMA_REPEAT_FAST 1
#define SNESRECOMP_COMPACT_DISPATCH_ATTRIBUTES __attribute__((section(".dtcm.dispatch")))
#define SNESRECOMP_HOT_DISPATCH(name) SNESRECOMP_HOT_CODE(name)
#endif

/* The secondary dispatch probe and DSP input share the extra ITCM budget. */
#if SNESDS_ITCM_TRANSFERS
#define SNESRECOMP_HOT_TRANSFER(name) SNESRECOMP_HOT_DISPATCH(name)
#endif

/* A split executor can use ITCM for its primary handlers and helpers.
 * Keep occasional video functions in main RAM and let the caller choose
 * a handler count that fits alongside the remaining runtime. A fit header
 * from execution profiles can still move them in one by one. */
#if SNESDS_ITCM_EXECUTOR
#define SNESRECOMP_HOT_VIDEO(name) SNESDS_PICK(SNESDS_WARM_##name, , )
#define SNESRECOMP_HOT_VIDEO_DISPATCH(name) SNESDS_PICK(SNESDS_WARM_##name, , )
#define SNESRECOMP_HOT_PACKED_HELPER(name) SNESRECOMP_HOT_CODE(name)
#define SNESRECOMP_COMPACT_RUN_ATTRIBUTES __attribute__((target("arm"), optimize("O2"))) SNESDS_PLACE(sr_compact_run)
#define SNESRECOMP_COMPACT_COLD_ATTRIBUTES __attribute__((target("thumb"), optimize("Os")))
/* Only emitted for an explicit split of the secondary pointer table. */
#define SNESRECOMP_COMPACT_LOW_TABLE_ATTRIBUTES __attribute__((section(".dtcm.secondary")))
#define SNESRECOMP_COMPACT_HIGH_TABLE_ATTRIBUTES __attribute__((section(".itcm.secondary")))
#elif SNESDS_ARM_COMPACT_RUN
#define SNESRECOMP_COMPACT_RUN_ATTRIBUTES __attribute__((target("arm"), optimize("O2")))
#endif

#define SNESRECOMP_MINIMAL_ENTRY_DIAGNOSTICS 1
#define SNESRECOMP_MINIMAL_ACTIVATION_STACK 1
#define SNESRECOMP_COUNT_WATCHDOG_HEADERS 0
#ifndef SNESRECOMP_BLOCK_TRACE_MODE
#define SNESRECOMP_BLOCK_TRACE_MODE SNESRECOMP_BLOCK_TRACE_RING
#endif
#define SNESRECOMP_BLOCK_TRACE_CAPACITY 64
#ifndef SNESRECOMP_DISPATCH_CACHE
#define SNESRECOMP_DISPATCH_CACHE 256
#endif
/* Bank-zero bus entry points for every access the compiler can see is in bank
 * zero: faster and smaller at once (runtime_config.h). A port raises this to 2
 * for its runtime and shared compact objects, or sets 0 to compare. */
#ifndef SNESRECOMP_FAST_BUS
#define SNESRECOMP_FAST_BUS 1
#endif
#define SNESRECOMP_EDGE_DIGEST_BUFFER_BYTES 256
#define SNESRECOMP_EXTERNAL_SPC_PC_HISTOGRAM 1

/* ARM7 owns SPC timing and audio. Games can opt into remote poll helpers
 * for eligible generated loops with SNESDS_SPC_BATCHING in tools/env.sh. */
#define SNESRECOMP_BATCH_APU_POLLS 0
#ifndef SNESRECOMP_REMOTE_APU_POLLS
#define SNESRECOMP_REMOTE_APU_POLLS 0
#endif
/* Adjacent RUN messages already merge in the ARM9 staging buffer. The
 * consumer cannot see the intermediate frame-end lock boundaries. */
#ifndef SNESRECOMP_COALESCE_EXTERNAL_APU
#define SNESRECOMP_COALESCE_EXTERNAL_APU 1
#endif
#define SNESRECOMP_LOCAL_DSP 0

/* The resident split executor can trade repeated inline bus checks for
 * shared helpers. Keep the choice independent of the guest and script mode.
 * Layouts without the transfer budget retain their existing placement. */
#if SNESDS_ITCM_EXECUTOR && SNESDS_ITCM_TRANSFERS && SNESDS_LTO_ITCM && SNESDS_FAST_RESIDENT
#ifndef SNESRECOMP_SHARED_BUS
#define SNESRECOMP_SHARED_BUS 1
#endif
#endif

/* Speculative ROM reads may inspect resident pages without changing LRU. */
#if SNESRECOMP_ROM_PAGING
#ifndef SNESRECOMP_ROM_PEEK
#define SNESRECOMP_ROM_PEEK 1
#endif
#endif

#include "snesrecomp/runtime_config.h"

/* What this layer saves by relying on the runtime needs a runtime that
 * declares it. Ports can pin an older one, which would ignore the settings. */
#if defined(SNESRECOMP_LOCAL_APU) && !SNESRECOMP_LOCAL_APU && !defined(SNESRECOMP_HAS_LOCAL_APU)
#error "SNESDS_SOUND_CPU=arm7 needs a snesrecomp-go runtime with SNESRECOMP_HAS_LOCAL_APU. This one still allocates the sound processor. Update it or use SNESDS_SOUND_CPU=any"
#endif
#if SNESDS_COLD_UNIT && !defined(SNESRECOMP_HAS_HOT_OPTIMIZE)
#error "tools/cold_runtime.mk needs a snesrecomp-go runtime with SNESRECOMP_HAS_HOT_OPTIMIZE. This one would run register writes and DMA as Thumb. Update it or set SNESDS_COLD_RUNTIME=0"
#endif

/* With a plan from snesds fit the chip's code is in ITCM in every layout. */
#if defined(SNESDS_FIT_HEADER) && SNESDS_LTO_ITCM && defined(SNESRECOMP_HAS_SHARED_BUS)
#ifndef SNESRECOMP_HOT_DSP1_MATH
#define SNESRECOMP_HOT_DSP1_MATH(name) SNESDS_PLACE(name)
#endif
#endif

/* Older generators do not release the required ITCM. Limit allocation to
 * paired compiler/runtime builds that implement shared accessors. */
#if defined(SNESRECOMP_HAS_SHARED_BUS) && SNESRECOMP_SHARED_BUS && SNESDS_ITCM_EXECUTOR && SNESDS_ITCM_TRANSFERS && SNESDS_LTO_ITCM && SNESDS_FAST_RESIDENT
#ifndef SNESRECOMP_HOT_DSP1_MATH
#define SNESRECOMP_HOT_DSP1_MATH(name) SNESRECOMP_HOT_TRANSFER(name)
#endif
#ifndef SNESRECOMP_DSP1_FAST_STORAGE
#define SNESRECOMP_DSP1_FAST_STORAGE __attribute__((section(".itcm.dsp1_state")))
#endif
#endif

#endif
