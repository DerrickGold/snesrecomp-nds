#pragma once
// Nintendo DS host interface for games built with snesrecomp-go.
// A game hands SnesDs_Run one descriptor; everything game-specific comes through it.
// This header and the rest of snesds/ name no game.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "snesrecomp/game.h"  // RtlGameModule

#if SNESRECOMP_SUPERFX
#include "snesrecomp/gsu.h"

// The port owns this storage for the whole run. Shared GSU work RAM is
// separate from save RAM. The game schedules sr_gsu_step on the ARM9.
typedef struct SnesDsGsu {
    SrGsu *state;
    const SrGsuProgram *program;
    uint8_t *ram;
    uint32_t ram_size;
} SnesDsGsu;
#endif

typedef struct Apu Apu;

typedef struct {
    uint8_t world_top; // first native row of the DS playfield
    uint8_t bg3_top;   // first native row of the screen-space Mode 1 BG3
    uint8_t bg3_hud_rows; // top lines that use an independent HUD origin
    uint8_t bg3_hud_top; // first native row of the HUD strip
    bool bg2_fixed;      // keep screen-space BG2 at the default crop
} SnesDsViewport;

#define SNESDS_HAS_LOADING_CALLBACKS 1

typedef struct SnesDsGame {
    const char *title;            // boot line and stats banner
    const RtlGameModule *module;  // passed to RtlRegisterGame
    // After SnesInit: any reset the game's host does, PPU output binding, power-on WRAM/SRAM
    // fills, saves, game setup. Returns false to halt (it printed why).
    bool (*boot)(void);
    // Software video (SNESDS_VIDEO_SW) only: the PPU's ARGB8888 frame at SNES (0, 0), and its
    // pitch in bytes. The game owns the buffer and binds it in boot.
    const uint8_t *(*sw_frame)(size_t *pitch);
    uint8_t crop_top;  // 224 -> 192 lines: the first SNES line shown (0..32)
    // Optional SPC driver policy: answers the CPU's port writes on the ARM9, so the SPC700
    // runs only on the ARM7 and the game never waits for it. NULL (or -DSNESDS_SPC_HLE=0)
    // runs the SPC700 on the ARM9 instead.
    void (*spc_port_write)(Apu *apu, uint8_t port, uint8_t value);
    // Optional, before each SNES frame: may replace the pad (input replays, test warps).
    // pad uses the SNES serial order (bit 0 = B .. bit 11 = R); frame = SNES frames run.
    uint32_t (*pad)(uint32_t pad, uint32_t frame);
    // Optional, once per SNES frame after it is drawn, before the APU events go to the ARM7.
    void (*frame_end)(void);
    // Where the card has the ROM if NitroFS has none. NULL is fat:/rom.sfc.
    // The cartridge's own folder goes first if launch_path is set.
    const char *external_rom;
    // Optional absolute FAT path of the launched cartridge.
    const char *launch_path;
    // The ROM on the card is the one that the generated code names
    // (snesrecomp/rom_identity.h). Only code of a compiler that wrote no
    // identity needs this: SHA-256 of that ROM without a copier header, as 64
    // lower-case digits. If both are there, they have to agree.
    const char *external_rom_sha256;
    // Read the ARM7's real SPC ports. Mutually exclusive with a local port policy.
    bool spc_live_ports;
    // Optional adapter for a verified upload loop in live-port mode. Returning
    // true advances the loop and resumes at its compare. False falls back to
    // the shared poll batching or the original scalar loop.
    bool (*spc_packet_wait)(CpuState *cpu, uint32_t pc, uint16_t address, uint8_t width);
    // Optional, in a build with -DSNESDS_OBJ_TABLES=2: while the game rewrites OAM part-way
    // down the screen (a split screen), show two 96-line bands instead of the single crop:
    // SNES lines split_top.. on the upper half of the DS screen and split_lower.. on the
    // lower. Both zero keeps crop_top.
    uint8_t split_top, split_lower;
    // Optional Mode 1 presentation window, evaluated after each guest frame.
    SnesDsViewport (*viewport)(void);
    // Optional screen-space crop for a native OAM entry. Return -1 for the world crop.
    int (*sprite_crop)(uint16_t position, uint16_t attributes);
#if SNESRECOMP_SUPERFX
    // Required for a Super FX cartridge. Attached before boot().
    const SnesDsGsu *gsu;
#endif
    // Optional bottom-screen menu with SNESDS_TOUCH_MENU=1 (include/touch_menu.h).
    const struct SnesDsMenu *menu;
    // Optional synchronous ARM9 hooks. Begin follows video initialization.
    // Progress reports cumulative bytes as the external ROM is verified.
    // End receives 1 after boot or 0 on a handled boot failure.
    void (*loading_begin)(void);
    void (*loading_rom)(unsigned bytes);
    void (*loading_end)(int success);
} SnesDsGame;

