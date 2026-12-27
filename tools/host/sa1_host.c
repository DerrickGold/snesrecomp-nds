// sa1_host IMAGE FRAMES MODE SLICE ROUTE OUT [MAIN.so SA1.so]: the console of arm9/sa1 on a PC.
// Writes one line per frame in the format of the reference replay (frames91) to OUT, the
// picture digests to OUT.scan, and to OUT.wram the digest of work RAM that the headless DS
// runner takes at each frame (--guest-wram), so that all can be compared with a DS run.
// The port's tables and pad are linked in: sa1_host_game() names them.
#include "snesds_sa1.h"
#include "follow.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern SnesDsSA1Game *sa1_host_game(void);
static uint8_t rom[8 << 20];

int main(int argc, char **argv) {
    if (argc < 7) return 2;
    SnesDsSA1Game *game = sa1_host_game();
    FILE *in = fopen(argv[1], "rb");
    if (!in) return 3;
    game->rom = rom, game->rom_bytes = (uint32_t)fread(rom, 1, sizeof rom, in);
    fclose(in);
    const unsigned frames = (unsigned)atoi(argv[2]);
    SnesDsSA1Options options = {(uint32_t)strtoul(argv[3], NULL, 0), (uint32_t)atoi(argv[4]), (uint32_t)atoi(argv[5])};
    if (options.mode & SNESDS_SA1_COMPILED) {
        if (argc != 9 || !f_load_pair(game->compiled, argv[7], argv[8], false)) return 4;
    } else if (argc != 7) {
        return 2;
    }
    char name[1024];
    snprintf(name, sizeof name, "%s.scan", argv[6]);
    FILE *out = fopen(argv[6], "w"), *scan = fopen(name, "w");
    snprintf(name, sizeof name, "%s.wram", argv[6]);
    FILE *wram = fopen(name, "w");
    if (!out || !scan || !wram) return 5;
    SnesDsSA1Counters c;
    int code = 0;
    if (!SnesDs_SA1Start(game, &options)) code = 6;
    while (!code && SnesDs_SA1Frames() < frames) {
        if (!SnesDs_SA1Frame()) { code = 7; break; }
        SnesDsSA1Digest d;
        SnesDs_SA1Digest(&d);
        fprintf(out, "%u %016llx %016llx %016llx %llu %llu %llu %llu %llu %llu %llu %llu %06x %06x\n", d.frame, (unsigned long long)d.iram,
                (unsigned long long)d.bwram, (unsigned long long)d.wram, (unsigned long long)d.clock, (unsigned long long)d.instructions[0],
                (unsigned long long)d.instructions[1], (unsigned long long)d.transferred[0], (unsigned long long)d.transferred[1],
                (unsigned long long)d.conflicts, (unsigned long long)d.dma_bytes, (unsigned long long)d.hd_bytes, d.pc[0], d.pc[1]);
        fprintf(scan, "%u,%u,%08x\n", d.frame, d.lit, d.picture);
        unsigned long long hash = 14695981039346656037ull;
        const uint8_t *work = SnesDs_SA1WorkRam();
        for (unsigned i = 0; i < 131072; ++i) hash = (hash ^ work[i]) * 1099511628211ull;
        fprintf(wram, "%016llx\n", hash);
    }
    if (getenv("SA1_HOST_MEMORY")) { // work RAM of the last frame, to compare bytes with a DS run
        FILE *memory = fopen(getenv("SA1_HOST_MEMORY"), "wb");
        if (memory) fwrite(SnesDs_SA1WorkRam(), 1, 131072, memory), fclose(memory);
    }
    SnesDs_SA1Count(&c);
    fprintf(stderr, "frames %u stop %u owner %u pc %06x status %u last %06x events %016llx\n", SnesDs_SA1Frames(), c.stop, c.fault_owner, c.fault_pc,
            c.fault_status, c.fault_address, (unsigned long long)c.events);
    for (unsigned n = 0; n < 2; ++n)
        fprintf(stderr, "cpu %u skipped %llu parks %llu compiled %llu alone %llu templates %llu starts %llu\n", n, (unsigned long long)c.skipped_instructions[n],
                (unsigned long long)c.parks[n], (unsigned long long)c.compiled[n], (unsigned long long)c.alone[n], (unsigned long long)c.templates[n], (unsigned long long)c.starts[n]);
    fprintf(stderr, "blocks %llu %llu variants %llu %llu refused %llu %llu\n", (unsigned long long)c.blocks[0], (unsigned long long)c.blocks[1],
            (unsigned long long)c.variants[0], (unsigned long long)c.variants[1], (unsigned long long)c.refused[0], (unsigned long long)c.refused[1]);
    fprintf(stderr, "windows %llu bursts %llu bytes %llu instructions %llu jumps %llu\n", (unsigned long long)c.windows, (unsigned long long)c.bursts,
            (unsigned long long)c.burst_bytes, (unsigned long long)c.burst_instructions, (unsigned long long)c.jumps);
    return code;
}
