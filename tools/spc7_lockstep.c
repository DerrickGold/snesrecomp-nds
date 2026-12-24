// Host test: the ARM7's lean SPC700 interpreter (snesds/arm7/spc7_core.inc) against the shared
// one (runtime/src/snes/spc.c), one instruction at a time, comparing registers, flags,
// cycles and all 64 KB of ARAM. Run by snesds/tools/spc7_lockstep.sh.
//   spc7_lockstep [ARAM.bin]: random programs (every opcode), then the sound driver from
//   the ARAM image (build/spc/aram.bin: ROM-derived, never committed) if given.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct Side { uint8_t ram[0x10000]; uint8_t dsp[128], adr, in[6]; uint8_t cnt[3]; } Side;
static Side s_side[2];
static Side *s_cur;
static uint64_t s_now;  // cycle of the opcode being run (shared side)

static uint8_t IoRead(uint32_t a);
static void IoWrite(uint32_t a, uint8_t v);
static bool s_rom_readable;
static uint8_t s_hidden[0x40];

#define SPC_HOST_ACCESSORS "spc7_lockstep_access.h"
#include "spc.c"
#define SPC7_RAM (s_cur->ram)
#include "spc7_core.inc"
#define ARM7_UPLOAD
#include "spc7_ipl.inc"
#undef ARM7_UPLOAD

// A deterministic I/O model, the same for both sides: timer counters tick from the cycle,
// ports change with the cycle.
static uint64_t Now(void) { return s_cur == &s_side[0] ? s_now : s_t; }
static uint8_t IoRead(uint32_t a)
{
    const uint64_t t = Now();
    switch (a) {
    case 0xf2: return s_cur->adr;
    case 0xf3: return s_cur->dsp[s_cur->adr & 0x7f];
    case 0xf4: case 0xf5: case 0xf6: case 0xf7: return (uint8_t)((t >> 9) * 7u + a);
    case 0xf8: case 0xf9: return s_cur->in[a - 0xf4];
    case 0xfd: case 0xfe: case 0xff: return (uint8_t)((t >> 11) & 15u);
    default: return 0;
    }
}
static void IoWrite(uint32_t a, uint8_t v)
{
    if (a == 0xf2) s_cur->adr = v;
    else if (a == 0xf3 && s_cur->adr < 0x80) s_cur->dsp[s_cur->adr] = v;
    else if (a == 0xf8 || a == 0xf9) s_cur->in[a - 0xf4] = v;
    s_cur->ram[a] = v;
}

#include "spc700_cycles.h"

static Spc s_a;
static Cpu7 s_b;

static uint8_t Psw(const Spc *p)
{
    return (uint8_t)(p->c | p->z << 1 | p->i << 2 | p->h << 3 | p->b << 4 | p->p << 5 | p->v << 6 | p->n << 7);
}
static uint8_t Psw7(const Cpu7 *p)
{
    return (uint8_t)(p->c | (p->zv == 0) << 1 | p->i << 2 | p->h << 3 | p->b << 4 | p->p << 5 | p->v << 6 | (p->nv & 0x80));
}

static void Load(const uint8_t *ram, uint16_t pc, uint8_t sp, uint8_t psw, uint8_t a, uint8_t x, uint8_t y)
{
    for (int i = 0; i < 2; ++i) memcpy(s_side[i].ram, ram, 0x10000), memset(s_side[i].dsp, 0, 128), s_side[i].adr = 0;
    memset(&s_a, 0, sizeof s_a);
    s_a.pc = pc; s_a.sp = sp; s_a.a = a; s_a.x = x; s_a.y = y;
    s_a.c = psw & 1; s_a.z = psw >> 1 & 1; s_a.i = psw >> 2 & 1; s_a.h = psw >> 3 & 1;
    s_a.b = psw >> 4 & 1; s_a.p = psw >> 5 & 1; s_a.v = psw >> 6 & 1; s_a.n = psw >> 7;
    memset(&s_b, 0, sizeof s_b);
    s_b.pc = pc; s_b.sp = sp; s_b.a = a; s_b.x = x; s_b.y = y;
    s_b.c = psw & 1; s_b.zv = !(psw & 2); s_b.i = psw >> 2 & 1; s_b.h = psw >> 3 & 1;
    s_b.b = psw >> 4 & 1; s_b.p = psw >> 5 & 1; s_b.v = psw >> 6 & 1; s_b.nv = psw & 0x80;
}

