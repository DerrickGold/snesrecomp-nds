// ARM9 <-> ARM7 shared main RAM. See PORTING.md for both memory layouts.
// It sits in the DS's normal 0x02 window, below the ARM7 binary (0x02380000). In the 32 MB
// layout the ARM9 reaches that window at 0x0C000000 + offset.
//
// The ARM9 sends cycles, port writes and uploads in order. The ARM7 runs the SPC700
// and translates the S-DSP writes into sound. A game can either answer port reads
// with an ARM9 policy or synchronize with the ARM7 for live replies.
#ifndef SNESDS_SHARED_H
#define SNESDS_SHARED_H

#include <stdbool.h>
#include <stdint.h>

#ifndef SNESDS_STOCK_RAM
#define SNESDS_STOCK_RAM 1
#elif SNESDS_STOCK_RAM != 0 && SNESDS_STOCK_RAM != 1
#error SNESDS_STOCK_RAM must be 1 (retail) or 0 (expanded emulator)
#endif

#ifndef SNESDS_ARM7_PCM_BANK_D
#define SNESDS_ARM7_PCM_BANK_D 0
#endif
#if SNESDS_ARM7_PCM_BANK_D && (!SNESDS_STOCK_RAM || SNESDS_TOUCH_MENU || SNESDS_VIDEO_SW)
#error Bank D audio requires stock tiled video and exclusive sub engine ownership
#endif
#if SNESDS_VIDEO_SPLIT_LCD && !SNESDS_ARM7_PCM_BANK_D
#error Split LCD scanout needs bank C available for sub backgrounds
#endif

/* Reuse the end of the primary ROM cache for the two HBlank DMA tables.
 * Packed instruction images and native overlays already own that region. */
#ifndef SNESDS_STOCK_RASTER_RESERVE
#define SNESDS_STOCK_RASTER_RESERVE 0
#endif
#if SNESDS_STOCK_RASTER_RESERVE && (!SNESDS_STOCK_RAM || SNESDS_STOCK_PACKED_IR || \
    SNESDS_STOCK_RESIDENT_IR || SNESDS_STOCK_HYBRID_IR || SNESDS_STOCK_HYBRID_IR_VIDEO_STAGE || \
    SNESDS_STOCK_NATIVE_CODE_CACHE || SNESDS_VIDEO_DUAL_SCREEN)
#error The raster reservation requires the regular stock single-screen layout without code caches
#endif

/* snesds/tools/env.sh applies the same opt-in to ARM9 and ARM7. */
#ifndef SNESDS_BATCH_APU_POLLS
#define SNESDS_BATCH_APU_POLLS 0
#endif
/* Waits of the main processor on a sound port that the compiler has proved
 * (the pass `waits`) reach the ARM7 as its poll message, without the poll
 * helpers of SNESDS_BATCH_APU_POLLS. */
#ifndef SNESDS_APU_WAITS
#define SNESDS_APU_WAITS 0
#endif
#define SNESDS_APU_POLL_MESSAGE (SNESDS_BATCH_APU_POLLS || SNESDS_APU_WAITS)
#ifndef SNESDS_CHUNK_APU_TRANSFERS
#define SNESDS_CHUNK_APU_TRANSFERS 0
#endif

// The guest-clock stream is a paired firmware option. The ordinary
// stream, shared layout and upload handling remain available without it.
#ifndef SNESDS_APU_ORDERED
#define SNESDS_APU_ORDERED 0
#elif SNESDS_APU_ORDERED != 0 && SNESDS_APU_ORDERED != 1
#error SNESDS_APU_ORDERED must be 0 or 1
#endif

#define SNESDS_SHARED_MAGIC 0xA4D5A7E1u

#define SNESDS_RING_OFFSET 0x1000u
#define SNESDS_PACKET_REQUEST_OFFSET 0x100u
#define SNESDS_PACKET_REPLY_OFFSET 0x200u
#if SNESDS_STOCK_RAM
/* Reserve the upper end of the ARM9 region for audio, immediately below
 * the ARM7 image at 0x02380000. Keep ds_arm9_4mb.mem in sync.
 * The 256 KiB decoded-sample cache lives outside main RAM: the ARM9 maps VRAM
 * banks C and D to the ARM7 (0x06000000-0x0603FFFF), which the stock renderer
 * leaves unused. Main RAM keeps the pitch table, DSP events and echo lines. */
