#pragma once

#if SNESDS_M7_CAPTURE
#include <stdbool.h>
#include <stdint.h>

// Append-only extension. The file header supplies the stride, so the
// original offsets and existing markers on a card remain usable.
typedef struct {
    uint32_t kind, exmem, expected, observed;
    uint32_t fixed[4], split[4]; // ARM7 checks, misses, ARM9 checks, misses
    uint32_t held[2], late[2];
} M7Probe;

typedef struct {
    uint32_t vblank, commit, flags, entry, published, exit, dma, display;
    uint32_t bg3cnt, first, end, layout, staged_errors, tick, sampled, keys; // high half of bg3cnt = master brightness
    struct {
        uint32_t ab, cd, x, y;
        uint16_t pixels[4];
    } row[192];
    M7Probe probe;
} M7Frame;
_Static_assert(sizeof(M7Frame) == 4736, "update the Mode 7 trace format");

enum {
    M7_AFFINE = 1, M7_STEPS = 2, M7_VRAM = 4, M7_PENDING = 8,
    M7_PIXELS = 16, M7_COMMIT = 32, M7_LATE = 64, M7_TABLE = 128,
    M7_CHECKED = 256, M7_SHORT = 512, M7_SPLIT = 1024, M7_AB = 2048
};

M7Frame *SnesDs_M7Record(void);
bool SnesDs_M7DisplayArmed(void);
#if !SNESDS_VIDEO_M7_KEEP_PRIORITY
void SnesDs_M7RestorePriority(void);
#endif
uint32_t SnesDs_M7Keys(uint32_t keys, const char *launch_path);
#endif
