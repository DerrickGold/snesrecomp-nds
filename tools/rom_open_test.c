// Runs OpenRom on the host, with a folder in place of the cartridge and the card.
// -DROM_A links code that was made from the ROM that has the text "the ROM".
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "snesrecomp/game.h"
#include "snesds.h"

#define A "370c4e5d59507d6dfa484eb6b2e365ecf9b24c37eda76e3b28331cde84508b08"
#define B "ae448ac86c4e8e4dec645729708ef41873ae79c6dff84eff73360989487f08e5"

static char root[512];
static bool card = true;
static bool fatInit(int pages, bool set_root) { (void)pages, (void)set_root; return card; }
static FILE *Open(const char *path, const char *mode)
{
    char real[2048];
    const char *rest = strstr(path, ":/");
    assert(rest);
    snprintf(real, sizeof real, "%s/%.*s/%s", root, (int)(rest - path), path, rest + 2);
    return fopen(real, mode);
}
#define fopen Open
#include "../arm9/rom_open.h"

#if defined(ROM_A) && defined(SNESRECOMP_HAS_ROM_IDENTITY)
const SrRomIdentity g_sr_rom_identity = {1, 7, 0, A};
enum { kCode = 1 };
#else
enum { kCode = 0 };
#endif

static void Put(const char *path, const char *text)
{
    char real[2048];
    snprintf(real, sizeof real, "%s/%s", root, path);
    if (!text) { unlink(real); return; }
#undef fopen
    FILE *f = fopen(real, "wb");
#define fopen Open
    assert(f && fputs(text, f) >= 0 && !fclose(f));
}

// The file beside the cartridge is a link to itself, which nothing can open.
static bool broken;

// What OpenRom gives the runtime, with these files. NULL if it stops.
static const char *Start(const SnesDsGame *game, const char *inside, const char *named, const char *plain, const char *beside)
{
    static char text[64];
    Put("nitro/rom.sfc", inside);
    Put("fat/game.sfc", named);
    Put("fat/rom.sfc", plain);
    Put("fat/games/rom.sfc", beside);
    if (broken) {
        char link[1024];
        snprintf(link, sizeof link, "%s/fat/games/rom.sfc", root);
        assert(!symlink("rom.sfc", link));
    }
    const char *path;
    char adjacent[kSnesDsLaunchPathCapacity];
    FILE *f = OpenRom(game, &path, adjacent);
    if (!f) return NULL;
    text[fread(text, 1, sizeof text - 1, f)] = 0;
    fclose(f);
    // The page cache opens the file again by this path.
    char again[sizeof text];
    assert((f = fopen(path, "rb")));
    again[fread(again, 1, sizeof again - 1, f)] = 0;
    fclose(f);
    assert(!strcmp(again, text));
    return text;
}
static bool Is(const char *got, const char *want) { return want ? got && !strcmp(got, want) : !got; }