#define SNESDS_ARM7_PCM_VRAM 1
#define SNESDS_ARM7_PCM_VRAM_ADDR 0x06000000u
/* Free C for the sub engine without moving the ARM7 index, executable
 * upload window or sample base. Bank D replaces C in ARM7 slot zero. */
#if SNESDS_ARM7_PCM_BANK_D && (SNESDS_M7_CAPTURE || SNESDS_3D_TEXTURES || SNESDS_VIDEO_DUAL_SCREEN)
#error ARM7 bank D must be exclusively owned by the sample cache
#endif
/* A port that gives the 3D engine a texture bank (SNESDS_3D_TEXTURES) and
 * the diagnostic Mode 7 capture (SNESDS_M7_CAPTURE) take bank D back: the
 * cache then has bank C only. build_arm7.sh forwards both switches, so the
 * two processors agree. */
#if SNESDS_M7_CAPTURE || SNESDS_3D_TEXTURES || SNESDS_ARM7_PCM_BANK_D
#define SNESDS_ARM7_PCM_VRAM_SIZE 0x20000u
#else
#define SNESDS_ARM7_PCM_VRAM_SIZE 0x40000u
#endif
#if SNESDS_STOCK_PACKED_IR
/* 64 KiB audio ring. Keep the DSP-private region at its original address. */
#define SNESDS_SHARED_ARM7 0x0234E000u
#define SNESDS_RING_WORDS (16u * 1024u)
#define SNESDS_ARM7_PRIVATE_OFFSET 0x12000u
#else
#define SNESDS_SHARED_ARM7 0x0233E000u
#define SNESDS_RING_WORDS (32u * 1024u)
#define SNESDS_ARM7_PRIVATE_OFFSET 0x22000u
#endif
#define SNESDS_SHARED_ARM9 SNESDS_SHARED_ARM7
/* The 256 KiB of main RAM the sample cache used to take, directly below the
 * audio area, can hold a second run of ROM cache pages. Reduce that cache to
 * give its space back to the ARM9 heap. */
#ifndef SNESDS_STOCK_ROM_CACHE2_SIZE
#define SNESDS_STOCK_ROM_CACHE2_SIZE (256u * 1024u)
#endif
#define SNESDS_STOCK_ROM_CACHE2_ADDR (SNESDS_SHARED_ARM7 - SNESDS_STOCK_ROM_CACHE2_SIZE)
#define SNESDS_STOCK_HEAP_END SNESDS_STOCK_ROM_CACHE2_ADDR
/* The stock ARM7 image is limited to its first 64 KiB. The following
 * 64 KiB hold the ARM9's two tilemap staging buffers. Then comes the
 * 256 KiB ROM and code reservation below the retail transfer region. */
#define SNESDS_STOCK_VIDEO_STAGE_ADDR 0x02390000u
#define SNESDS_STOCK_VIDEO_STAGE_SIZE (64u * 1024u)
#define SNESDS_STOCK_ROM_CACHE_ADDR 0x023A0000u
/* The last 16 KiB remains available to libnds and the retail transfer area. */
#if SNESDS_STOCK_PACKED_IR
#if SNESDS_STOCK_NATIVE_CODE_CACHE
#error Packed IR and native code paging use the same reserved memory
#endif
#if SNESDS_STOCK_RESIDENT_IR
/* Give the immutable image whole ROM-cache pages, with the remaining
 * reservation available for ROM reads. Older packagers reserve 176 KiB. */
