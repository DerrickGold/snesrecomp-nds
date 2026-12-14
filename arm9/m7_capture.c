// One fixed-size append per button edge. Only the main loop touches FAT.
// The VBlank handler remains live to rearm display DMA during the write.
#if SNESDS_M7_CAPTURE
#include <nds.h>
#include <fat.h>
#include <stdio.h>
#include <string.h>
#include "snesds.h"
#include "m7_capture.h"
#include "stats.h"

#ifndef SNESDS_M7_HISTORY
#define SNESDS_M7_HISTORY 150
#endif
static M7Frame history[SNESDS_M7_HISTORY] __attribute__((aligned(32)));
static unsigned cursor, count, saved;
static volatile bool frozen;
static uint32_t held;

M7Frame *SnesDs_M7Record(void)
{
    if (frozen) return NULL;
    M7Frame *f = &history[cursor];
    if (++cursor == SNESDS_M7_HISTORY) cursor = 0;
    if (count < SNESDS_M7_HISTORY) ++count;
    f->keys = held;
    return f;
}

static FILE *OpenCapture(const char *launch_path)
{
    static const char name[] = "snesds-m7.bin";
    if (!fatInit(2, false)) return NULL;
    const char *slash = launch_path ? strrchr(launch_path, '/') : NULL;
    if (slash) {
        char path[kSnesDsLaunchPathCapacity];
        int n = snprintf(path, sizeof path, "%.*s%s", (int)(slash + 1 - launch_path), launch_path, name);
        if (n > 0 && (size_t)n < sizeof path) {
            FILE *file = fopen(path, "ab");
            if (file) return file;
        }
    }
    return fopen(isDSiMode() ? "sd:/snesds-m7.bin" : "fat:/snesds-m7.bin", "ab");
}

static bool Append(const char *launch_path, bool image)
{
    if (!count) return false;
    FILE *file = OpenCapture(launch_path);
    if (!file) return false;
    // Two contiguous writes in chronological order, regardless of wrap.
    const unsigned start = count == SNESDS_M7_HISTORY ? cursor : 0;
    const unsigned n = count - start;
    const uint32_t header[8] = {0x5344374d, 0x31474f4c, sizeof(M7Frame), count,
                                saved + 1, history[start].vblank, held, image ? 256 * 192 * 2 : 0};
    const uint32_t footer[2] = {0x444e374d, saved + 1};
    bool ok = fwrite(header, sizeof header, 1, file) == 1 &&
              fwrite(history + start, sizeof *history, n, file) == n &&
              (!start || fwrite(history, sizeof *history, start, file) == start);
    // With capture frozen, bank D holds the full image at the marker.
    // Stage two rows at a time so DLDI only ever sees main RAM.
    if (ok && image) {
        static uint16_t rows[512] __attribute__((aligned(32)));
        for (unsigned y = 0; ok && y < 192; y += 2) {
            memcpy(rows, (const uint16_t *)VRAM_D + y * 256, sizeof rows);
            ok = fwrite(rows, sizeof rows, 1, file) == 1;
        }
    }
    if (ok) ok = fwrite(footer, sizeof footer, 1, file) == 1;
    if (fclose(file) != 0) ok = false;
    return ok;
}

uint32_t SnesDs_M7Keys(uint32_t keys, const char *launch_path)
{
    const uint32_t combo = KEY_L | KEY_R | KEY_SELECT;
    const bool chord = (keys & combo) == combo;
    held = keys;
    bool pressed = chord;
#if SNESDS_M7_CAPTURE_X
    pressed |= (keys & KEY_X) != 0;
    keys &= ~KEY_X;
#endif
    static bool previous;
    if (pressed && !previous) {
        // No IRQ can still be writing a slot when control is in main.
        frozen = true;
        __asm__ volatile ("" ::: "memory");
#if !SNESDS_VIDEO_M7_KEEP_PRIORITY
        SnesDs_M7RestorePriority();
#endif
        const bool armed = SnesDs_M7DisplayArmed();
        SnesDs_M7Status("Writing", saved + 1);
        if (armed) swiWaitForVBlank();
        if (Append(launch_path, armed && !(REG_DISPCAPCNT & DCAP_ENABLE)))
            SnesDs_M7Status("Saved", ++saved);
        else SnesDs_M7Status("Failed", saved + 1);
        __asm__ volatile ("" ::: "memory");
        frozen = false;
    }
    previous = pressed;
    return chord ? keys & ~combo : keys;
}
#endif
