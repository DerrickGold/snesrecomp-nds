// Exercise the real ARM9 message producer and ARM7 SPC interpreter on one
// thread. ARM7 runs only on a blocking wait or an explicit pump by the test.
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <nds.h>
#include "snesds_shared.h"
#include "snesrecomp/apu_packets.h"

static uint8_t shared[SNESDS_RING_OFFSET + 4u * SNESDS_RING_WORDS] __attribute__((aligned(64)));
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
#include "spc7.c"
#undef PollPorts

static uint16_t ipc;
#define REG_IPC_SYNC ipc
#define DC_FlushRange(p, n) ((void)0)
#define DC_InvalidateRange(p, n) ((void)0)
#define vramSetBankC(bank) ((void)0)
#define vramSetBankD(bank) ((void)0)
#define swiDelay(t) Spc7_Pump()
#include "apu7_link.c"
const SrApuBackend *g_sr_apu_backend;
static Apu apu;

static void Drain(void)
{
    SnesDs_Apu7Flush();
    Spc7_Pump();
}

static void Driver(unsigned port, uint32_t prior)
{
    SnesDs_Apu7Reset();
    ReadPorts(&apu, 15);
    Drain();
    // MOV A,port / MOV port,A / BRA loop
    const uint8_t loop[] = {0xe4, 0xf4 + port, 0xc4, 0xf4 + port, 0x2f, 0xfa};
    s_cpu.pc = 0x200;
    memcpy(s_ram + s_cpu.pc, loop, sizeof loop);
    for (unsigned p = 0; p < 4; ++p) s_out[p] = prior >> (8u * p);
    Sh()->spc_ports = prior;
}

enum Stage { Staged, PublishedWrite, RetiredWrite };

static void CheckEcho(enum Stage stage)
{
    Driver(3, 0x11000000);
    SnesDs_Apu7Port(3, 0x42, 0);
    if (stage == PublishedWrite) SnesDs_Apu7Flush();
    if (stage == RetiredWrite) Drain(); // queued for the SPC, still awaiting RUN
    SnesDs_Apu7Run(128);
    ReadPorts(&apu, 8);
    const bool early = (SNESDS_EARLY_ECHO_MASK & 8) || (SNESDS_RELAXED_PORTS && stage == RetiredWrite);
    assert(apu.outPorts[3] == (early ? 0x11 : 0x42));
    Drain();
    assert(s_out[3] == 0x42);
    // An old reply must not waive the dwell for an echo produced by the RUN.
    assert(PortAcknowledged(3) == !early);
    assert(sr_apu_port_deadline_with_ack(4, 4, 0, true, 128, 1024, 3, PortAcknowledged)
           == (early ? 128 : 4));
    ReadPorts(&apu, 8);
    assert(apu.outPorts[3] == 0x42);
    Drain();
    assert(PortAcknowledged(3));
}

static void CheckSynchronousReads(void)
{
    Driver(0, 0xbbaa);
    SnesDs_Apu7Port(0, 0xff, 0);
    SnesDs_Apu7Run(128);
    ReadPorts(&apu, 3); // ready word differs from the command
    assert(apu.outPorts[0] == 0xff && apu.outPorts[1] == 0xbb);

    Driver(3, 0x11000000);
    SnesDs_Apu7Port(3, 0x42, 0);
    Drain();
    SnesDs_Apu7Run(128);
    ReadPorts(&apu, 12); // a word including the selected echo port
    assert(apu.outPorts[3] == 0x42);

    Driver(0, 0x11);
    SnesDs_Apu7Port(0, 0x42, 0);
    SnesDs_Apu7Run(128);
    ReadPorts(&apu, 1); // port 0 is outside the selected mask
    assert(apu.outPorts[0] == 0x42);

    Driver(3, 0x42000000);
    SnesDs_Apu7Port(3, 0x42, 0);
    SnesDs_Apu7Run(128);
    ReadPorts(&apu, 8);
    assert(Spc7_Now() == 128); // equal stale byte cannot stand for success

#if SNESDS_EARLY_ECHO_MASK & 8
    // ARM7 can retire the PORT before the scheduled sample. The staged
    // RUN clears the old echo before the new command becomes visible.
    Driver(3, 0x42000000);
    SnesDs_Apu7Port(3, 0x42, 32);
    Drain();
    SnesDs_Apu7Run(128);
    ReadPorts(&apu, 8);
    assert(apu.outPorts[3] == 0);
#endif

    Driver(3, 0x11000000);
    SnesDs_Apu7Port(3, 0x42, 0);
    SnesDs_Apu7Run(128);
    ReadPorts(&apu, 8);
    ReadPorts(&apu, 8);
    assert(apu.outPorts[3] == 0x42); // second read in the same frame
}

static void CheckBatchedPoll(void)
{
    Driver(3, 0x11000000);
    // Read the token and its payload, then echo the token on port 3.
    const uint8_t loop[] = {0xe4, 0xf7, 0xf8, 0xf6, 0xc4, 0xf7, 0x2f, 0xf8};
    SnesDs_Apu7WriteAram(0x200, loop, sizeof loop);
    SnesDs_Apu7Port(2, 0x33, 0);
    SnesDs_Apu7Port(3, 0x42, 0);
    SnesDs_Apu7Run(128);
    assert(PollPorts(&apu, 3, 1, 0x42, 0) == 1);
    assert(PortAcknowledged(3) && PortAcknowledged(2));
    SnesDs_Apu7Port(3, 0x43, 0);
    SnesDs_Apu7Run(128);
    ReadPorts(&apu, 8);
    assert(apu.outPorts[3] == 0x43);
}

static void CheckDriverChanges(void)
{
    static const SrSpcUploadContext upload;
    const uint8_t byte = 0x88;
    for (unsigned i = 0; i < 4; ++i) {
        Driver(3, 0x11000000);
        switch (i) {
        case 0: SnesDs_Apu7Reset(); break;
        case 1: SnesDs_Apu7Upload(&apu, &upload); break;
        case 2: SnesDs_Apu7WriteAram(0x1234, &byte, 1); break;
        case 3: SnesDs_Apu7PcSwap(0x200, 0x200, 0x200, 0x200, s_ram + 0x200, 1); break;
        }
        // A different port and a new frame must not lift the port 3 fence.
        ReadPorts(&apu, 1);
        Drain();
        SnesDs_Apu7Port(3, 0x42, 0);
        SnesDs_Apu7Run(128);
        ReadPorts(&apu, 8);
        assert(Spc7_Now() == 128);
    }
}

int main(void)
{
    SnesDs_Apu7Init(true);
    SnesDs_Apu7SetLivePorts();
    // Reset and observe occupy two words. The first PORT crosses UINT32_MAX.
    Sh()->ring_read = Sh()->ring_write = UINT32_MAX - 3u;
    CheckEcho(Staged);
    CheckEcho(PublishedWrite);
    CheckEcho(RetiredWrite);
    CheckSynchronousReads();
    CheckBatchedPoll();
    CheckDriverChanges();
    printf("Live port checks passed (relaxed=%d, early mask=%#x)\n",
           SNESDS_RELAXED_PORTS, SNESDS_EARLY_ECHO_MASK);
}