#ifndef SNESDS_STOCK_RESIDENT_IR_BYTES
#define SNESDS_STOCK_RESIDENT_IR_BYTES (176u * 1024u)
#endif
#if !SNESDS_STOCK_RESIDENT_IR_BYTES || SNESDS_STOCK_RESIDENT_IR_BYTES > (312u * 1024u)
#error The stock resident instruction image must leave room for at least one ROM page
#endif
#define SNESDS_STOCK_IR_CACHE_SIZE ((SNESDS_STOCK_RESIDENT_IR_BYTES + 8191u) & ~8191u)
#define SNESDS_STOCK_ROM_CACHE_SIZE (320u * 1024u - SNESDS_STOCK_IR_CACHE_SIZE)
#define SNESDS_STOCK_IR_CACHE_ADDR (SNESDS_STOCK_ROM_CACHE_ADDR + SNESDS_STOCK_ROM_CACHE_SIZE)
#elif SNESDS_STOCK_HYBRID_IR
#ifndef SNESDS_STOCK_HYBRID_IR_CACHE_BYTES
#define SNESDS_STOCK_HYBRID_IR_CACHE_BYTES (96u * 1024u)
#endif
#define SNESDS_STOCK_IR_CACHE_SIZE SNESDS_STOCK_HYBRID_IR_CACHE_BYTES
#if SNESDS_STOCK_HYBRID_IR_VIDEO_STAGE
#define SNESDS_STOCK_HYBRID_IR_VIDEO_BYTES (64u * 1024u)
#else
#define SNESDS_STOCK_HYBRID_IR_VIDEO_BYTES 0u
#endif
#if SNESDS_STOCK_IR_CACHE_SIZE < 4096u || SNESDS_STOCK_IR_CACHE_SIZE % 4096u != 0 || \
    SNESDS_STOCK_IR_CACHE_SIZE + SNESDS_STOCK_HYBRID_IR_VIDEO_BYTES > (316u * 1024u)
#error The hybrid IR cache must use whole 4 KiB pages and leave at least one ROM page
#endif
#define SNESDS_STOCK_ROM_CACHE_SIZE (320u * 1024u - SNESDS_STOCK_IR_CACHE_SIZE - SNESDS_STOCK_HYBRID_IR_VIDEO_BYTES)
#define SNESDS_STOCK_HYBRID_IR_VIDEO_ADDR (SNESDS_STOCK_ROM_CACHE_ADDR + SNESDS_STOCK_ROM_CACHE_SIZE)
#define SNESDS_STOCK_IR_CACHE_ADDR (SNESDS_STOCK_HYBRID_IR_VIDEO_ADDR + SNESDS_STOCK_HYBRID_IR_VIDEO_BYTES)
#else
#define SNESDS_STOCK_ROM_CACHE_SIZE (192u * 1024u)
#define SNESDS_STOCK_IR_CACHE_ADDR 0x023D0000u
#define SNESDS_STOCK_IR_CACHE_SIZE (128u * 1024u)
#endif
#define SNESDS_STOCK_GAME_STACK_ADDR 0x023F0000u
#define SNESDS_STOCK_GAME_STACK_SIZE (48u * 1024u)
#else
#define SNESDS_STOCK_GAME_STACK_ADDR 0x023E0000u
#define SNESDS_STOCK_GAME_STACK_SIZE (112u * 1024u)
#if SNESDS_STOCK_NATIVE_CODE_CACHE
#ifndef SNESDS_STOCK_NATIVE_CODE_SLOTS
#define SNESDS_STOCK_NATIVE_CODE_SLOTS 2
#endif
#if SNESDS_STOCK_NATIVE_CODE_SLOTS == 2
#define SNESDS_STOCK_ROM_CACHE_SIZE (192u * 1024u)
#elif SNESDS_STOCK_NATIVE_CODE_SLOTS == 3
#define SNESDS_STOCK_ROM_CACHE_SIZE (176u * 1024u)
#elif SNESDS_STOCK_NATIVE_CODE_SLOTS == 6
#define SNESDS_STOCK_ROM_CACHE_SIZE (96u * 1024u)
#else
#error Stock native code paging supports two, three, or six slots
#endif
#define SNESDS_STOCK_CODE_CACHE_ADDR (SNESDS_STOCK_ROM_CACHE_ADDR + SNESDS_STOCK_ROM_CACHE_SIZE)
#define SNESDS_STOCK_CODE_CACHE_SIZE (256u * 1024u - SNESDS_STOCK_ROM_CACHE_SIZE)
#elif SNESDS_STOCK_RASTER_RESERVE
#define SNESDS_STOCK_RASTER_SIZE (104u * 1024u)
#define SNESDS_STOCK_ROM_CACHE_SIZE (256u * 1024u - SNESDS_STOCK_RASTER_SIZE)
#define SNESDS_STOCK_RASTER_ADDR (SNESDS_STOCK_ROM_CACHE_ADDR + SNESDS_STOCK_ROM_CACHE_SIZE)
#else
#define SNESDS_STOCK_ROM_CACHE_SIZE (256u * 1024u)
#endif
#endif
#if defined(SNESDS_ARM7_PROFILE) || defined(SNESDS_ARM7_DSPLOG) || defined(SNESDS_ARM7_BENCH) || defined(SNESDS_ARM7_ARAMDUMP)
#error ARM7 diagnostics need the larger RAM layout
#endif
#else
#define SNESDS_ARM7_PCM_VRAM 0
#define SNESDS_SHARED_ARM7 0x02200000u
#define SNESDS_SHARED_ARM9 0x0C200000u
#define SNESDS_RING_WORDS (128u * 1024u)  // 512 KB
#define SNESDS_ARM7_PRIVATE_OFFSET 0xA0000u
#endif
#define SNESDS_BENCH_OFFSET (SNESDS_RING_OFFSET + SNESDS_RING_WORDS * 4u)
#define SNESDS_DSPLOG_OFFSET 0x100000u    // test builds: ARM7 S-DSP write log
#define SNESDS_DSPLOG_MAX (32u * 1024u)   // entries of 2 words (256 KB)
#define SNESDS_PROF7_OFFSET 0x140000u     // (below the ARM7 binary at 0x02380000) test builds: ARM7 PC samples, u32 per 4-byte bucket
#define SNESDS_PROF7_BASE 0x037F8000u     // from the start of ARM7 IWRAM
#define SNESDS_PROF7_BUCKETS (96u * 1024u / 4u)
#if SNESDS_ARM7_PCM_VRAM
#define SNESDS_ARM7_PRIVATE_SIZE 0x20000u    // ARM7: pitch table, S-DSP events and echo
#else
#define SNESDS_ARM7_PRIVATE_SIZE 0x60000u    // ARM7: pitch table, S-DSP events, PCM and echo
#endif

