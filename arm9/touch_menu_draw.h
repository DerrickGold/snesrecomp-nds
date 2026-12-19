// The bottom-screen menu's picture and buttons (touch_menu.c): a canvas of
// 256 x 192 pixels as 768 tiles of 16 colours, and up to four rows with a
// switch, a value between a minus and a plus, or two push buttons. It knows no DS
// register, so that a host can draw and press it (tools/touch_menu_test.c).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "touch_menu.h"

// Colours 0 and 15 of every palette belong to the text console.
enum {
    kMenuBack = 1, kMenuPanel, kMenuEdge, kMenuShade, kMenuText, kMenuDim, kMenuTitle,
    kMenuButton, kMenuLight, kMenuDark, kMenuOn, kMenuOnLight, kMenuOnDark, kMenuAccent,
    kMenuRowsMost = 4, kMenuFontRows = 12,
};
enum { kMenuNone, kMenuMinus, kMenuPlus, kMenuPush, kMenuConsole, kMenuOff };

typedef struct SnesDsMenuCanvas {
    volatile uint32_t *tile;  // 24 KiB, written a word at a time
    const SnesDsMenu *menu;
    uint8_t row, part;        // what the pen holds down
    bool held;                // the pen was down at the last step
    unsigned repeat;          // steps until a held minus or plus counts again
} TouchMenu;

// Pixels x0..x1 - 1 of lines y0..y1 - 1.
static void MenuFill(const TouchMenu *m, int x0, int y0, int x1, int y1, unsigned color)
{
    const uint32_t ink = color * 0x11111111u;
    if (x0 < 0) x0 = 0;
    if (x1 > 256) x1 = 256;
    if (y0 < 0) y0 = 0;
    if (y1 > 192) y1 = 192;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1;) {
            const int tile = x >> 3, end = (tile + 1) * 8 < x1 ? (tile + 1) * 8 : x1;
            volatile uint32_t *w = &m->tile[((y >> 3) * 32 + tile) * 8 + (y & 7)];
            if (end - x == 8) {
                *w = ink;
            } else {
                const uint32_t mask = ((1u << (4 * (end - x))) - 1u) << (4 * (x & 7));
                *w = (*w & ~mask) | (ink & mask);
            }
            x = end;
        }
    }
}

static void MenuBox(const TouchMenu *m, int x, int y, int w, int h, unsigned color)
{
    static const uint8_t in[4] = {4, 2, 1, 1};
    for (int i = 0; i < 4; ++i) {
        MenuFill(m, x + in[i], y + i, x + w - in[i], y + i + 1, color);
        MenuFill(m, x + in[i], y + h - 1 - i, x + w - in[i], y + h - i, color);
    }
    MenuFill(m, x, y + 4, x + w, y + h - 4, color);
}

static unsigned MenuGlyph(const TouchMenu *m, char c, uint16_t rows[kMenuFontRows])
{
    for (unsigned i = 0; i < kMenuFontRows; ++i) rows[i] = 0;
    return m->menu->glyph((uint8_t)c, rows);
}

static int MenuWidth(const TouchMenu *m, const char *text)
{
    uint16_t rows[kMenuFontRows];
    int w = 0;
    for (; *text; ++text) w += (int)MenuGlyph(m, *text, rows);
    return w ? w - 1 : 0;  // without the gap after the last letter
}

static void MenuText(const TouchMenu *m, int x, int y, int size, const char *text, unsigned color)
{
    for (; *text; ++text) {
        uint16_t rows[kMenuFontRows];
        const unsigned width = MenuGlyph(m, *text, rows);
        for (int j = 0; j < kMenuFontRows; ++j)
            for (unsigned i = 0; i < width && i < 16; ++i)
                if (rows[j] >> (15 - i) & 1)
                    MenuFill(m, x + (int)i * size, y + j * size, x + (int)(i + 1) * size, y + (j + 1) * size, color);
        x += (int)width * size;
    }
}

static void MenuShadowText(const TouchMenu *m, int x, int y, int size, const char *text, unsigned color)
{
    MenuText(m, x + size, y + size, size, text, kMenuShade);
    MenuText(m, x, y, size, text, color);
}

typedef struct { int x, y, w, h; } MenuRect;
enum { kMenuRowHigh = 37, kMenuRowPitch = 41, kMenuTop = 28, kMenuFontHigh = 10 };

