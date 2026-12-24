// The ROM that a cartridge starts with. tools/rom_open_test.c runs this on the
// host.
#pragma once
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "snesrecomp/game.h"
#include "snesds.h"
#include "rom_verify.h"

#ifdef SNESRECOMP_HAS_ROM_IDENTITY
// Weak, for code from a compiler that did not write it yet. Packaging reads
// the same object (cmd/snesds/romidentity.go).
extern const SrRomIdentity g_sr_rom_identity __attribute__((weak));
#endif

// The ROM that a program takes from a card, as the SHA-256 of a file without a
// copier header. Its code says that (rom_identity.h), Super FX code does on
// its own, and external_rom_sha256 did for compilers that wrote neither. Each
// may be NULL. False if two of them differ: no ROM is right for both.
static bool ExpectedRom(const char *code, const char *superfx, const char *game, const char **expected)
{
    const char *const all[] = {code, superfx, game};
    *expected = NULL;
    for (unsigned i = 0; i < sizeof all / sizeof *all; ++i) {
        if (!all[i]) continue;
        if (*expected && strcmp(*expected, all[i])) return false;
        *expected = all[i];
    }
    return true;
}

static FILE *OpenRom(const SnesDsGame *game, const char **path,
                     char adjacent[kSnesDsLaunchPathCapacity])
{
    const char *code = NULL, *superfx = NULL, *expected;
#ifdef SNESRECOMP_HAS_ROM_IDENTITY
    if (&g_sr_rom_identity) code = g_sr_rom_identity.sha256;
#endif
#if SNESRECOMP_SUPERFX
    if (game->gsu) {
        superfx = game->gsu->program ? game->gsu->program->image_sha256 : NULL;
        if (!superfx) {
            printf("Super FX program mismatch\n");
            return NULL;
        }
    }
#endif
    if (!ExpectedRom(code, superfx, game->external_rom_sha256, &expected)) {
        printf("The game and its code name different ROMs\n");
        return NULL;
    }
    *path = "nitro:/rom.sfc";
    FILE *file = fopen(*path, "rb");
    if (file) {
#if SNESRECOMP_SUPERFX
        if (game->gsu && !VerifyRom(file, expected, game->loading_rom)) {
            printf("Super FX ROM mismatch\n");
            fclose(file);
            return NULL;
        }
#endif
        return file;
    }
    // Known code takes its ROM from a card even if the game names no path.
    const char *const external = game->external_rom ? game->external_rom : expected ? "fat:/rom.sfc" : NULL;
    if (!external) {
        printf("Missing %s\n", *path);
        return NULL;
    }

    *path = external;
    if (!fatInit(2, false)) {
        printf("DLDI mount failed. Place the retail ROM at %s\n", *path);
        return NULL;
    }
    if (game->launch_path) {
        const char *directory_end = strrchr(game->launch_path, '/') + 1;
        const char *name = strrchr(external, '/');
        name = name ? name + 1 : external;
        const int length = snprintf(adjacent, kSnesDsLaunchPathCapacity, "%.*s%s",
                                    (int)(directory_end - game->launch_path), game->launch_path, name);
        if (length >= 0 && length < kSnesDsLaunchPathCapacity) {
            file = fopen(adjacent, "rb");
            if (file || errno != ENOENT) *path = adjacent;
        }
    }
    if (!file && *path == external) file = fopen(*path, "rb");
    if (!file) {
        printf("Cannot open %s\n", *path);
        return NULL;
    }
    if (!VerifyRom(file, expected, game->loading_rom)) {
        printf("ROM mismatch. Use the matching headerless ROM at %s\n", *path);
        fclose(file);
        return NULL;
    }
    printf("Using external ROM %s\n", *path);
    return file;
}