// Ring messages (32-bit words; the top 4 bits are the kind).
enum {
#if SNESDS_APU_ORDERED
    SNESDS_MSG_RUN_AT = 11, // low 28 bits count SPC cycles with data-access timing
    SNESDS_MSG_LATCH = 10,  // ordered input at the current SPC cycle, bits 8-9 port and 0-7 value
#endif
    SNESDS_MSG_RUN = 1,     // low 28 bits: APU cycles to run
    SNESDS_MSG_PORT = 2,    // bits 16-23 write number (0 none), 8-9 port, 0-7 value; then
                            // target sample (lo, hi)
    SNESDS_MSG_RESET = 3,   // apu_reset
    SNESDS_MSG_DATA = 4,    // low 16 bits: ARAM address, bit 16: samples changed now (no
                          // upload follows); then length; then the bytes, padded
    SNESDS_MSG_UPLOAD = 5,  // bits 0-1 control flags (SET_PC, RUN_UNTIL_PC), bits 8-15 stop
                          // PC count; then entry PC | requested PC << 16, max cycles, stop PCs
    SNESDS_MSG_PCSWAP = 6,  // runner compare_exchange_spc_pc, held until it matches: bits 0-7
                          // ARAM byte count; then low | high << 16, replacement | ARAM
                          // address << 16, the bytes (padded)
    SNESDS_MSG_OBSERVE = 7, // low 4 bits: output latches read by the CPU
    SNESDS_MSG_PACKETS = 9, // request and reply are in the shared header
    SNESDS_MSG_POLL = 8,    // token in bits 0–15, port in 16–17, word flag in 18, stop on change in 19, then cycle bitmap
};

