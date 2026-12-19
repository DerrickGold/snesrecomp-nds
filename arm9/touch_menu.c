// The touch menu on the bottom screen: sub engine layer 1 above the console's
// layer 0. The console keeps its font and map in the first 10 KiB of bank H. The
// menu's 24 KiB of tiles and its map take the rest of H and the start of bank I.
// Drawing happens only when the pen changes something.
#include "touch_menu.h"

#if SNESDS_TOUCH_MENU
#ifndef SNESDS_TOUCH_MENU_HOST_TEST
#include <nds.h>
#include "stats.h"
#endif
#include "touch_menu_draw.h"

enum { kTiles = 0x4000, kMap = 0xA000, kMenuLayer = 1 << 9, kConsoleLayer = 1 << 8 };

enum { kShowConsole, kShowMenu, kShowNothing };

static TouchMenu s_menu;
static uint8_t s_shown;
static bool s_open, s_wait;  // s_wait: the tap that brought the menu back is still down
static SnesDsMenu s_copy;

extern const uint8_t default_fontTiles[];  // libnds: one bit per pixel from the space on, leftmost lowest
static unsigned ConsoleGlyph(uint8_t c, uint16_t rows[12])
{
    if (c < 32 || c > 127) c = 32;
    for (unsigned y = 0; y < 8; ++y) {
        const unsigned bits = default_fontTiles[(c - 32u) * 8u + y];
        for (unsigned x = 0; x < 8; ++x)
            if (bits >> x & 1) rows[y + 1] |= (uint16_t)(0x8000u >> x);
    }
    return c == ' ' ? 4 : 8;
}

static void Show(unsigned what)
{
    // Off means a black picture and no light behind it.
    if (what == kShowNothing) powerOff(PM_BACKLIGHT_BOTTOM);
    else if (s_shown == kShowNothing) powerOn(PM_BACKLIGHT_BOTTOM);
    s_shown = (uint8_t)what;
    const uint32_t layers = REG_DISPCNT_SUB & ~(uint32_t)(kMenuLayer | kConsoleLayer);
    REG_DISPCNT_SUB = layers | (what == kShowMenu ? kMenuLayer : what == kShowConsole ? kConsoleLayer : 0);
    SnesDs_StatsShow(what == kShowConsole);
}

void SnesDs_MenuPixel(const SnesDsMenuCanvas *canvas, int x, int y, SnesDsMenuInk ink)
{
    if ((unsigned)x >= 256 || (unsigned)y >= 192) return;
    MenuFill(canvas, x, y, x + 1, y + 1, ink == kSnesDsMenuHighlight ? kMenuText : kMenuAccent);
}

void SnesDs_MenuOpen(const SnesDsMenu *menu)
{
    // Leave the console available when the descriptor is incomplete.
    if (!menu || !menu->title || !menu->item || !menu->count || menu->count > kMenuRowsMost) return;
    for (unsigned i = 0; i < menu->count; ++i) {
        const SnesDsMenuItem *item = &menu->item[i];
        if (!item->label || item->kind > kSnesDsMenuScreens) return;
        if (item->kind == kSnesDsMenuScreens) {
            if (!item->unit) return;
        } else if (!item->get || !item->set ||
                   (item->kind == kSnesDsMenuValue && item->least > item->most)) return;
    }
    vramSetBankI(VRAM_I_SUB_BG_0x06208000);
    s_wait = false;
    s_copy = *menu;
    if (!s_copy.glyph) s_copy.glyph = ConsoleGlyph;
    s_menu = (TouchMenu){.tile = (volatile uint32_t *)((uintptr_t)BG_GFX_SUB + kTiles), .menu = &s_copy};
    volatile uint16_t *map = (volatile uint16_t *)((uintptr_t)BG_GFX_SUB + kMap);
    // The back changes from the top to the bottom: a palette for every other
    // row of tiles. Colours 0 and 15 stay the console's.
    for (unsigned i = 0; i < 1024; ++i) map[i] = (uint16_t)((i < 768 ? i : 0) | (i < 768 ? i / 64 : 0) << 12);
    static const uint16_t colour[] = {
        [kMenuPanel] = RGB15(5, 7, 14), [kMenuEdge] = RGB15(11, 16, 26), [kMenuShade] = RGB15(1, 2, 5),
        [kMenuText] = RGB15(31, 31, 31), [kMenuDim] = RGB15(10, 12, 17), [kMenuTitle] = RGB15(31, 25, 6),
        [kMenuButton] = RGB15(9, 13, 23), [kMenuLight] = RGB15(17, 22, 30), [kMenuDark] = RGB15(5, 7, 13),
        [kMenuOn] = RGB15(6, 21, 10), [kMenuOnLight] = RGB15(15, 29, 17), [kMenuOnDark] = RGB15(3, 12, 6),
    };
    for (unsigned p = 0; p < 12; ++p) {
        for (unsigned i = kMenuPanel; i <= kMenuOnDark; ++i) BG_PALETTE_SUB[p * 16 + i] = colour[i];
        if (s_copy.background) BG_PALETTE_SUB[p * 16 + kMenuAccent] = s_copy.accent_rgb15;
        BG_PALETTE_SUB[p * 16 + kMenuBack] = RGB15(p / 5, p / 3, 3 + p);
    }
    MenuDrawAll(&s_menu);
    REG_BG1CNT_SUB = BG_32x32 | BG_COLOR_16 | BG_MAP_BASE(kMap / 0x800) | BG_TILE_BASE(kTiles / 0x4000) | BG_PRIORITY(0);
    REG_BG1HOFS_SUB = 0;
    REG_BG1VOFS_SUB = 0;
    s_open = true;
    Show(kShowMenu);
}

void SnesDs_MenuFrame(void)
{
    if (!s_open) return;
    const bool down = (keysHeld() & KEY_TOUCH) != 0;
    if (s_shown != kShowMenu) {
        // Any new tap brings the menu back, and does nothing else.
        if (!down) {
            s_menu.held = false;
        } else if (!s_menu.held) {
            s_wait = true;
            Show(kShowMenu);
        }
        return;
    }
    if (s_wait) {
        if (down) return;
        s_wait = false;
    }
    touchPosition at = {0};
    if (down) touchRead(&at);
    const unsigned pushed = MenuPen(&s_menu, down, at.px, at.py);
    if (pushed) Show(pushed == kMenuOff ? kShowNothing : kShowConsole);
}

void SnesDs_MenuClose(void)
{
    if (!s_open) return;
    s_open = false;
    if (s_shown != kShowConsole) Show(kShowConsole);
    // A tap may already have revealed the console partway through a redraw.
    SnesDs_StatsFinish();
}
#endif