static inline int MenuRowTop(const TouchMenu *m, unsigned row)
{
    // Fewer rows sit in the middle of the room for four.
    return kMenuTop + (kMenuRowsMost - (int)m->menu->count) * kMenuRowPitch / 2 + (int)row * kMenuRowPitch;
}

static inline MenuRect MenuPart(const TouchMenu *m, unsigned row, unsigned part)
{
    const int y = MenuRowTop(m, row) + 4;
    if (part == kMenuMinus) return (MenuRect){122, y, 30, 29};
    if (part == kMenuPlus) return (MenuRect){214, y, 30, 29};
    if (part == kMenuConsole) return (MenuRect){12, y, 113, 29};
    if (part == kMenuOff) return (MenuRect){131, y, 113, 29};
    return (MenuRect){176, y, 68, 29};
}

static void MenuButton(const TouchMenu *m, MenuRect r, bool down, bool on)
{
    const unsigned light = on ? kMenuOnLight : kMenuLight, dark = on ? kMenuOnDark : kMenuDark;
    MenuBox(m, r.x, r.y, r.w, r.h, kMenuShade);
    MenuBox(m, r.x + 1, r.y + 1, r.w - 2, r.h - 2, down ? dark : light);
    MenuBox(m, r.x + 1, r.y + 2, r.w - 2, r.h - 3, down ? light : dark);
    MenuBox(m, r.x + 1, r.y + 2, r.w - 2, r.h - 4, on ? kMenuOn : kMenuButton);
}

static void MenuCentre(const TouchMenu *m, MenuRect r, const char *text, unsigned color)
{
    MenuShadowText(m, r.x + (r.w - MenuWidth(m, text)) / 2, r.y + (r.h - kMenuFontHigh) / 2, 1, text, color);
}

// A minus or a plus of two-pixel strokes, dim at the end of the range.
static void MenuSign(const TouchMenu *m, unsigned row, unsigned part, bool usable)
{
    const bool down = m->held && m->row == row && m->part == part;
    const MenuRect r = MenuPart(m, row, part);
    MenuButton(m, r, down && usable, false);
    const int x = r.x + r.w / 2, y = r.y + r.h / 2 + (down && usable);
    for (int pass = usable ? 0 : 1; pass < 2; ++pass) {
        const int d = pass ? 0 : 1;
        const unsigned color = !pass ? kMenuShade : usable ? kMenuText : kMenuDim;
        MenuFill(m, x - 6 + d, y - 1 + d, x + 6 + d, y + 1 + d, color);
        if (part == kMenuPlus) MenuFill(m, x - 1 + d, y - 6 + d, x + 1 + d, y + 6 + d, color);
    }
}

static void MenuTextButton(const TouchMenu *m, unsigned row, unsigned part, const char *text, bool on)
{
    const bool down = m->held && m->row == row && m->part == part;
    MenuRect r = MenuPart(m, row, part);
    MenuButton(m, r, down, on);
    r.y += down;
    MenuCentre(m, r, text, kMenuText);
}

// Value rows accept the full signed 16-bit range. Drop the unit if the
// combined label would cover either button.
static void MenuValueText(const TouchMenu *m, int16_t value, const char *unit, char text[24])
{
    unsigned n = 0, v = (unsigned)(value < 0 ? -value : value);
    if (value < 0) text[n++] = '-';
    for (unsigned divisor = 10000; divisor; divisor /= 10)
        if (v >= divisor || divisor == 1) text[n++] = (char)('0' + v / divisor % 10);
    const unsigned end = n;
    if (*unit) text[n++] = ' ';
    while (*unit && n < 23) text[n++] = *unit++;
    text[n] = 0;
    if (*unit || MenuWidth(m, text) >= 60) text[end] = 0;
}