// Resolve the flashcart's argv[0] to a drive-qualified .nds path.
enum { kSnesDsLaunchPathCapacity = 1024 };
bool SnesDs_ResolveLaunchPath(const char *argument, char *path, size_t capacity);

// Runs the game; never returns on hardware.
int SnesDs_Run(const SnesDsGame *game);

// Heap that the program needs before the game starts, for `snesds fit
// --final-map`. Use once per tag at file scope, for example for storage a
// port's boot() allocates. Each use adds bytes to the need as an absolute
// symbol, __snesds_boot_heap_<tag>, and takes no memory. Count malloc's
// overhead: SNESDS_HEAP_CHUNK(n) is the heap one request of n bytes takes.
// Storage that boot() frees again still counts if it is live at the peak.
#define SNESDS_HEAP_CHUNK(n) ((n) + 11u < 16u ? 16u : ((n) + 11u) & ~(size_t)7u)
#define SNESDS_BOOT_HEAP(tag, bytes) \
    __asm__(".global __snesds_boot_heap_" #tag "\n.set __snesds_boot_heap_" #tag ", %c0" :: "i"(bytes))
// Room to keep beyond the boot heap, with its purpose as a string. The check
// and `snesds boot-heap --json` add it on top of the need, and report it apart.
#define SNESDS_HEAP_RESERVE(tag, bytes, purpose) \
    __asm__(".global __snesds_heap_reserve_" #tag "\n.set __snesds_heap_reserve_" #tag ", %c0\n" \
            ".pushsection .snesds_heap_reserve,\"\",%%progbits\n.asciz \"" #tag ": " purpose "\"\n.popsection" :: "i"(bytes))
// The save RAM that the ROM's header asks for, 0 for none. The runtime
// allocates it. Without this or the ROM the check cannot count it.
#define SNESDS_BOOT_CART_RAM(bytes) \
    SNESDS_BOOT_HEAP(cart_ram, (bytes) ? SNESDS_HEAP_CHUNK(bytes) : 0u)
// Heap that open files keep in BlocksDS 2.0.1. open() takes a NitroFS or a
// FAT handle, and fopen() adds the FILE with its buffer. Opening a FAT path
// also needs SNESDS_HEAP_FAT_NAME until open() returns.
#define SNESDS_HEAP_NITRO_OPEN SNESDS_HEAP_CHUNK(16u)
#define SNESDS_HEAP_FAT_OPEN SNESDS_HEAP_CHUNK(556u)
#define SNESDS_HEAP_FAT_NAME SNESDS_HEAP_CHUNK(512u)
#define SNESDS_HEAP_FILE SNESDS_HEAP_CHUNK(588u)

// Game coroutine, for a recompiled main loop that never returns: run it on its own stack and
// switch back to the host at each vblank wait. Prepare returns the stack pointer to load on
// the first switch, which calls entry (entry must never return).
void *SnesDs_CoroutinePrepare(void *stack, size_t size, void (*entry)(void));
void SnesDs_CoroutineSwitch(void **save_sp, void *load_sp);

// Write bytes into the ARM7 SPC700's ARAM between the instructions it has already run, for a
// port that performs a game's own ARAM upload natively. Unlike an SrSpcUploadContext upload,
// the ports, the port queue and the SPC700 registers are left alone; the decoded sample cache
// is invalidated. Writes wrap at 64 KiB and reach the hidden RAM under a readable boot ROM.
void SnesDs_Apu7WriteAram(uint16_t address, const uint8_t *bytes, uint32_t length);
