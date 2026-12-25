// An upload to the SPC700's boot program as a compiled game makes it: the
// portable runtime with its waits and exchanges, the ARM9 end of the sound
// link and the ARM7 with its SPC700, on one thread. ARM7 runs when the ARM9
// stops for it. The program is run as its loops are written, or with the
// statements that the compiler pass `waits` puts in front of each wait
// (argument "waits", or "exchange" to let the program run ahead). All of
// them must leave the same machine. The script compares what each prints.
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <nds.h>
#include "snesds_shared.h"
#include "snesrecomp/apu_packets.h"

static uint8_t shared[SNESDS_ARM7_PRIVATE_OFFSET] __attribute__((aligned(64)));
#undef SNESDS_SHARED_ARM7
#undef SNESDS_SHARED_ARM9
#define SNESDS_SHARED_ARM7 ((uintptr_t)shared)
#define SNESDS_SHARED_ARM9 ((uintptr_t)shared)
#include "spc7.h"
#undef ARM7_COLD
#define ARM7_COLD __attribute__((noinline))
#undef ARM7_UPLOAD
#define ARM7_UPLOAD __attribute__((noinline))
uint8_t Dsp7_Read(uint8_t reg) { (void)reg; return 0; }
void Dsp7_Write(uint8_t reg, uint8_t v, uint64_t cycle) { (void)reg; (void)v; (void)cycle; }
void Dsp7_Reset(void) {}
void Dsp7_SamplesChanged(void) {}
#define PollPorts Arm7PollPorts
#define TransferPackets Arm7TransferPackets
#include "spc7.c"
#undef PollPorts
#undef TransferPackets

static uint16_t ipc;
#define REG_IPC_SYNC ipc
#define DC_FlushRange(p, n) ((void)(p), (void)(n))
#define DC_InvalidateRange(p, n) ((void)0)
#define vramSetBankC(bank) ((void)0)
#define vramSetBankD(bank) ((void)0)
#define swiDelay(t) Spc7_Pump()
#include "apu7_link.c"

#include "snesrecomp/game.h"
#include "snesrecomp/game/bootstrap.h"
#include "snesrecomp/game/cpu.h"
#include "snesrecomp/game/generated_support.h"
#include "snesrecomp/game/runtime.h"
#include "snesrecomp/game/trace.h"
#include "snesrecomp/game/wait.h"
#include "runner_state_internal.h"
#include "recomp_hw.h"
#include "snes/snes.h"

const DispatchEntry g_dispatch_table[] = {{0}};
const unsigned g_dispatch_table_count = 0; SR_NO_MOVED_RETURNS;
void RtlApuLock(void) {}
void RtlApuUnlock(void) {}
bool g_sr_ppu_headless;

static bool statements;
static uint64_t reads, blocks;

// The descriptions that the compiler writes for the waits of the upload
// routine: each ends on the byte in A, and from every one but those in front
// of a return each way on comes to the next.
static const SrWaitRead port0[] = {{0x2140u, SR_WAIT_ABSOLUTE, 1, SR_WAIT_PEER_SOUND, 0}};
static const SrWaitRead port1[] = {{0x2141u, SR_WAIT_ABSOLUTE, 1, SR_WAIT_PEER_SOUND, 1}};
#define WAIT(name, pc, read, flags) \
    static const SrWait name = {pc, SR_WAIT_POLL, 1, 5, 1, 0, read, SR_WAIT_ONE_BLOCK | (flags), SR_WAIT_UNTIL_EQUAL, SR_WAIT_A, 0}
WAIT(announce0, 0x00f810u, port0, SR_WAIT_CHAIN);
WAIT(announce1, 0x00f813u, port1, SR_WAIT_CHAIN);
WAIT(in_block, 0x00f82eu, port0, SR_WAIT_CHAIN);
WAIT(block_end, 0x00f83eu, port0, SR_WAIT_CHAIN);
WAIT(header, 0x00f86fu, port0, 0);
WAIT(answer, 0x00f900u, port1, 0);

// loop: CMP port / BNE loop
static void wait_for_a(CpuState *cpu, const SrWait *wait) {
    const uint16_t address = (uint16_t)wait->read[0].operand;
    for (;;) {
        ++blocks;
        cpu_trace_block(cpu, wait->pc24);
        if (statements) sr_wait_begin(cpu, wait);
        const uint8_t value = cpu_read8(cpu, cpu->DB, address);
        ++reads;
        cpu->_flag_Z = value == (uint8_t)cpu->A;
        if (cpu->_flag_Z) return;
    }
}

// One block of the transfer: address, then the bytes with the counter, as
// the routine of the games does it. `kick` is what port 0 gets to start it.
static void send_block(CpuState *cpu, uint16_t address, const uint8_t *bytes, unsigned count, uint8_t kick) {
    cpu_write16(cpu, 0x00, 0x2142, address);
    cpu_write8(cpu, 0x00, 0x2141, count ? 1 : 0);
    cpu_write8(cpu, 0x00, 0x2140, kick);
    cpu->A = kick;
    wait_for_a(cpu, &header);
    for (unsigned i = 0; i < count; ++i) {
        if (i == 0) {
            cpu->A = 0;
        } else {
            wait_for_a(cpu, &in_block);
            cpu->A = (uint8_t)(cpu->A + 1);
        }
        // Some of the program's own business between two steps: a pointer
        // in memory that it counts, as the games do at the end of a bank.
        if ((i & 31u) == 30u) ++g_ram[0x12];
        cpu_write16(cpu, 0x00, 0x2140, (uint16_t)(bytes[i] << 8 | (uint8_t)cpu->A));
    }
    if (count) wait_for_a(cpu, &block_end);
}

