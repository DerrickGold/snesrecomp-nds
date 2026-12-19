// A menu on the bottom screen, worked with the pen (touch_menu.c). With
// -DSNESDS_TOUCH_MENU=1 a game passes one in SnesDsGame.menu. It takes the place
// of the text console. A row can show the console or turn the screen off until
// the next tap. An error brings the console back by itself.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifndef SNESDS_TOUCH_MENU
#define SNESDS_TOUCH_MENU 0
#endif
#if SNESDS_TOUCH_MENU && SNESDS_VIDEO_DUAL_SCREEN
#error The touch menu and dual-screen renderer both require the bottom screen
#endif

enum {
    kSnesDsMenuSwitch,  // ON or OFF: get returns 0 or 1
    kSnesDsMenuValue,   // minus, the value with its unit (or bars without one), plus
    kSnesDsMenuScreens,  // two buttons: label shows the text console, unit turns the screen off
};
typedef struct SnesDsMenuItem {
    const char *label;
    uint8_t kind;
    int16_t least, most;
    const char *unit;
    int (*get)(void);  // get and set: for a switch and a value
    void (*set)(int value);
} SnesDsMenuItem;
// Valid only for the duration of the background callback.
typedef struct SnesDsMenuCanvas SnesDsMenuCanvas;
typedef enum { kSnesDsMenuAccent, kSnesDsMenuHighlight } SnesDsMenuInk;

typedef struct SnesDsMenu {
    const char *title;
    const SnesDsMenuItem *item;
    unsigned count;  // at most four
    // The font: fills 12 rows, leftmost pixel in the top bit, and returns the
    // width with its gap (at most 16). NULL: the console's 8 x 8 letters.
    unsigned (*glyph)(uint8_t character, uint16_t rows[12]);
    // Optional. Called once on open, after the background fill and before
    // the title and controls. The highlight uses the menu's text colour.
    void (*background)(const SnesDsMenuCanvas *canvas);
    uint16_t accent_rgb15;
} SnesDsMenu;

#if SNESDS_TOUCH_MENU
// Coordinates outside the 256 x 192 menu are ignored.
void SnesDs_MenuPixel(const SnesDsMenuCanvas *canvas, int x, int y, SnesDsMenuInk ink);
void SnesDs_MenuOpen(const SnesDsMenu *menu);
// Once per frame, after scanKeys.
void SnesDs_MenuFrame(void);
// Shows the console for good, for an error message.
void SnesDs_MenuClose(void);
#else
static inline void SnesDs_MenuPixel(const SnesDsMenuCanvas *canvas, int x, int y, SnesDsMenuInk ink)
{
    (void)canvas; (void)x; (void)y; (void)ink;
}
static inline void SnesDs_MenuOpen(const SnesDsMenu *menu) { (void)menu; }
static inline void SnesDs_MenuFrame(void) {}
static inline void SnesDs_MenuClose(void) {}
#endif

// With -DSNESDS_DSP_MIX_GUARD=1 the ARM7 applies a volume step from 0
// (muted) to kSnesDsVolumeMost (default). It may be set before SnesDs_Run.
// Otherwise SetVolume has no effect and Volume returns kSnesDsVolumeMost.
enum { kSnesDsVolumeMost = 10 };
int SnesDs_Volume(void);
void SnesDs_SetVolume(int step);
