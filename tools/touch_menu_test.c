// Host checks for the touch menu's picture and buttons (arm9/touch_menu_draw.h):
//   cc -std=c11 -O1 -Iinclude tools/touch_menu_test.c -o /tmp/snesds-menu-test
#include <assert.h>
#include <stdio.h>
#include <string.h>
// Run the actual display and pen transitions against simulated sub-screen IO.
#define SNESDS_TOUCH_MENU 1
#define SNESDS_TOUCH_MENU_HOST_TEST 1
#include "touch_menu.h"
enum { KEY_TOUCH = 1, PM_BACKLIGHT_BOTTOM = 4, VRAM_I_SUB_BG_0x06208000 = 1, BG_32x32 = 0, BG_COLOR_16 = 0 };
#define RGB15(r,g,b) ((r) | ((g) << 5) | ((b) << 10))
#define BG_MAP_BASE(n) ((n) << 8)
#define BG_TILE_BASE(n) ((n) << 2)
#define BG_PRIORITY(n) (n)
typedef struct { int px, py; } touchPosition;
static touchPosition pen;
static bool down, lit = true, shown;
static unsigned finishes;
static unsigned keysHeld(void) { return down ? KEY_TOUCH : 0; }
static void touchRead(touchPosition *p) { *p = pen; }
static void powerOff(int bits) { assert(bits == PM_BACKLIGHT_BOTTOM); lit = false; }
static void powerOn(int bits) { assert(bits == PM_BACKLIGHT_BOTTOM); lit = true; }
static void vramSetBankI(int bank) { assert(bank == VRAM_I_SUB_BG_0x06208000); }
static void SnesDs_StatsShow(bool state) { shown = state; }
static void SnesDs_StatsFinish(void) { assert(shown); ++finishes; }
static uint32_t BG_GFX_SUB[48 * 1024 / 4], REG_DISPCNT_SUB;
static uint16_t REG_BG1CNT_SUB, REG_BG1HOFS_SUB, REG_BG1VOFS_SUB, BG_PALETTE_SUB[256];
const uint8_t default_fontTiles[96 * 8] = {0};
#include "../arm9/touch_menu.c"


static uint32_t tiles[768 * 8 + 16], before[768 * 8];
static int a_switch, a_value = 15, a_level = 10, calls;
static int GetSwitch(void) { return a_switch; }
static void SetSwitch(int v) { a_switch = v; ++calls; }
static int GetValue(void) { return a_value; }
static void SetValue(int v) { assert(v >= 10 && v <= 20); a_value = v; ++calls; }
static int GetLevel(void) { return a_level; }
static void SetLevel(int v) { assert(v >= 0 && v <= 10); a_level = v; ++calls; }
static unsigned Block(uint8_t c, uint16_t rows[12])
{
    for (unsigned i = 0; i < 10; ++i) rows[i] = c == ' ' ? 0 : 0xfc00;
    return 7;
}
static const SnesDsMenuItem items[] = {
    {"SWITCH", kSnesDsMenuSwitch, 0, 1, NULL, GetSwitch, SetSwitch},
    {"VALUE", kSnesDsMenuValue, 10, 20, "FPS", GetValue, SetValue},
    {"LEVEL", kSnesDsMenuValue, 0, 10, NULL, GetLevel, SetLevel},
    {"CONSOLE", kSnesDsMenuScreens, 0, 0, "OFF", NULL, NULL},
};
static SnesDsMenu menu = {.title = "TITLE", .item = items, .count = 4, .glyph = Block};
static TouchMenu m = {.tile = tiles, .menu = &menu};

static unsigned Pixel(int x, int y) { return tiles[((y >> 3) * 32 + (x >> 3)) * 8 + (y & 7)] >> (4 * (x & 7)) & 15u; }

static unsigned Tap(unsigned row, unsigned part, unsigned steps)
{
    const MenuRect r = MenuPart(&m, row, part);
    unsigned pushed = 0;
    while (steps--) pushed |= MenuPen(&m, true, r.x + r.w / 2, r.y + r.h / 2);
    return pushed | MenuPen(&m, false, 0, 0);
}

// The picture after any input must be the one a fresh drawing gives.
static void CheckPicture(void)
{
    memcpy(before, tiles, sizeof before);
    MenuDrawAll(&m);
    assert(!memcmp(before, tiles, sizeof before));
}

static void Touch(MenuRect r, bool held)
{
    down = held;
    pen = (touchPosition){r.x + 5, r.y + 5};
    SnesDs_MenuFrame();
}

