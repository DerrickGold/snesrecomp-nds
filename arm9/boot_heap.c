// The heap a stock-RAM program needs before the game starts, for `snesds fit
// --final-map MAP --elf ELF`. Everything here is an absolute symbol: the file
// adds no code or data. See TOOLS.md "Boot heap".
//
// The heap runs from __end__ to __snesds_heap_limit. Almost all of the need
// is the emulated machine that snes_init allocates. Its parts are sized with
// the runtime settings of this build, so they follow struct changes.
#include <stddef.h>
#include "snesds.h"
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

// snes_init, apu_init and dsp_init, in allocation order.
SNESDS_BOOT_HEAP(runtime,
    SNESDS_HEAP_CHUNK(sizeof(Snes)) + SNESDS_HEAP_CHUNK(sizeof(Cpu)) +
    SNESDS_HEAP_CHUNK(sizeof(Apu)) + SNESDS_HEAP_CHUNK(sizeof(Spc)) +
    SNESDS_HEAP_CHUNK(sizeof(Dsp)) + SNESDS_HEAP_CHUNK(sizeof(DspShadow)) +
    SNESDS_HEAP_CHUNK(sizeof(Dma)) + SNESDS_HEAP_CHUNK(sizeof(Ppu)) +
    SNESDS_HEAP_CHUNK(sizeof(Cart)));

// Measured once by walking the heap after boot, because C cannot size them:
// - dsp_init's S-DSP accuracy core, private to dsp_accuracy_bridge.cpp
//   (7,736 bytes on the ARM9);
// - the C library and NitroFS for the open ROM file (three chunks).
// Update both when the heap walk in TOOLS.md shows other chunks.
SNESDS_BOOT_HEAP(dsp_accuracy, SNESDS_HEAP_CHUNK(7736u));
SNESDS_BOOT_HEAP(platform, 376u + 24u + 592u);

// malloc aligns the first chunk (up to 7 bytes) and grows the heap only
// with room for its top chunk and segment record (48 bytes) to spare.
SNESDS_BOOT_HEAP(malloc, 7u + 48u);
#endif
