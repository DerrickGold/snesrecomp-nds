// The heap a stock-RAM program needs before the game starts, for `snesds fit
// --final-map MAP --elf ELF`. Everything here is an absolute symbol: the file
// adds no code or data. See TOOLS.md "Boot heap".
//
// The heap runs from __end__ to __snesds_heap_limit. Almost all of the need
// is the emulated machine that snes_init allocates. Its parts are sized with
// the runtime settings of this build, so they follow struct changes.
#include <stddef.h>
#include "rom_shadow.h"
#include "snesds.h"
#include "snesds_code_cache.h"
#include "snesds_shared.h"
#include "snes/apu.h"
#include "snes/cart.h"
#include "snes/cpu.h"
#include "snes/dma.h"
#include "snes/dsp.h"
#include "snes/dsp_shadow.h"
#include "snes/ppu.h"
#include "snes/snes.h"
#include "snes/spc.h"

#if SNESDS_STOCK_RAM
__asm__(".global __snesds_heap_limit\n.set __snesds_heap_limit, %c0" :: "i"(SNESDS_STOCK_HEAP_END));

// Only a runtime that declares the setting leaves the sound processor out.
// Without the declaration the budget stays what every runtime needs.
#if defined(SNESRECOMP_HAS_LOCAL_APU) && defined(SNESRECOMP_LOCAL_APU) && !SNESRECOMP_LOCAL_APU
#define LOCAL_APU 0
#else
#define LOCAL_APU 1
#endif

// snes_init, apu_init and dsp_init, in allocation order.
SNESDS_BOOT_HEAP(runtime,
    SNESDS_HEAP_CHUNK(sizeof(Snes)) + SNESDS_HEAP_CHUNK(sizeof(Cpu)) +
    SNESDS_HEAP_CHUNK(sizeof(Apu)) + SNESDS_HEAP_CHUNK(sizeof(Spc)) +
    SNESDS_HEAP_CHUNK(sizeof(Dsp)) + (LOCAL_APU ? SNESDS_HEAP_CHUNK(sizeof(DspShadow)) : 0u) +
    SNESDS_HEAP_CHUNK(sizeof(Dma)) + SNESDS_HEAP_CHUNK(sizeof(Ppu)) +
    SNESDS_HEAP_CHUNK(sizeof(Cart)));

// dsp_init's S-DSP accuracy core, private to dsp_accuracy_bridge.cpp, or just
// the registers of dsp_registers.cpp. Update it when sr_dsp_accuracy_create
// asks malloc for another size.
SNESDS_BOOT_HEAP(dsp_accuracy, SNESDS_HEAP_CHUNK(LOCAL_APU ? 7736u : 128u));

// The sector cache table for the up to 31 sectors free in the 16 KiB DLDI
// area, and the ROM opened from NitroFS.
SNESDS_BOOT_HEAP(platform, SNESDS_HEAP_CHUNK(31u * 12u) + SNESDS_HEAP_NITRO_OPEN + SNESDS_HEAP_FILE);

