// Experimental: a cartridge with a second 65C816 (SA-1) on the expanded 32 MiB layout.
// A smoke build for measuring what the two processors cost on an ARM9. See arm9/sa1/README.md.
#ifndef SNESDS_SA1_H
#define SNESDS_SA1_H
#include <stdbool.h>
#include <stdint.h>
#if SNESDS_SA1_PAGED_ROM
#include <stdio.h>
#endif
#if SNESDS_SA1_SOUND_BACKEND && !SNESDS_APU_ORDERED
#error "Ordered operation requires paired ARM7 and ARM9 firmware"
#endif
#include "snesrecomp/game/step816.h"

#ifdef __cplusplus
extern "C" {
#endif

struct GuestApi;

// What a port supplies. Nothing here is copied: all of it stays where the port put it.
typedef struct SnesDsSA1Game {
    const char *title;
    const uint8_t *rom;                 // the whole image
    uint32_t rom_bytes, bw_bytes;
    const Sr816Program *program[2];     // tables of the stepper: console, cartridge
    uint32_t reset;                     // where the console begins
    const struct GuestApi *compiled[2]; // the compiled program of each processor, or NULL
    unsigned (*pad)(unsigned frame, unsigned route); // recorded input, bits B Y Select Start Up Down Left Right A X L R
#if SNESDS_SA1_PAGED_ROM
    // Leave rom NULL. Supply a fresh read-only stream and the expected size
    // and SHA-256 of the headerless image used to compile the programs.
    // SA1Start consumes the stream even on failure. One boot per process.
    FILE *rom_file;
    const char *rom_sha256;
#endif
} SnesDsSA1Game;

// How the two processors are run. All off: the scalar stepper orders every byte of both.
enum {
    SNESDS_SA1_PARK = 1,     // a processor in a proved wait runs no code
    SNESDS_SA1_COMPILED = 2, // compiled programs with a clock of their own (needs game->compiled)
    SNESDS_SA1_WINDOW = 4,   // order only what the other processor can observe
    SNESDS_SA1_KEEP = 8,     // waits stay parked over the return of the scheduler
    SNESDS_SA1_OBSERVE = 16, // digest of every access with its clock (slow, for comparison only)
    SNESDS_SA1_STRICT = 32,  // no decoding of ROM that the tables of the stepper lack
    SNESDS_SA1_REFRESH = 64, // the scheduler stalls the console for its memory refresh by itself (compiled programs only)
};

typedef struct SnesDsSA1Options {
    uint32_t mode;
    uint32_t slice; // most clocks in one call of the scheduler
    uint32_t route; // passed to game->pad
} SnesDsSA1Options;

// One line of the comparison with another machine, taken at the start of each vertical blank.
typedef struct SnesDsSA1Digest {
    uint64_t iram, bwram, wram;
    uint64_t clock, instructions[2], transferred[2], conflicts, dma_bytes, hd_bytes;
    uint32_t frame, pc[2];
    uint32_t picture, lit; // of the 256 by 224 picture
} SnesDsSA1Digest;

// Clocks of the platform spent outside the two processors, if it supplies SNESDS_SA1_NOW.
enum { SNESDS_SA1_T_PICTURE, SNESDS_SA1_T_SOUND, SNESDS_SA1_T_COUNT };
extern uint32_t g_snesds_sa1_ticks[SNESDS_SA1_T_COUNT];

typedef struct SnesDsSA1Counters {
    uint64_t skipped_instructions[2], skipped_bytes[2], parks[2];
    uint64_t compiled[2], alone[2], templates[2], starts[2];
    uint64_t windows, bursts, burst_bytes, burst_instructions, jumps;
    uint64_t events; // digest of the accesses with SNESDS_SA1_OBSERVE
    uint32_t stack_used[2]; // high-water bytes per owner, or the shared maximum in both fields with pooled stacks
    uint32_t stop, fault_owner, fault_pc, fault_status, fault_address;
    uint32_t reserved;
    // With a clock per block: blocks taken at once, variants worked out, blocks that did not fit.
    uint64_t blocks[2], variants[2], refused[2];
} SnesDsSA1Counters;

bool SnesDs_SA1Start(const SnesDsSA1Game *, const SnesDsSA1Options *);
// Runs to the start of the next vertical blank. False: a processor stopped, see the counters.
bool SnesDs_SA1Frame(void);
unsigned SnesDs_SA1Frames(void);
const uint32_t *SnesDs_SA1Picture(void); // 224 rows of 256, 0x00RRGGBB
const uint8_t *SnesDs_SA1WorkRam(void);  // 128 KiB
// Both settle the processors first, which costs a parked one its place.
void SnesDs_SA1Digest(SnesDsSA1Digest *);
void SnesDs_SA1Count(SnesDsSA1Counters *);

#ifdef __cplusplus
}
#endif
#endif