int main(void)
{
    static const char a[] = "the ROM", b[] = "another", headered[] = "headthe ROM";
    snprintf(root, sizeof root, "%s/snesds-open.XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    assert(mkdtemp(root));
    static const char *const folders[] = {"nitro", "fat/games", "fat"};
    char path[1024];
    for (int i = 2; i >= 0; --i) {
        snprintf(path, sizeof path, "%s/%s", root, folders[i]);
        assert(!mkdir(path, 0700));
    }

    // The game names nothing. Code that says its ROM still gets it from the card.
    const SnesDsGame plain = {0};
    assert(Is(Start(&plain, a, NULL, NULL, NULL), a));
    assert(Is(Start(&plain, NULL, NULL, a, NULL), kCode ? a : NULL));
    assert(Is(Start(&plain, NULL, NULL, b, NULL), NULL));
    assert(Is(Start(&plain, NULL, NULL, headered, NULL), NULL));
    assert(Is(Start(&plain, NULL, a, NULL, NULL), NULL));
    card = false;
    assert(Is(Start(&plain, NULL, NULL, a, NULL), NULL));
    card = true;

    // Its own folder goes first, and a wrong file there is not passed over.
    const SnesDsGame launched = {.launch_path = "fat:/games/game.nds"};
    assert(Is(Start(&launched, NULL, NULL, b, a), kCode ? a : NULL));
    assert(Is(Start(&launched, NULL, NULL, a, b), NULL));
    assert(Is(Start(&launched, NULL, NULL, a, NULL), kCode ? a : NULL));
    broken = true;
    assert(Is(Start(&launched, NULL, NULL, a, NULL), NULL));
    broken = false;

    // The path of the game, without and with a hash of its own.
    const SnesDsGame named = {.external_rom = "fat:/game.sfc"};
    assert(Is(Start(&named, NULL, a, b, NULL), kCode ? a : NULL));
    assert(Is(Start(&named, NULL, b, a, NULL), NULL));
    assert(Is(Start(&named, NULL, NULL, a, NULL), NULL));
    const SnesDsGame hashed = {.external_rom = "fat:/game.sfc", .external_rom_sha256 = A};
    assert(Is(Start(&hashed, NULL, a, NULL, NULL), a));
    assert(Is(Start(&hashed, NULL, b, NULL, NULL), NULL));
    const SnesDsGame hash_only = {.external_rom_sha256 = A};
    assert(Is(Start(&hash_only, NULL, NULL, a, NULL), a));

    // A game that names another ROM than its code, wherever the ROM is.
    const SnesDsGame other = {.external_rom = "fat:/game.sfc", .external_rom_sha256 = B};
    assert(Is(Start(&other, NULL, a, NULL, NULL), NULL));
    assert(Is(Start(&other, NULL, b, NULL, NULL), kCode ? NULL : b));
    assert(Is(Start(&other, a, NULL, NULL, NULL), kCode ? NULL : a));

#if SNESRECOMP_SUPERFX
    // Super FX code compares the ROM inside the cartridge too.
    const SrGsuProgram program_a = {.image_sha256 = A}, program_b = {.image_sha256 = B}, none = {0};
    const SnesDsGsu gsu_a = {.program = &program_a}, gsu_b = {.program = &program_b}, unnamed = {.program = &none}, missing = {0};
    const SnesDsGame fx = {.gsu = &gsu_a}, fx_b = {.gsu = &gsu_b}, fx_unnamed = {.gsu = &unnamed}, fx_missing = {.gsu = &missing};
    const SnesDsGame fx_other = {.gsu = &gsu_a, .external_rom_sha256 = B};
    assert(Is(Start(&fx, a, NULL, NULL, NULL), a));
    assert(Is(Start(&fx, b, NULL, NULL, NULL), NULL));
    assert(Is(Start(&fx, headered, NULL, NULL, NULL), NULL));
    assert(Is(Start(&fx, NULL, NULL, a, NULL), a));
    assert(Is(Start(&fx, NULL, NULL, b, NULL), NULL));
    assert(Is(Start(&fx_b, b, NULL, NULL, NULL), kCode ? NULL : b));
    assert(Is(Start(&fx_b, a, NULL, NULL, NULL), NULL));
    assert(Is(Start(&fx_other, a, NULL, NULL, NULL), NULL));
    assert(Is(Start(&fx_unnamed, a, NULL, NULL, NULL), NULL));
    assert(Is(Start(&fx_missing, a, NULL, NULL, NULL), NULL));
#endif

    Start(&plain, NULL, NULL, NULL, NULL);
    for (int i = 0; i < 3; ++i) {
        snprintf(path, sizeof path, "%s/%s", root, folders[i]);
        assert(!rmdir(path));
    }
    assert(!rmdir(root));
    fprintf(stderr, "ROM of the cartridge passed, code %s its ROM\n", kCode ? "names" : "does not name");
}