// The buttons of a row, from its present value.
static void MenuControl(const TouchMenu *m, unsigned row)
{
    const SnesDsMenuItem *item = &m->menu->item[row];
    if (item->kind == kSnesDsMenuSwitch) {
        const bool on = item->get();
        MenuTextButton(m, row, kMenuPush, on ? "ON" : "OFF", on);
        return;
    }
    if (item->kind == kSnesDsMenuScreens) {
        MenuTextButton(m, row, kMenuConsole, item->label, false);
        MenuTextButton(m, row, kMenuOff, item->unit, false);
        return;
    }
    const int value = item->get(), top = MenuRowTop(m, row) + 4;
    MenuSign(m, row, kMenuMinus, value > item->least);
    MenuSign(m, row, kMenuPlus, value < item->most);
    const MenuRect r = {153, top, 60, 29};
    MenuFill(m, r.x, r.y, r.x + r.w, r.y + r.h, kMenuPanel);
    if (item->unit) {
        char text[24];
        MenuValueText(m, (int16_t)value, item->unit, text);
        MenuCentre(m, r, text, kMenuText);
        return;
    }
    // Ten bars that grow.
    const int steps = item->most - item->least;
    for (int i = 0; i < 10; ++i) {
        const bool lit = steps > 0 && (value - item->least) * 10 > i * steps;
        const int x = r.x + 6 + 5 * i, high = 5 + i * 3 / 2, base = r.y + 24;
        MenuFill(m, x, base - high, x + 4, base, lit ? kMenuOn : kMenuShade);
    }
}

static void MenuDrawAll(const TouchMenu *m)
{
    MenuFill(m, 0, 0, 256, 192, kMenuBack);
    if (m->menu->background) m->menu->background(m);
    const char *title = m->menu->title;
    MenuShadowText(m, 128 - MenuWidth(m, title), 4, 2, title, kMenuTitle);
    for (unsigned i = 0; i < m->menu->count; ++i) {
        const int y = MenuRowTop(m, i);
        MenuBox(m, 5, y, 246, kMenuRowHigh, kMenuEdge);
        MenuBox(m, 6, y + 1, 244, kMenuRowHigh - 2, kMenuPanel);
        if (m->menu->item[i].kind != kSnesDsMenuScreens)
            MenuShadowText(m, 15, y + (kMenuRowHigh - kMenuFontHigh) / 2, 1, m->menu->item[i].label, kMenuText);
        MenuControl(m, i);
    }
}

// One step of the pen. Returns kMenuConsole or kMenuOff when the pen leaves that
// button, so that the same tap cannot bring the menu back, else kMenuNone.
static unsigned MenuPen(TouchMenu *m, bool down, int px, int py)
{
    enum { kWait = 24, kAgain = 6 };
    const bool first = down && !m->held;
    if (first) {
        m->held = true;
        m->part = kMenuNone;
        for (unsigned i = 0; i < m->menu->count; ++i) {
            static const uint8_t parts[][2] = {
                [kSnesDsMenuSwitch] = {kMenuPush, kMenuPush},
                [kSnesDsMenuValue] = {kMenuMinus, kMenuPlus},
                [kSnesDsMenuScreens] = {kMenuConsole, kMenuOff},
            };
            const uint8_t *const of = parts[m->menu->item[i].kind];
            for (unsigned part = of[0]; part <= of[1]; ++part) {
                const MenuRect r = MenuPart(m, i, part);
                // Two pixels of grace on every side.
                if (px < r.x - 2 || px >= r.x + r.w + 2 || py < r.y - 2 || py >= r.y + r.h + 2) continue;
                m->row = (uint8_t)i;
                m->part = (uint8_t)part;
            }
        }
        m->repeat = kWait;
        if (m->part == kMenuNone) return kMenuNone;
    } else if (!down) {
        if (!m->held) return kMenuNone;
        m->held = false;
        if (m->part != kMenuNone) MenuControl(m, m->row);
        return m->part == kMenuConsole || m->part == kMenuOff ? m->part : kMenuNone;
    } else if (m->part != kMenuMinus && m->part != kMenuPlus) {
        return kMenuNone;
    } else if (--m->repeat) {
        return kMenuNone;
    } else {
        m->repeat = kAgain;
    }
    const SnesDsMenuItem *item = &m->menu->item[m->row];
    if (item->kind == kSnesDsMenuSwitch) {
        item->set(!item->get());
    } else if (item->kind == kSnesDsMenuValue) {
        const int was = item->get(), next = was + (m->part == kMenuPlus ? 1 : -1);
        if (next >= item->least && next <= item->most) item->set(next);
        else if (!first) return kMenuNone;
    }
    MenuControl(m, m->row);
    return kMenuNone;
}
