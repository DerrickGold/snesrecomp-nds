#pragma once

#include "snesds.h"
#include "snes/cart.h"

/* Called once the ROM (and any pager or shadow) is live. The GSU borrows
 * the same physical ROM as the CPU. Keeping an address into a cache slot
 * here would be unsafe across even one intervening CPU or DMA access. */
static inline bool SnesDs_GsuAttach(Cart *cart, const SnesDsGsu *board)
{
    if (!cart) return false;
    if (cart->chip != SR_CART_CHIP_SUPERFX) return board == NULL;
    if (!board || !board->program || !board->state || !board->ram ||
        board->program->rom_size != cart->romSize || cart->gsu)
        return false;
    if (!sr_gsu_init(board->state, board->program, board->ram, board->ram_size,
                     cart_read_rom_at, cart) || !sr_gsu_attach(cart, board->state))
        return false;
#if SNESRECOMP_ROM_PAGING && !SNESRECOMP_ROM_SHADOW
    /* One active physical pager per DS program. The descriptors belong
     * to that pager, outside the register file copied for every offer. */
    if (!cart->rom) {
        static SrGsuPagedRom map;
        if (!sr_gsu_bind_paged(board->state, cart, &map)) {
            cart->gsu = NULL;
            return false;
        }
    }
#endif
    return true;
}