static uint64_t s_steps;
static int Step(void)  // 0 ok, 1 stopped, -1 mismatch
{
    const uint16_t pc0 = s_a.pc; const uint8_t op = s_side[0].ram[pc0];
    s_cur = &s_side[0];
    const int ca = spc_runOpcode(&s_a);
    s_cur = &s_side[1];
    const uint32_t cb = Spc7f_Run(&s_b, s_side[1].ram, s_now, 1, UINT32_MAX, NULL);
    if (s_a.stopped && s_b.stopped) return 1;
    const bool regs = s_a.pc == s_b.pc && s_a.a == s_b.a && s_a.x == s_b.x && s_a.y == s_b.y &&
                      s_a.sp == s_b.sp && Psw(&s_a) == Psw7(&s_b);
    const bool mem = memcmp(s_side[0].ram, s_side[1].ram, 0x10000) == 0;
    if (!regs || !mem || (uint32_t)ca != cb) {
        printf("MISMATCH after %llu steps: op %02x at %04x  cycles %d/%u\n", (unsigned long long)s_steps, op, pc0, ca, cb);
        printf("  shared pc %04x a %02x x %02x y %02x sp %02x psw %02x\n", s_a.pc, s_a.a, s_a.x, s_a.y, s_a.sp, Psw(&s_a));
        printf("  lean   pc %04x a %02x x %02x y %02x sp %02x psw %02x\n", s_b.pc, s_b.a, s_b.x, s_b.y, s_b.sp, Psw7(&s_b));
        for (int i = 0; i < 0x10000 && !mem; ++i)
            if (s_side[0].ram[i] != s_side[1].ram[i]) { printf("  ram %04x %02x/%02x\n", i, s_side[0].ram[i], s_side[1].ram[i]); break; }
        return -1;
    }
    s_now += ca;
    ++s_steps;
    return 0;
}

static uint32_t s_rng = 12345;
static uint8_t Rnd(void) { s_rng = s_rng * 1103515245u + 12345u; return (uint8_t)(s_rng >> 16); }

// MOV A,#$12 (two cycles), NOP (two cycles), MOV A,#$34.
// The upload must return one cycle into NOP, with the next opcode still due at 4.
static bool UploadStopBoundary(void)
{
    Side *side = &s_side[1];
    s_cur = side;
    memset(side, 0, sizeof *side);
    static const uint8_t program[] = {0xe8, 0x12, 0x00, 0xe8, 0x34};
    memcpy(side->ram + 0x200, program, sizeof program);
    Cpu7 cpu = {.pc = 0x200};
    uint32_t elapsed = 32;
    const uint32_t next_op = Spc7f_Run(&cpu, side->ram, 0, 32, 0x203, &elapsed);
    if (elapsed != 3 || next_op != 4 || cpu.pc != 0x203 || cpu.a != 0x12) return false;

    // The PC after an opcode may wrap across $FFFF.
    side->ram[0xffff] = 0;
    cpu.pc = 0xffff;
    elapsed = 32;
    return Spc7f_Run(&cpu, side->ram, 0, 32, 0, &elapsed) == 2 &&
           elapsed == 1 && cpu.pc == 0;
}

// The lean core against the documented cycles, not only against the shared core.
// Each conditional branch has to go both ways.
static bool DocumentedCycles(void)
{
    static const uint8_t operands[] = {0, 1, 0xff};
    Side *side = &s_side[1];
    unsigned wrong = 0;
    s_cur = side;
    for (unsigned op = 0; op < 256; ++op) {
        const unsigned bytes = spc700_branch_bytes(op);
        unsigned seen = 0;
        if (op == 0xef || op == 0xff) continue;  // SLEEP and STOP use up the slice
        for (unsigned state = 0; state < 12; ++state) {
            memset(side, 0, sizeof *side);
            side->ram[0x200] = (uint8_t)op;
            side->ram[0x201] = side->ram[0x202] = 0x10;
            side->ram[0x10] = operands[state % 3u];
            const uint8_t flag = state & 1u;
            Cpu7 cpu = {.pc = 0x200, .sp = 0xef, .y = state < 6 ? 1 : 2,
                        .c = flag, .v = flag, .zv = !flag, .nv = flag ? 0x80 : 0};
            const unsigned cycles = Spc7f_Run(&cpu, side->ram, 0, 1, UINT32_MAX, NULL);
            const unsigned taken = bytes && cpu.pc != 0x200u + bytes;
            if (cycles != k_spc700_cycles[taken][op]) {
                if (!(seen & (1u << taken)))
                    fprintf(stderr, "opcode %02x%s: %u cycles, documented %u\n", op,
                            taken ? " taken" : "", cycles, k_spc700_cycles[taken][op]);
                ++wrong;
            }
            seen |= 1u << taken;
        }
        if (seen != (bytes ? 3u : 1u)) ++wrong;
    }
    return !wrong;
}

