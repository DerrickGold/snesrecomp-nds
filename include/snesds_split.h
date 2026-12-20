#pragma once
#include <stdbool.h>
#include <stdint.h>

// Opt-in tiled scanout. Both viewports have the native width and share
// the same source VRAM. The port chooses their vertical extents.
typedef struct {
    uint8_t first, rows;
    // Optional native-size projection. Place the captured rows at top,
    // pin overlay text layers to y=0 and generate additional affine rows.
    // Layer masks use source indices. The extension writes PA, PC, X, Y
    // in the first four words of each row. The last word is reserved.
    // lead reveals extra text rows preceding the captured band.
    uint8_t top, lead, overlay, hide;
    // Independent LCD offsets for pinned text and the colour window.
    uint8_t overlay_y, window_y, above_count;
    void (*extend)(uint32_t out[][5], unsigned count, const uint32_t source[][5]);
    // Optional native-size OBJ placement relative to the first source row.
    int (*object_y)(int x, int origin, int size, unsigned name);
    // Optional filter for native objects entering the top margin. Called
    // only for slots below above_count. pos and name are raw OAM words.
    bool (*above)(unsigned slot, unsigned pos, int size, unsigned name);
} SnesDsView;
// Optional static sub display. Draw only on entry or a key change, during
// VBlank. Map is 32x24. Tiles 0..95 are the console's ASCII font (32..127),
// tiles 128..511 are writable 4bpp characters, and the palette has 256 entries.
typedef void (*SnesDsPanelDraw)(unsigned key, volatile uint16_t *map,
                                 volatile uint32_t *tiles, volatile uint16_t *palette);
// Override sub scanout without disturbing the top viewport. The port
// handles the touch that dismisses either state. Halts always wake the LCD.
enum { kSnesDsSubNormal, kSnesDsSubDebug, kSnesDsSubOff };
// Optional decoration for paired native 64x64 text layers sharing one
// source. prepare runs before publication. The source map and characters
// remain unmodified. upload runs only for changed resources in VBlank.
// Draw into unused cells/characters of the paired layout. The page at
// 40 KiB reserves its first 256 bytes for affine fill and ends at 42 KiB.
// The extended palette pointers address slots 1 and 2 by DS layer number.
// Use only entries outside the converted source palettes.
typedef struct {
    volatile uint16_t *map1, *map2, *page, *palette1, *palette2;
    volatile uint32_t *tiles;
} SnesDsTextTarget;
typedef struct {
    unsigned (*prepare)(unsigned key, bool reset, const uint16_t *map, const uint32_t *tiles);
    void (*upload)(unsigned changes, const SnesDsTextTarget *target);
    // Narrow [y,end) to the next boundary and adjust BG2CNT, scrolls
    // and visible layer bits. Scrolls initially use the normal HUD shift.
    unsigned (*run)(unsigned key, unsigned engine, unsigned y, unsigned end,
                    uint32_t header[4], unsigned *mask);
} SnesDsTextEffect;
// Query changes to the current shared source or reserved destinations.
// Map offsets are 16-bit cells, tile offsets are 64-byte characters.
bool SnesDs_TextMapChanged(unsigned start, unsigned count);
bool SnesDs_TextTilesChanged(unsigned start, unsigned count);
typedef unsigned (*SnesDsTextIndex)(unsigned layer, unsigned index);
typedef struct {
    SnesDsView main, sub;
    SnesDsPanelDraw panel;
    uint8_t panel_key, system_panel;
    bool bands;  // Request the two preconfigured crops immediately on single LCD.
    // Optional pure permutation of Mode 0 cells within a 32-cell row, and
    // horizontal placement for first-field objects. Both work on either layout.
    SnesDsTextIndex text_index;
    const SnesDsTextEffect *effect;
    unsigned effect_key;
    int (*object_x)(unsigned slot, int x, int size, unsigned name);
} SnesDsViews;

// Called once before capture. Return false for single LCD scanout.
bool SnesDs_SplitViews(SnesDsViews *views);

// From SplitViews only. Try one synchronous page fill while a prepared
// frame waits for VBlank. False means unavailable or too little time.
bool SnesDs_TryPrefetchRom(uint32_t offset);

// Stop both LCD streams and restore the sub console before a fatal report.
bool SnesDs_VideoHalt(void);  // true on the first halt