static unsigned backgrounds;
static void Background(const SnesDsMenuCanvas *canvas)
{
    ++backgrounds;
    SnesDs_MenuPixel(canvas, 0, 0, kSnesDsMenuAccent);
    SnesDs_MenuPixel(canvas, 255, 191, kSnesDsMenuHighlight);
    SnesDs_MenuPixel(canvas, 90, 40, kSnesDsMenuAccent);  // behind the first row
    SnesDs_MenuPixel(canvas, -1, 0, kSnesDsMenuAccent);
    SnesDs_MenuPixel(canvas, 256, 0, kSnesDsMenuAccent);
    SnesDs_MenuPixel(canvas, 0, 192, kSnesDsMenuAccent);
    SnesDs_MenuPixel(canvas, 0, INT32_MAX, kSnesDsMenuAccent);
}

static void CheckBackground(void)
{
    MenuDrawAll(&m);
    for (int y = 0; y < 192; ++y)
        for (int x = 0; x < 5; ++x) assert(Pixel(x, y) == kMenuBack);
    memcpy(before, tiles, sizeof before);
    menu.background = Background;
    menu.accent_rgb15 = RGB15(3, 7, 22);
    MenuDrawAll(&m);
    assert(backgrounds == 1 && Pixel(0, 0) == kMenuAccent && Pixel(255, 191) == kMenuText);
    // Only the two visible pixels may differ from the undecorated menu.
    MenuFill(&m, 0, 0, 1, 1, kMenuBack);
    MenuFill(&m, 255, 191, 256, 192, kMenuBack);
    assert(!memcmp(before, tiles, sizeof before));
    for (unsigned i = 0; i < 16; ++i) assert(!tiles[768 * 8 + i]);
    menu.background = NULL;
}

static void CheckLifecycle(void)
{
    SnesDsMenuItem invalid = items[0];
    SnesDsMenu test = {.title = "TEST", .item = &invalid, .count = 1};
    invalid.kind = 255;
    SnesDs_MenuOpen(&test);
    assert(!s_open);
    invalid.kind = kSnesDsMenuScreens;  // missing second label
    SnesDs_MenuOpen(&test);
    assert(!s_open);
    invalid.kind = kSnesDsMenuValue;
    invalid.set = NULL;
    SnesDs_MenuOpen(&test);
    assert(!s_open);
    menu.count = 4;
    menu.background = Background;
    menu.accent_rgb15 = RGB15(3, 7, 22);
    backgrounds = 0;
    REG_DISPCNT_SUB = kConsoleLayer;
    SnesDs_MenuOpen(&menu);
    assert(REG_DISPCNT_SUB == kMenuLayer && !shown && backgrounds == 1);
    for (unsigned p = 0; p < 12; ++p)
        assert(BG_PALETTE_SUB[p * 16 + kMenuAccent] == menu.accent_rgb15);
    const MenuRect off = MenuPart(&m, 3, kMenuOff);
    const MenuRect console = MenuPart(&m, 3, kMenuConsole);
    const MenuRect toggle = MenuPart(&m, 0, kMenuPush);
    Touch(off, true);
    Touch(off, false);
    assert(!REG_DISPCNT_SUB && !lit);
    calls = 0;
    Touch(toggle, true);
    Touch(toggle, true);
    Touch(toggle, false);
    assert(REG_DISPCNT_SUB == kMenuLayer && lit && !calls);
    Touch(console, true);
    Touch(console, false);
    assert(REG_DISPCNT_SUB == kConsoleLayer && shown && !finishes);
    SnesDs_MenuClose();
    SnesDs_MenuClose();
    assert(finishes == 1 && !s_open && backgrounds == 1);
    menu.background = NULL;
    SnesDs_MenuOpen(&menu);
    Touch(off, true);
    Touch(off, false);
    SnesDs_MenuClose();
    assert(REG_DISPCNT_SUB == kConsoleLayer && shown && lit && finishes == 2 && backgrounds == 1);
}