// Compare the native slices with the generic ARM7 core across observable
// boundaries, page wrap, and indirect writes into ports and the IPL window.
static bool NativeIplLockstep(void)
{
    static const uint16_t pcs[] = {
        0xffd6, 0xffe3, 0xffe5, 0xffe7, 0xffe9, 0xffeb, 0xffed,
        0xffef, 0xfff1, 0xfff3, 0xfff5, 0xfff6, 0xfff8,
    };
    static const uint16_t destinations[] = {
        0, 1, 0xf0, 0xf1, 0xf4, 0xf5, 0xff, 0xffc0, 0xffff, 0x3700,
    };
    static Side result;
    Side *const initial = &s_side[0];
    Side *const active = &s_side[1];  // Both cores observe I/O time via s_t.
    s_cur = active;
    s_rom_readable = true;
    const uint32_t seed = s_rng;
    for (unsigned trial = 0; trial < 2600; ++trial) {
        const uint16_t pc = pcs[trial % (sizeof pcs / sizeof pcs[0])];
        Cpu7 input = {.pc = pc, .a = Rnd(), .y = Rnd(), .c = Rnd() & 1u,
                      .zv = trial & 1u ? Rnd() : 0, .nv = Rnd()};
        if ((trial & 3u) == 0) input.y = 0xff;
        const uint16_t dest = destinations[trial % (sizeof destinations / sizeof destinations[0])];
        const uint16_t base = (uint16_t)(dest - input.y);
        memset(initial, 0, sizeof *initial);
        memcpy(initial->ram + 0xffd6, kIplUploadLoop, 2);
        memcpy(initial->ram + 0xffe3, kIplUploadLoop + 2, sizeof kIplUploadLoop - 2);
        initial->ram[0] = (uint8_t)base;
        initial->ram[1] = (uint8_t)(base >> 8);

        Cpu7 native = input, reference = input;
        *active = *initial;
        memset(s_hidden, 0, sizeof s_hidden);
        const uint64_t time = (uint64_t)trial * 524u;
        const unsigned cycles = Spc7IplQuiet(&native, active->ram, time, 1u + Rnd() % 180u);
        // Only the echo, and a store to the I/O page, are left to the interpreter.
        if (!cycles != (pc == 0xfff1 || (pc == 0xfff3 && (uint16_t)(dest - 0xf0u) < 16u))) {
            fprintf(stderr, "IPL slice at %04x ran %u cycles\n", pc, cycles);
            return false;
        }
        result = *active;
        uint8_t hidden[sizeof s_hidden];
        memcpy(hidden, s_hidden, sizeof hidden);

        *active = *initial;
        memset(s_hidden, 0, sizeof s_hidden);
        const unsigned expected = cycles ? Spc7f_Run(&reference, active->ram, time, cycles, UINT32_MAX, NULL) : 0;
        const bool same_regs = native.pc == reference.pc && native.a == reference.a &&
            native.x == reference.x && native.y == reference.y && native.sp == reference.sp &&
            native.zv == reference.zv && native.nv == reference.nv &&
            native.stopped == reference.stopped && Psw7(&native) == Psw7(&reference);
        if (cycles != expected || !same_regs || memcmp(&result, active, sizeof result) ||
            memcmp(hidden, s_hidden, sizeof hidden)) {
            fprintf(stderr, "IPL slice mismatch at %04x after %u cycles\n", pc, cycles);
            return false;
        }
    }
    s_rom_readable = false;
    s_rng = seed;
    puts("Native IPL slices match the interpreter on 2600 randomized boundaries");
    return true;
}

int main(int argc, char **argv)
{
    if (!UploadStopBoundary()) {
        fputs("upload stop PC or cycle mismatch\n", stderr);
        return 1;
    }
    puts("upload stop PC and cycles match");
    if (!DocumentedCycles()) return 1;
    puts("every opcode takes its documented cycles");
    if (!NativeIplLockstep()) return 1;
    static uint8_t ram[0x10000];
    unsigned seen[256] = {0};
    for (int prog = 0; prog < 20000; ++prog) {  // random programs from random state
        for (int i = 0; i < 0x10000; ++i) ram[i] = Rnd();
        Load(ram, (uint16_t)(Rnd() | Rnd() << 8), Rnd(), Rnd(), Rnd(), Rnd(), Rnd());
        for (int n = 0; n < 200; ++n) {
            if ((uint16_t)(s_a.pc - 0xebu) < 0x15u) break;  // code in the I/O page: the lean core reads it as ARAM
            seen[s_side[0].ram[s_a.pc]]++;
            const int r = Step();
            if (r < 0) return 1;
            if (r > 0) break;
        }
    }
    int missing = 0;
    for (int i = 0; i < 256; ++i) missing += seen[i] == 0;
    printf("random: %llu instructions, %d opcodes never run\n", (unsigned long long)s_steps, missing);
    if (argc > 1) {
        FILE *f = fopen(argv[1], "rb");
        if (!f || fread(ram, 1, 0x10000, f) != 0x10000) { printf("cannot read %s\n", argv[1]); return 1; }
        fclose(f);
        Load(ram, 0x0460, 0xef, 0x02, 0, 0, 0);
        s_steps = 0;
        while (s_steps < 20000000u) if (Step() != 0) return 1;
        printf("driver: %llu instructions match\n", (unsigned long long)s_steps);
    }
    return 0;
}
