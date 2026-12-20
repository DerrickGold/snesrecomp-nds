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
typedef unsigned (*SnesDsTextIndex)(unsigned layer, unsigned index);
typedef struct {
    SnesDsView main, sub;
    SnesDsPanelDraw panel;
    uint8_t panel_key;
    bool bands;  // Request the two preconfigured crops immediately on single LCD.
    // Optional pure permutation of Mode 0 cells within a 32-cell row, and
    // horizontal placement for first-field objects. Both work on either layout.
    SnesDsTextIndex text_index;
    int (*object_x)(unsigned slot, int x, int size, unsigned name);
} SnesDsViews;

// Called once before capture. Return false for single LCD scanout.
bool SnesDs_SplitViews(SnesDsViews *views);

// Stop both LCD streams and restore the sub console before a fatal report.
void SnesDs_VideoHalt(void);