// The ARM9 writes only the first cache line and the ARM7 only the others, so the ARM9 can
// flush its line and invalidate the ARM7's without ever writing back stale data.
typedef struct SnesDsShared {
    // ARM9 -> ARM7 (one 32-byte cache line).
    volatile uint32_t magic;       // set by the ARM9 once the header is initialised
    volatile uint32_t ring_write;  // words
    volatile uint32_t bench_flag;  // test builds: 1 = an ARAM image is at SNESDS_BENCH_OFFSET
    volatile uint32_t spc_live_ports;  // request synchronous port transport
    volatile uint32_t volume_cut;  // what the DS master volume is below its full 127
    uint32_t pad9[3];
    // ARM7 -> ARM9.
    volatile uint32_t ring_read;   // words
    volatile uint32_t arm7_ready;
    volatile uint32_t spc_cycles_lo, spc_cycles_hi;
    volatile uint32_t busy_ticks;  // ARM7 ticks (33.5 MHz / 64) spent replaying
    volatile uint32_t dsplog_len;
    volatile uint32_t bench_done, bench_ticks, bench_cycles;
    volatile uint32_t idle_skips;  // test builds (SNESDS_ARM7_PROFILE)
    volatile uint32_t dsp_ticks;   // ARM7 ticks spent in the 1 kHz S-DSP tick IRQ
    volatile uint32_t spc_ports;   // packed output latches after ring replay
    volatile uint32_t spc_ack_mask; // observed transactions ready to overwrite
    volatile uint32_t spc_poll_count; // reads performed by the last POLL command
    volatile uint32_t spc_proof;   // per port: number of the write its output latch echoes
#if SNESDS_HW_TRACE
    volatile uint32_t dsp_underruns;  // entries into the DSP starvation state
#endif
#if SNESDS_DSP_MIX_GUARD
    // One snapshot per input IRQ. Low to high bytes: master gain, audible
    // channels, peak channel gain and unexpected master gain restorations.
    volatile uint32_t mixer_status;
#endif
#if SNESDS_ARM7_PCM_STATS
    // Measurement builds: the decoded-sample cache and the S-DSP tick.
    // Counts are cumulative from power-on; ticks are ARM7 timer ticks
    // (33.5 MHz / 64). Read them with the runner's --dump.
    volatile uint32_t pcm_decodes;         // cache misses: samples decoded
    volatile uint32_t pcm_blocks;          // BRR blocks decoded (16 samples each)
    volatile uint32_t pcm_flush_upload;    // whole-cache flushes after a sound upload
    volatile uint32_t pcm_flush_index;     // flushes because the 64-entry index was full
    volatile uint32_t pcm_flush_space;     // flushes because the decoded samples were full
    volatile uint32_t pcm_failed;          // samples that did not fit at all (voice silent)
    volatile uint32_t pcm_peak_bytes;      // highest decoded-sample end, from the cache start
    volatile uint32_t pcm_capacity_bytes;  // the cache's sample area
    volatile uint32_t pcm_decode_ticks;    // time spent decoding
    volatile uint32_t pcm_decode_peak;     // longest single decode
    volatile uint32_t dsp_tick_peak;       // longest S-DSP tick (IRQ)
    volatile uint32_t dsp_starved;         // entries into the starved (muted) state
    volatile uint32_t load_peak_permille;  // highest ARM7 load (SPC + DSP, as the stats
                                           // panel) over 1024 S-DSP ticks, about a second
#endif
#if SNESDS_APU_ORDERED
    volatile uint32_t ordered_fault; // first unsupported DSP read + 1, until reset
    volatile uint32_t ordered_next; // first possible SPC issue in slots, zero declines
#endif
} SnesDsShared;

#if SNESDS_APU_ORDERED
// ARM9 requests this version in pad9[0]. ARM7 echoes it in arm7_ready
// only if it recognizes the protocol and the reply layout. Older ARM7s
// always reply 1. No new command may be sent before a successful probe.
#define SNESDS_ORDERED_ABI (0x53500100u | (unsigned)sizeof(SnesDsShared))
#endif

#if SNESDS_DSP_MIX_GUARD
enum { kSnesDsMixerGain = 127 };

// The input IRQ may fire before ARM9 has set up the shared audio header.
static inline bool SnesDs_ReadMixerGain(const SnesDsShared *sh, uint8_t *gain)
{
    if (sh->magic != SNESDS_SHARED_MAGIC) return false;
    const unsigned cut = sh->volume_cut;
    *gain = cut < kSnesDsMixerGain ? (uint8_t)(kSnesDsMixerGain - cut) : 0;
    return true;
}
#endif

#endif