int main(void)
{
    char value[24];
    MenuValueText(&m, INT16_MIN, "ms", value);
    assert(!strcmp(value, "-32768"));
    MenuValueText(&m, INT16_MAX, "", value);
    assert(!strcmp(value, "32767"));
    MenuValueText(&m, -5, "ms", value);
    assert(!strcmp(value, "-5 ms"));
    // Fills against single pixels, at every alignment and over the edges.
    uint32_t seed = 9;
    static uint8_t plain[192][256];
    for (unsigned n = 0; n < 4000; ++n) {
        int v[5];
        for (unsigned i = 0; i < 5; ++i) v[i] = (int)((seed = seed * 1664525u + 1013904223u) >> 8);
        const int x = v[0] % 270 - 8, y = v[1] % 206 - 8, w = v[2] % 40, h = v[3] % 20;
        MenuFill(&m, x, y, x + w, y + h, (unsigned)v[4] & 15u);
        for (int j = y; j < y + h; ++j)
            for (int i = x; i < x + w; ++i)
                if (i >= 0 && i < 256 && j >= 0 && j < 192) plain[j][i] = (uint8_t)(v[4] & 15);
    }
    for (int y = 0; y < 192; ++y)
        for (int x = 0; x < 256; ++x) assert(Pixel(x, y) == plain[y][x]);
    for (unsigned i = 0; i < 16; ++i) assert(!tiles[768 * 8 + i]);  // nothing past the canvas

    MenuDrawAll(&m);
    for (int y = 0; y < 192; ++y)
        for (int x = 0; x < 256; ++x) assert(Pixel(x, y) && Pixel(x, y) != 15);  // colours of the console
    for (unsigned row = 0; row < 4; ++row) {
        const MenuRect r = MenuPart(&m, row, kMenuPush), a = MenuPart(&m, row, kMenuMinus), b = MenuPart(&m, row, kMenuPlus);
        assert(r.y >= 0 && r.y + r.h <= 192 && r.x + r.w <= 250 && b.x + b.w <= 250);
        assert(b.x - (a.x + a.w) >= 60 && a.w >= 28 && a.h >= 28);  // room for a finger
        const MenuRect c = MenuPart(&m, row, kMenuConsole), d = MenuPart(&m, row, kMenuOff);
        assert(c.x >= 8 && d.x - (c.x + c.w) >= 5 && d.x + d.w == b.x + b.w && c.w == d.w);
        assert(!row || r.y > MenuPart(&m, row - 1, kMenuPush).y + r.h + 4);  // no tap hits two rows
    }
    // A switch changes once however long it is held.
    assert(!Tap(0, kMenuPush, 1) && a_switch == 1 && calls == 1);
    assert(!Tap(0, kMenuPush, 200) && a_switch == 0 && calls == 2);
    CheckPicture();
    // One step per tap, more while held, and never out of range.
    Tap(1, kMenuPlus, 1);
    assert(a_value == 16);
    Tap(1, kMenuMinus, 5);
    assert(a_value == 15);
    Tap(1, kMenuPlus, 24 + 6);
    assert(a_value == 17);  // at once, after 24 steps and after 6 more
    Tap(1, kMenuPlus, 500);
    assert(a_value == 20);
    CheckPicture();
    Tap(1, kMenuMinus, 500);
    assert(a_value == 10 && a_level == 10);
    Tap(2, kMenuPlus, 3);
    assert(a_level == 10);
    Tap(2, kMenuMinus, 500);
    assert(a_level == 0);
    CheckPicture();
    // The console and the dark screen come when the pen leaves the button, so
    // that the same tap cannot end them.
    const MenuRect r = MenuPart(&m, 3, kMenuConsole), o = MenuPart(&m, 3, kMenuOff);
    assert(!MenuPen(&m, true, r.x + 5, r.y + 5) && !MenuPen(&m, true, r.x + 5, r.y + 5));
    assert(MenuPen(&m, false, 0, 0) == kMenuConsole && !MenuPen(&m, false, 0, 0));
    assert(!MenuPen(&m, true, o.x + 5, o.y + 5) && MenuPen(&m, false, 0, 0) == kMenuOff);
    assert(!MenuPen(&m, false, 0, 0));
    CheckPicture();
    // Labels, gaps and sliding onto a button do nothing.
    calls = 0;
    assert(!MenuPen(&m, true, 128, r.y) && !MenuPen(&m, false, 0, 0));
    assert(!MenuPen(&m, true, 40, MenuPart(&m, 2, kMenuMinus).y) && !MenuPen(&m, true, r.x + 5, r.y + 5) && !MenuPen(&m, false, 0, 0));
    const MenuRect s = MenuPart(&m, 0, kMenuPush);
    MenuPen(&m, true, s.x + s.w / 2, s.y + s.h + 6);
    MenuPen(&m, true, s.x + s.w / 2, s.y + s.h / 2);
    MenuPen(&m, false, 0, 0);
    assert(!calls);
    CheckPicture();
    // Any number of rows stays on the screen.
    for (unsigned rows = 1; rows <= 4; ++rows) {
        menu.count = rows;
        MenuDrawAll(&m);
        assert(MenuRowTop(&m, 0) >= kMenuTop && MenuRowTop(&m, menu.count - 1) + kMenuRowHigh <= 192);
    }
    CheckBackground();
    CheckLifecycle();
    puts("PASS  4000 fills, optional backgrounds, buttons, signed values, one to four rows, wake and exit transitions");
    return 0;
}