// Ports add up the __snesds_boot_heap_ symbols to place their own sections.
// What follows is only for the check, under a name that moves nothing.
#define CHECKED_HEAP(tag, bytes) \
    __asm__(".global __snesds_heap_extra_" #tag "\n.set __snesds_heap_extra_" #tag ", %c0" :: "i"(bytes))

// Started from a flashcart, nitroFSInit opens the .nds file through FAT and
// keeps its handle and cluster map. The map shrinks when the file is
// contiguous. The ROM may be there too, with a larger handle.
CHECKED_HEAP(flashcart, SNESDS_HEAP_FAT_OPEN + SNESDS_HEAP_CHUNK(2048u) +
    SNESDS_HEAP_FAT_OPEN - SNESDS_HEAP_NITRO_OPEN);

// fatInit frees its copy of the launch path below the blocks that stay.
CHECKED_HEAP(launch_path, SNESDS_HEAP_CHUNK(kSnesDsLaunchPathCapacity));

#if SNESDS_ROM_SHADOW
CHECKED_HEAP(rom_shadow, SNESDS_HEAP_CHUNK(1u));  // setvbuf(_IONBF)
#endif

#if SNESDS_STOCK_PACKED_IR
// SnesDs_PrepareRecords, with the byte that setvbuf(_IONBF) allocates.
CHECKED_HEAP(packed_ir, SNESDS_HEAP_NITRO_OPEN + SNESDS_HEAP_FILE + SNESDS_HEAP_CHUNK(1u));
#endif

#if SNESDS_HW_TRACE || SNESDS_M7_CAPTURE
CHECKED_HEAP(trace_file, SNESDS_HEAP_FAT_OPEN + SNESDS_HEAP_FAT_NAME + SNESDS_HEAP_FILE);
#endif

// What depends on the cartridge. The tool turns these into page_map,
// rom_image and cart_ram with the ROM's size and header: bytes in a page,
// pages that InitCache keeps out of the heap, and copies of the whole ROM
// live at once: the file as stored, then sr_rom_prepare's image and the
// cart's, both mirrored to a power of two.
#define ROM_FACT(name, value) \
    __asm__(".global __snesds_heap_rom_" #name "\n.set __snesds_heap_rom_" #name ", %c0" :: "i"(value))
#if SNESDS_ROM_PAGING || SNESDS_ROM_SHADOW
ROM_FACT(page_bytes, SNESDS_ROM_PAGE_BYTES);
#else
ROM_FACT(page_bytes, 0);
#endif
#ifdef SNESDS_DTCM_ROM_INDEX
ROM_FACT(index_pages, SNESDS_DTCM_ROM_INDEX);
#else
ROM_FACT(index_pages, 0);
#endif
#if SNESDS_ROM_PAGING
ROM_FACT(copies, 0);
#else
ROM_FACT(copies, 3);
#endif

// What owns the memory above the heap (snesds_shared.h), for the check of code
// page slots. What a port keeps for itself is not listed.
#define FIXED_MEMORY(name, start, bytes) SNESDS_NAME_MEMORY(__snesds_fixed_##name, start, bytes)
#if SNESDS_STOCK_NATIVE_CODE_CACHE
SNESDS_CODE_AREA(stock, SNESDS_STOCK_CODE_CACHE_ADDR, SNESDS_STOCK_CODE_CACHE_SIZE);
#endif
FIXED_MEMORY(audio, SNESDS_SHARED_ARM7, SNESDS_ARM7_PRIVATE_OFFSET + SNESDS_ARM7_PRIVATE_SIZE);
FIXED_MEMORY(arm7_program, 0x02380000u, 64u * 1024u);
FIXED_MEMORY(tilemap_stage, SNESDS_STOCK_VIDEO_STAGE_ADDR, SNESDS_STOCK_VIDEO_STAGE_SIZE);
#if SNESDS_ROM_PAGING || SNESDS_ROM_SHADOW
FIXED_MEMORY(rom_pages, SNESDS_STOCK_ROM_CACHE_ADDR, SNESDS_ROM_PRIMARY_BYTES);
FIXED_MEMORY(rom_pages_2, SNESDS_STOCK_ROM_CACHE2_ADDR, SNESDS_ROM_SECONDARY_BYTES);
#endif
#if SNESDS_STOCK_PACKED_IR
#if SNESDS_STOCK_HYBRID_IR
FIXED_MEMORY(record_video, SNESDS_STOCK_HYBRID_IR_VIDEO_ADDR, SNESDS_STOCK_HYBRID_IR_VIDEO_BYTES);
#endif
FIXED_MEMORY(records, SNESDS_STOCK_IR_CACHE_ADDR, SNESDS_STOCK_IR_CACHE_SIZE);
#endif
#if SNESDS_STOCK_RASTER_RESERVE
FIXED_MEMORY(raster_tables, SNESDS_STOCK_RASTER_ADDR, SNESDS_STOCK_RASTER_SIZE);
#endif
FIXED_MEMORY(game_stack, SNESDS_STOCK_GAME_STACK_ADDR, SNESDS_STOCK_GAME_STACK_SIZE);
FIXED_MEMORY(retail_transfer, 0x023FC000u, 16u * 1024u);

// malloc aligns the first chunk (up to 7 bytes) and grows the heap only
// with room for its top chunk and segment record (48 bytes) to spare.
SNESDS_BOOT_HEAP(malloc, 7u + 48u);
#endif