static uint64_t fnv(uint64_t h, const void *data, size_t size) {
    const uint8_t *p = data;
    for (size_t i = 0; i < size; ++i) h = (h ^ p[i]) * UINT64_C(1099511628211);
    return h;
}

static void run_frame(void) {}
static RtlGameExecutionApi execution = {.struct_size = RTL_GAME_EXECUTION_API_V6_SIZE, .run_frame = run_frame};

int main(int argc, char **argv) {
    static const RtlGameIdentity identity = {
        .struct_size = RTL_GAME_IDENTITY_V1_SIZE,
        .game_id = "exchange", .display_name = "Exchange", .save_name_prefix = "exchange",
    };
    static const RtlGameModule module = {
        .abi_version = RTL_GAME_MODULE_ABI_VERSION, .struct_size = RTL_GAME_MODULE_V2_SIZE,
        .capabilities = RTL_GAME_MODULE_CAP_IDENTITY | RTL_GAME_MODULE_CAP_EXECUTION,
        .identity = &identity, .execution = &execution,
    };
    const char *mode = argc > 1 ? argv[1] : "written";
    const unsigned total = argc > 2 ? (unsigned)atoi(argv[2]) : 200;
    statements = strcmp(mode, "written") != 0;
    assert(RtlRegisterGame(&module) == SR_RESULT_OK);
    SnesDs_Apu7Init(true);
    SnesDs_Apu7SetLivePorts();
    g_snes = snes_init(g_ram);
    assert(g_snes && g_sr_apu_backend && g_sr_apu_backend->wait_ports && g_sr_apu_backend->transfer_packets);
    RtlReset(1);
    static CpuState cpu;
    cpu.ram = g_ram;
    cpu.m_flag = 1;
    cpu.S = 0x1ff0;
    cpu._flag_I = 1;

    // Two blocks of bytes, then a program that answers on port 1.
    static uint8_t bytes[1024];
    for (unsigned i = 0; i < sizeof bytes; ++i) bytes[i] = (uint8_t)(i * 37u + 11u);
    static const uint8_t program[] = {0x8f, 0x77, 0xf5, 0x2f, 0xfe}; // MOV $F5,#$77 / BRA self
    assert(total >= 2 && total <= sizeof bytes);
    cpu.A = 0xaa;
    wait_for_a(&cpu, &announce0);
    cpu.A = 0xbb;
    wait_for_a(&cpu, &announce1);
    send_block(&cpu, 0x0400, bytes, total, 0xcc);
    // The next kick is the counter and at least two more, and not zero.
    uint8_t kick = (uint8_t)(cpu.A + 3);
    if (kick == 0) kick = 3;
    send_block(&cpu, 0x0300, program, sizeof program, kick);
    kick = (uint8_t)(cpu.A + 3);
    if (kick == 0) kick = 3;
    send_block(&cpu, 0x0300, NULL, 0, kick);
    cpu.A = 0x77;
    wait_for_a(&cpu, &answer);
    rtl_exchange_close();
    SnesDs_Apu7Flush();
    Spc7_Pump();

    assert(!memcmp(s_ram + 0x0400, bytes, total) && !memcmp(s_ram + 0x0300, program, sizeof program));
    assert(s_out[1] == 0x77 && !g_sr_exchange_open);
    uint64_t h = UINT64_C(14695981039346656037);
    h = fnv(h, s_ram, sizeof s_ram);
    h = fnv(h, &s_cpu, sizeof s_cpu);
    h = fnv(h, s_out, sizeof s_out);
    h = fnv(h, s_in, sizeof s_in);
    const Apu *apu = g_snes->apu;
    printf("state: spc %016llx now %llu out %02x%02x%02x%02x | main %llu pace %llu ahead %llu fraction %.17g | "
           "cycles %llu samples %llu slot %u port clock %llu targets %llu %llu %llu %llu | A %02x ram %02x\n",
           (unsigned long long)h, (unsigned long long)s_now, s_out[0], s_out[1], s_out[2], s_out[3],
           (unsigned long long)g_main_cpu_cycles_estimate, (unsigned long long)g_apu_pace_cycles_estimate,
           (unsigned long long)(g_apu_last_sync_cycles - g_apu_pace_cycles_estimate), g_snes->apuCatchupCycles,
           (unsigned long long)apu->cycleClock, (unsigned long long)apu->sampleClock, apu->dspSlot,
           (unsigned long long)apu->portClock, (unsigned long long)apu->portLastTarget[0],
           (unsigned long long)apu->portLastTarget[1], (unsigned long long)apu->portLastTarget[2],
           (unsigned long long)apu->portLastTarget[3], (unsigned)(uint8_t)cpu.A, g_ram[0x12]);
    printf("work: mode %s bytes %u trips %u reads %llu blocks %llu", mode, total, (unsigned)g_snesds_apu7_syncs,
           (unsigned long long)reads, (unsigned long long)blocks);
#if SNESRECOMP_WAIT_STATS
    printf(" kept %llu peer %llu", (unsigned long long)g_sr_wait_stats.kept, (unsigned long long)g_sr_wait_stats.peer);
#if SNESRECOMP_WAIT_EXCHANGE
    printf(" packets %llu requests %llu single %llu closes %llu",
           (unsigned long long)g_sr_exchange_stats.packets, (unsigned long long)g_sr_exchange_stats.requests,
           (unsigned long long)g_sr_exchange_stats.single, (unsigned long long)g_sr_exchange_stats.closes);
#endif
#endif
    printf("\n");
    return 0;
}
