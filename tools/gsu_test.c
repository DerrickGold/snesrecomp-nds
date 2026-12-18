/* See gsu_test.sh. Run the generated program against the same physical data
 * through the resident, shadow and paged ROM paths used by the ARM9. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "gsu_adapter.h"
#include "rom_shadow.h"
#include "snes/rom.h"
#include "snes/snes.h"
#include "snesrecomp/platform_hooks.h"

enum { kLength = 32768, kData = 0x2000 };
static uint8_t ram[32768];
static SrGsu gsu;
static unsigned offers;

// Plain GETB in this program copies the ROM latch into R0 without changing flags.
static unsigned TryGetb(void *context, SrGsu *state, unsigned budget)
{
    assert(state->pc == 0x8003 && state->r[15] == 0x8004 && budget == 1);
    assert(state->ram == ram && state->romdr == gsu.romdr);
    ++offers;
    if (!*(const bool *)context) {
        state->romdr = 0;  // Discarded on decline. Compiled GETB must still see the byte.
        return 0;
    }
    state->r[0] = state->romdr;
    ++state->pc;
    ++state->r[15];
    return 1;
}

static void Run(Cart *cart, uint8_t expected)
{
    sr_gsu_write(&gsu, 0, 0x300d, 0x40);  // R6 = 0.5 in Q15
    sr_gsu_write(&gsu, 0, 0x303a, SR_GSU_RON | SR_GSU_RAN);
    sr_gsu_write(&gsu, 0, 0x301e, 0);
    sr_gsu_write(&gsu, 0, 0x301f, 0x80);
    assert(sr_gsu_rom_owned(&gsu));
    assert(cart_read(cart, 0x70, 0) == 0);  // RAN excludes CPU access
    assert(cart_read(cart, 0, 0xa000) == sr_gsu_blocked_rom(0xa000));
#if SNESDS_ROM_PAGING || SNESDS_ROM_SHADOW
    const uint32_t before = g_snesds_rom_shadow_stats.loads;
#endif
    assert(sr_gsu_step(&gsu, 1) == 1);
#if SNESDS_ROM_PAGING || SNESDS_ROM_SHADOW
    // The GSU's IWT R14 loads the data page before the CPU gets access.
    assert(g_snesds_rom_shadow_stats.loads == before + 1);
#endif
    assert(gsu.sfr & SR_GSU_GO);
    assert(sr_gsu_step(&gsu, 1) == 1 && gsu.r[0] == expected);
    assert(sr_gsu_step(&gsu, 8) == 4);  // FMULT, TO R5, ROL, STOP
    assert(gsu.fault == SR_GSU_OK && !(gsu.sfr & SR_GSU_GO));
    assert(gsu.r[0] == expected / 4 && gsu.r[5] == expected / 2);
    assert(gsu.instructions == 6 && gsu.pc == 0x8008 && gsu.r[15] == 0x8009);
    assert(gsu.sfr == SR_GSU_IRQ);
    assert(cart_read(cart, 0x70, 0) == 0x9c);
    assert(cart_read(cart, 0, 0xa000) == expected);
#if SNESDS_ROM_PAGING || SNESDS_ROM_SHADOW
    assert(g_snesds_rom_shadow_stats.loads == before + 1);
#endif
}

int main(int argc, char **argv)
{
    assert(argc == 2 || argc == 3);
    bool replace = argc == 3 && !strcmp(argv[2], "replace");
    assert(argc == 2 || replace || !strcmp(argv[2], "decline"));
    FILE *file = fopen(argv[1], "rb");
    assert(file);
    Snes snes = {0};
    Cart *cart = snes.cart = cart_init(&snes);
    assert(cart);
    const SnesDsGsu board = { &gsu, &g_sr_gsu_program, ram, sizeof ram };
    assert(SnesDs_GsuAttach(cart, NULL));
    assert(!SnesDs_GsuAttach(cart, &board));
#if SNESDS_ROM_PAGING
    SrRomInfo info;
    assert(SnesDs_RomPagedInit(file, &info));
    assert(info.superfx && info.payload_size == kLength && !info.ram_size);
    assert(cart_load_paged(cart, info.mapping, kLength, info.ram_size));
    cart_set_chip(cart, SR_CART_CHIP_SUPERFX);
    assert(!cart->rom);
#else
    static uint8_t image[kLength];
    assert(fread(image, 1, kLength, file) == kLength);
    fclose(file);
    assert(snes_loadRom(&snes, image, kLength));
#if SNESDS_ROM_SHADOW
    assert(SnesDs_RomShadowInit(argv[1], image, kLength, 0, cart->rom, cart->romSize));
#endif
#endif
    assert(!SnesDs_GsuAttach(cart, NULL));
    SrGsuProgram wrong = g_sr_gsu_program;
    wrong.rom_size *= 2;
    SnesDsGsu invalid = board;
    invalid.program = &wrong;
    assert(!SnesDs_GsuAttach(cart, &invalid));
    assert(SnesDs_GsuAttach(cart, &board));
    assert(!SnesDs_GsuAttach(cart, &board));
    assert(cart->gsu == &gsu && gsu.ram == ram && !cart->ram);
#if SNESRECOMP_ROM_PAGING && !SNESRECOMP_ROM_SHADOW
    assert(gsu.read != cart_read_rom_at && gsu.context != cart);
#else
    assert(gsu.read == cart_read_rom_at && gsu.context == cart);
#endif
    assert(gsu.read(gsu.context, kLength) == 0);
    if (argc == 3) sr_gsu_set_region_hook(cart->gsu, TryGetb, &replace);
    ram[0] = 0x9c;
    Run(cart, 0xb5);
    assert(offers == (argc == 3 ? 1u : 0u));
#if SNESDS_ROM_PAGING && !SNESDS_STOCK_RAM
    /* Only the tiny host cache needs eviction for this 32 KiB ROM. */
    const uint8_t patch = 0x76;
    assert(sr_platform_rom_patch(kData, &patch, 1));
    for (unsigned page = 3; page < 8; ++page)
        (void)cart_read(cart, 0, 0x8000 + page * 4096);
    assert(g_snesds_rom_shadow_stats.evictions > 0);
    cart_reset(cart);
    Run(cart, patch);
    assert(offers == (argc == 3 ? 2u : 0u));  // Binding survives console reset.
#endif
    cart_free(cart);  // does not own gsu or ram
    return 0;
}
