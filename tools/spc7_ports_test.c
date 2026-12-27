// Exercise the real ARM9 message producer and ARM7 SPC interpreter on one
// thread. ARM7 runs only on a blocking wait or an explicit pump by the test.
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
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
#include "spc7.c"
#undef PollPorts

static uint16_t ipc;
#define REG_IPC_SYNC ipc
static const void *flushed;
static size_t flush_size;
#define DC_FlushRange(p, n) ((void)(flushed = (const void *)(p), flush_size = (n)))
#define DC_InvalidateRange(p, n) ((void)0)
#define vramSetBankC(bank) ((void)0)
#define vramSetBankD(bank) ((void)0)
#if SNESDS_APU_ORDERED
// In the slow case the firmware can retire a prefix within one watchdog
// interval, but needs more than a whole interval for the complete request.
#include <stdlib.h>
#include <setjmp.h>
static jmp_buf watchdog;
static bool expect_abort;
static unsigned pump_delay;
static _Noreturn void TestAbort(void)
{
    if (expect_abort) longjmp(watchdog, 1);
    abort();
}
#define abort() TestAbort()
static void PumpAfterDelay(void)
{
    if (!pump_delay || (++pump_delay % 700000u == 0 && !expect_abort)) Spc7_Pump();
}
#define swiDelay(t) PumpAfterDelay()
#else
#define swiDelay(t) Spc7_Pump()
#endif
#include "apu7_link.c"
#if SNESDS_APU_ORDERED
#undef abort
#endif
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

#if SNESDS_APU_WAITS
// A wait of the main processor on a port: the reads that its loop would make,
// handed to the ARM7 32 at a time. Against one RUN and one read per poll.
static unsigned WaitedReads(unsigned delay, unsigned phase, unsigned limit, uint64_t *now, uint8_t *value)
{
    const SrApuPollPlan plan = sr_apu_poll_plan(phase / 7.0, 16.0 / 7.0);
    Driver(3, 0x11000000);
    // MOV A,#delay / w: DEC A / BNE w / MOV $F7,#$42 / BRA self
    const uint8_t program[] = {0xe8, (uint8_t)delay, 0x9c, 0xd0, 0xfd, 0x8f, 0x42, 0xf7, 0x2f, 0xfe};
    memcpy(s_ram + 0x200, program, sizeof program);
    const uint64_t start = Spc7_Now();
    unsigned reads;
    if (limit) {
        reads = WaitPorts(&apu, 3, 1, 0x11, false, plan.first, plan.step, limit);
    } else {
        uint64_t at = 0;
        for (reads = 0; reads < 4096;) {
            const uint64_t next = (plan.first + reads * plan.step) >> SR_APU_PACKET_PHASE_BITS;
            SnesDs_Apu7Run((uint32_t)(next - at));
            at = next;
            ReadPorts(&apu, 8);
            ++reads;
            if (apu.outPorts[3] != 0x11) break;
        }
    }
    *now = Spc7_Now() - start;
    *value = apu.outPorts[3];
    return reads;
}

static void CheckWaitPorts(void)
{
    unsigned within = 0, beyond = 0;
    for (unsigned phase = 0; phase < 7; ++phase)
        for (unsigned delay = 1; delay < 200; delay += 1 + delay / 6) {
            uint64_t single_now, waited_now;
            uint8_t single_value, waited_value;
            const unsigned single = WaitedReads(delay, phase, 0, &single_now, &single_value);
            const uint32_t batches = g_snesds_apu7_poll_batches;
            const unsigned waited = WaitedReads(delay, phase, 1024, &waited_now, &waited_value);
            assert(single_value == 0x42 && waited_value == 0x42);
            assert(waited == single && waited_now == single_now);
            // One message for every 32 reads, and no read of its own.
            assert(g_snesds_apu7_poll_batches - batches == (waited + 31u) / 32u);
            if (waited <= 32) ++within; else ++beyond;
            // A limit in front of the answer: whole messages only, the port
            // unchanged, and the ARM7 at the last read made.
            if (single > 70) {
                const SrApuPollPlan plan = sr_apu_poll_plan(phase / 7.0, 16.0 / 7.0);
                const unsigned part = WaitedReads(delay, phase, 70, &waited_now, &waited_value);
                assert(part == 64 && waited_value == 0x11);
                assert(waited_now == sr_apu_poll_time(plan, 64) >> SR_APU_PACKET_PHASE_BITS);
            }
        }
    assert(within > 20 && beyond > 20);
    // The answer on the last read of a message: no message behind it.
    unsigned edge = 0;
    for (unsigned phase = 0; phase < 7; ++phase)
        for (unsigned delay = 1; delay < 256; ++delay) {
            uint64_t single_now, waited_now;
            uint8_t single_value, waited_value;
            const unsigned single = WaitedReads(delay, phase, 0, &single_now, &single_value);
            if (single % 32u) continue;
            ++edge;
            const uint32_t batches = g_snesds_apu7_poll_batches;
            assert(WaitedReads(delay, phase, 1024, &waited_now, &waited_value) == single && waited_now == single_now);
            assert(g_snesds_apu7_poll_batches - batches == single / 32u);
        }
    assert(edge > 3);
    // The other form: until the port has the byte. The same reads, because
    // the program writes it only once.
    for (unsigned phase = 0; phase < 7; ++phase)
        for (unsigned delay = 3; delay < 120; delay += 13) {
            uint64_t single_now, found_now;
            uint8_t single_value, found_value;
            const unsigned single = WaitedReads(delay, phase, 0, &single_now, &single_value);
            const SrApuPollPlan plan = sr_apu_poll_plan(phase / 7.0, 16.0 / 7.0);
            Driver(3, 0x11000000);
            const uint8_t program[] = {0xe8, (uint8_t)delay, 0x9c, 0xd0, 0xfd, 0x8f, 0x42, 0xf7, 0x2f, 0xfe};
            memcpy(s_ram + 0x200, program, sizeof program);
            const uint64_t start = Spc7_Now();
            const unsigned found = WaitPorts(&apu, 3, 1, 0x42, true, plan.first, plan.step, 1024);
            found_now = Spc7_Now() - start;
            found_value = apu.outPorts[3];
            assert(found == single && found_now == single_now && found_value == 0x42 && single_value == 0x42);
            // A byte that never comes: every read is made, and the port is as it was.
            Driver(3, 0x11000000);
            memcpy(s_ram + 0x200, program, sizeof program);
            assert(WaitPorts(&apu, 3, 1, 0x99, true, plan.first, plan.step, 96) == 96 && apu.outPorts[3] != 0x99);
        }
    // A limit under one message is declined.
    uint64_t now;
    uint8_t value;
    assert(WaitedReads(100, 0, 31, &now, &value) == 0 && now == 0);
}
#endif

#if SNESDS_BATCH_APU_POLLS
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

static void CheckChangedPoll(void)
{
    // Compare the same echo via both stop conditions. Include the high
    // latch of a word and a non-uniform 2/3-cycle schedule.
    for (unsigned width = 1; width <= 2; ++width) {
        unsigned port = 4 - width;
        uint16_t old = width == 1 ? 0x11 : 0x1155;
        uint16_t next = width == 1 ? 0x42 : 0x4255;
        Driver(3, 0x11550000);
        SnesDs_Apu7Port(3, 0x42, 0);
        unsigned n = PollChanged(&apu, port, width, old, 0x55555555u);
        assert(n > 1 && n < 32);
        assert(Spc7_Now() == 2 * n + (n + 1) / 2);
        assert(apu.outPorts[3] == 0x42);
        if (width == 2) assert(apu.outPorts[2] == 0x55);
        assert(PollChanged(&apu, port, width, old, 0) == 1);
        assert(PollChanged(&apu, port, width, next, 0) == 32);
        Driver(3, 0x11550000);
        SnesDs_Apu7Port(3, 0x42, 0);
        assert(PollPorts(&apu, port, width, next, 0x55555555u) == n);
    }
}

#endif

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

#if SNESDS_EARLY_ECHO_MASK & 8
// Queue a write and let the driver answer it, then leave work pending.
static void Answer(uint8_t value)
{
    SnesDs_Apu7Port(3, value, 0);
    SnesDs_Apu7Run(128);
    Drain();
    SnesDs_Apu7Run(64);
}

// Whether a read of port 3 was answered without running the pending work.
static bool Immediate(uint8_t expected)
{
    const uint64_t now = Spc7_Now();
    ReadPorts(&apu, 8);
    assert(apu.outPorts[3] == expected);
    return Spc7_Now() == now;
}

// Zero means "no numbered write" on both CPUs. Even after the first
// synchronized read, an unwritten port must not prove an initial zero.
static void CheckUnwritten(void)
{
    Driver(3, 0);
    const uint8_t boot[] = {0x8f, 0x42, 0xf7, 0x2f, 0xfe};
    memcpy(s_ram + 0x200, boot, sizeof boot);
    const uint32_t proven = g_snesds_apu7_proven_reads;
    SnesDs_Apu7Run(128);
    assert(!Immediate(0x42));
    assert(g_snesds_apu7_proven_reads == proven);
}

// The ring can retire a write while its sample is still in the ARM7 queue.
// A driver change must revoke the number without losing the scheduled byte.
static void CheckDeferredWrite(void)
{
    for (unsigned i = 0; i < 2; ++i) {
        Driver(3, 0x11000000);
        SnesDs_Apu7Port(3, 0x42, 6);
        Drain();
        assert(s_qt - s_qh == 1);
        const uint8_t byte = 0x88;
        if (!i) SnesDs_Apu7WriteAram(0x1234, &byte, 1);
        else SnesDs_Apu7PcSwap(0x200, 0x200, 0x200,
                                0x200, s_ram + 0x200, 1);
        ReadPorts(&apu, 8); // consume the first-read fence before the sample
        assert(apu.outPorts[3] == 0x11);
        Drain();
        assert(s_qt - s_qh == 1 && !s_q[s_qh & (PORTQ - 1u)].number);
        SnesDs_Apu7Run(320);
        Drain();
        assert(s_out[3] == 0x42 && !s_port_proof[3]);
        SnesDs_Apu7Run(64);
        assert(!Immediate(0x42));
        Drain();

        // A fresh write, even of the same value, can still be proven.
        Answer(0x42);
        assert(Immediate(0x42));
        Drain();
    }
}

// A conditional PC change may take effect after the next write retires.
static void CheckDelayedSwap(void)
{
    Driver(3, 0x11000000);
    SnesDs_Apu7PcSwap(0x202, 0x202, 0x200, 0x200, s_ram + 0x200, 1);
    SnesDs_Apu7Port(3, 0x42, 6);
    SnesDs_Apu7Run(8);
    Drain();
    assert(s_swap.on && s_cpu.pc == 0x202 && s_qh != s_qt);
    assert(s_q[s_qh & (PORTQ - 1u)].number);
    SnesDs_Apu7Run(312);
    Drain();
    assert(!s_swap.on && s_out[3] == 0x42 && !s_port_proof[3]);
}

// A stable echo polls twice, retries on a mismatch and copies A to the
// same port. Check both addressing modes and interruption between reads.
static void CheckStableEcho(void)
{
    const uint8_t absolute[] = {
        0xe5, 0xf7, 0, 0x65, 0xf7, 0, 0xd0, 0xf8, 0xc5, 0xf7, 0, 0x2f, 0xf3
    };
    const uint8_t direct[] = {
        0xe4, 0xf7, 0x64, 0xf7, 0xd0, 0xfa, 0xc4, 0xf7, 0x2f, 0xf6
    };
    for (unsigned i = 0; i < 2; ++i) {
        Driver(3, 0x11000000);
        memcpy(s_ram + 0x200, i ? direct : absolute, i ? sizeof direct : sizeof absolute);
        Answer(0x42);
        assert(Immediate(0x42));
        Drain();

        // Present another equal write between the load and the compare.
        // The driver has not copied the new command yet.
        s_cpu.pc = 0x200;
        RunTo(s_next_op + 1);
        ApplyPort(&(PortWrite7){.port = 3, .val = 0x42, .number = 77});
        RunTo(s_next_op + (i ? 6 : 7));
        assert(s_out[3] == 0x42 && !s_port_proof[3]);
        RunTo(s_next_op + 64);
        assert(s_port_proof[3] == 77);
    }
}

// A driver may echo every poll but play a repeated command only after
// seeing a separator. Count actual changes in SPC RAM independently.
static void CheckRepeatedEffect(void)
{
    Driver(3, 0);
    const uint8_t driver[] = {
        0xe4, 0xf7, 0x64, 0xf7, 0xd0, 0xfa, 0xc4, 0xf7, // stable echo
        0x64, 0x10, 0xf0, 0x04,                         // skip duplicates
        0xc4, 0x10, 0xab, 0x11, 0x2f, 0xee              // save, count, repeat
    };
    memcpy(s_ram + 0x200, driver, sizeof driver);
    s_ram[0x10] = s_ram[0x11] = 0;
    const uint8_t commands[] = {0x42, 0x42, 0, 0x42};
    const uint8_t changes[] = {1, 1, 2, 3};
    for (unsigned i = 0; i < sizeof commands; ++i) {
        Answer(commands[i]);
        assert(Immediate(commands[i]));
        Drain();
        assert(s_ram[0x10] == commands[i] && s_ram[0x11] == changes[i]);
        assert(!PortAcknowledged(3));
    }
}

static void CheckUnrelatedReply(void)
{
    Driver(3, 0x11000000);
    // Read the command, write an equal constant, then replace that output
    // in the staged RUN. An input read alone cannot certify the constant.
    const uint8_t unrelated[] = {
        0xe4, 0xf7, 0x8f, 0x42, 0xf7, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x8f, 0x33, 0xf7, 0x2f, 0xfe
    };
    memcpy(s_ram + 0x200, unrelated, sizeof unrelated);
    SnesDs_Apu7Port(3, 0x42, 0);
    SnesDs_Apu7Run(18);
    Drain();
    assert(s_out[3] == 0x42 && !s_port_proof[3]);
    SnesDs_Apu7Run(64);
    assert(!Immediate(0x33));
}

static void CheckProof(void)
{
    static const SrSpcUploadContext upload;
    const uint8_t byte = 0x88;

    Driver(3, 0x11000000);
    Answer(0x42);
    const uint32_t proven = g_snesds_apu7_proven_reads;
    assert(Immediate(0x42) && g_snesds_apu7_proven_reads == proven + 1);
    Drain();
    assert(!PortAcknowledged(3)); // the skipped work may not waive the dwell

    // The same byte again, taken from the ring but not yet read by the driver.
    Answer(0x42);
    SnesDs_Apu7Port(3, 0x42, 1000);
    Drain();
    SnesDs_Apu7Run(64);
    assert(!Immediate(0x42));

    // The driver read the old byte, but writes it after the new one arrived.
    Driver(3, 0x11000000);
    Answer(0x42);
    Drain();
    assert(s_port_proof[3] == s_port_number[3]);
    IoRead(0xf7);
    ApplyPort(&(PortWrite7){.port = 3, .val = 0x42, .number = 77});
    IoWrite(0xf7, 0x42);
    assert(!s_port_proof[3]);
    // Only a real copy can renew evidence, not a read followed by a
    // coincidentally equal output from another instruction.
    IoRead(0xf7);
    IoWrite(0xf7, 0x42);
    assert(!s_port_proof[3]);
    RunTo(s_now + 128);
    assert(s_port_proof[3] == 77);
    IoWrite(0xf7, 0); // the driver moved on
    assert(!s_port_proof[3]);

    // An equal byte from a driver that never reads the port proves nothing.
    Driver(3, 0x11000000);
    const uint8_t blind[] = {0x8f, 0x42, 0xf7, 0x2f, 0xfb}; // MOV port,#$42 / BRA
    memcpy(s_ram + 0x200, blind, sizeof blind);
    Answer(0x42);
    assert(!Immediate(0x42));

    // After each change of driver the first read waits, and the old echo
    // never becomes proof for a later one.
    for (unsigned i = 0; i < 5; ++i) {
        Driver(3, 0x11000000);
        Answer(0x42);
        Drain();
        const uint8_t halt[] = {0x2f, 0xfe};
        memcpy(s_ram + 0x200, halt, sizeof halt);
        s_cpu.pc = 0x200;
        assert(s_port_proof[3]);
        switch (i) {
        case 0: SnesDs_Apu7Reset(); break;
        case 1: SnesDs_Apu7Upload(&apu, &upload); break;
        case 2: SnesDs_Apu7WriteAram(0x1234, &byte, 1); break;
        case 3: SnesDs_Apu7PcSwap(0x200, 0x201, 0x200, 0x200, s_ram + 0x200, 1); break;
        case 4: { // the driver clears ports 2 and 3
            const uint8_t clear[] = {0x8f, 0x20, 0xf1, 0x2f, 0xfe};
            memcpy(s_ram + 0x200, clear, sizeof clear);
            SnesDs_Apu7Run(64);
            break;
        }
        }
        Drain();
        assert(!s_port_proof[3]);
        for (unsigned frame = 0; frame < 3; ++frame) {
            SnesDs_Apu7Run(64);
            const bool match = s_out[3] == 0x42;
            assert(!(Immediate(s_out[3]) && match));
            Drain();
        }
    }

    // 255 writes later the number is the same again. ARM7 has not taken them.
    Driver(3, 0x11000000);
    Answer(0x42);
    for (unsigned i = 0; i < 255; ++i) SnesDs_Apu7Port(3, 0x42, 0);
    assert((uint8_t)(Sh()->spc_proof >> 24) == s_port_number[3]);
    assert(!Immediate(0x42));

    // Numbers wrap at 255 without using zero.
    Driver(3, 0x11000000);
    for (unsigned i = 0; i < 600; ++i) {
        Answer((uint8_t)(i & 1u));
        assert(Immediate((uint8_t)(i & 1u)) && s_port_number[3]);
        Drain();
    }
}

// Random traffic with few distinct bytes, so that equal commands are common.
// A second channel checks the proof: the host tags each command on port 2, the
// driver reads port 3 and then the tag, and shows the tag before it echoes.
static void CheckRandom(void)
{
    uint32_t seed = 1, matches = 0;
#define NEXT(n) ((seed = seed * 1664525u + 1013904223u) >> 16) % (n)
    Driver(3, 0x11000000);
    const uint8_t loop[] = {0xe4, 0xf7, 0xf8, 0xf6, 0xd8, 0xf5, 0xc4, 0xf7, 0x2f, 0xf6};
    memcpy(s_ram + 0x200, loop, sizeof loop);
    s_cpu.pc = 0x200;
    uint8_t tag = 0;
    for (unsigned i = 0; i < 500000; ++i) {
        switch (NEXT(8)) {
        case 0: case 1: {
            const uint64_t target = Spc7_Now() / 32u + NEXT(40);
            SnesDs_Apu7Port(2, ++tag, target);
            SnesDs_Apu7Port(3, (uint8_t)(NEXT(3)), target);
            break;
        }
        case 2: case 3: SnesDs_Apu7Run(1u + NEXT(300)); break;
        case 4: SnesDs_Apu7Flush(); break;
        case 5: Drain(); break;
        default: {
            s_ports_read = 0;
            const uint32_t proven = g_snesds_apu7_proven_reads;
            ReadPorts(&apu, 8);
            if (g_snesds_apu7_proven_reads == proven) break;
            assert(apu.outPorts[3] == s_port_value[3]);
            assert((uint8_t)(Sh()->spc_ports >> 8) == tag);
            ++matches;
        }
        }
    }
#undef NEXT
    printf("%u proven replies checked\n", matches);
    assert(matches > 1000);
}
#endif

static void CheckVolume(void)
{
    _Static_assert(offsetof(SnesDsShared, volume_cut) == 16, "ARM9 volume offset");
    _Static_assert(offsetof(SnesDsShared, ring_read) == 32, "ARM7 owns the second line");
    SnesDsShared *sh = Sh();
    assert(SnesDs_Volume() == kSnesDsVolumeMost);
    sh->volume_cut = 66;
    SnesDs_SetVolume(5);
    assert(!flushed && sh->volume_cut == 66);
#if SNESDS_DSP_MIX_GUARD
    uint8_t gain = 99;
    assert(!SnesDs_ReadMixerGain(sh, &gain) && gain == 99);
#endif
    SnesDs_Apu7Init(true);
    assert(sh->magic == SNESDS_SHARED_MAGIC);
    sh->ring_write = 10;
    sh->ring_read = 9;
    flushed = NULL;
#if SNESDS_DSP_MIX_GUARD
    assert(SnesDs_Volume() == 5 && sh->volume_cut == 95);
    assert(SnesDs_ReadMixerGain(sh, &gain) && gain == 32);
    static const uint8_t gains[] = {0, 1, 5, 11, 20, 32, 46, 62, 81, 103, 127};
    for (int step = -1; step <= kSnesDsVolumeMost + 1; ++step) {
        const int expected = step < 0 ? 0 : step > kSnesDsVolumeMost ? kSnesDsVolumeMost : step;
        SnesDs_SetVolume(step);
        assert(SnesDs_Volume() == expected);
        assert(SnesDs_ReadMixerGain(sh, &gain) && gain == gains[expected]);
        assert(flushed == sh && flush_size == 32);
        flushed = NULL;
    }
    sh->volume_cut = UINT32_MAX;
    assert(SnesDs_ReadMixerGain(sh, &gain) && gain == 0);
#else
    SnesDs_SetVolume(0);
    assert(!flushed && SnesDs_Volume() == kSnesDsVolumeMost && !sh->volume_cut);
#endif
    assert(sh->ring_write == 10 && sh->ring_read == 9);
}

#if SNESDS_APU_RECEIPTS
uint32_t g_snesds_apu_trace_frame;
uint32_t SnesDs_Clock(void) { return 0x12345678; }

static void CheckReceipts(void)
{
    SnesDsApuReceipts *p = ReceiptPage9();
    assert(p->magic == SNESDS_RECEIPTS_MAGIC && !p->count);
    p->mask = 8;
    p->from = 20;
    p->to = 21;
    // The first tracked PORT crosses the 32-bit ring counter wrap.
    Driver(3, 0x42000000);
    assert(p->ready == SNESDS_RECEIPTS_MAGIC);
    Sh()->ring_read = Sh()->ring_write = UINT32_MAX - 7u;
    g_snesds_apu_trace_frame = 19;
    SnesDs_Apu7Port(3, 0x42, 0);
    g_snesds_apu_trace_frame = 20;
    SnesDs_Apu7Port(1, 0x42, 0);
    assert(!p->count);
    SnesDs_Apu7Port(3, 0x42, 6);
    SnesDsApuWrite *w = &p->writes[0];
    SnesDsApuReceipt *r = &p->replies[0];
    assert(p->count == 1 && !r->flags && w->frame == 20 && w->tick == 0x12345678);
    assert(w->target_lo == 6 && w->port_value == 0x342 && w->ring_end == 1);
    TIMER_DATA(0) = 10;
    Drain();
    assert(r->ring_end == w->ring_end && r->port_value == w->port_value);
    assert(r->flags == SNESDS_RECEIPT_QUEUED && r->queued_tick == 10);
    SnesDs_Apu7Run(192);
    Drain();
    assert(r->flags == SNESDS_RECEIPT_QUEUED); // a stale equal reply proves nothing
    TIMER_DATA(0) = 47;
    SnesDs_Apu7Run(128);
    Drain();
    unsigned flags = SNESDS_RECEIPT_QUEUED | SNESDS_RECEIPT_APPLIED |
                     SNESDS_RECEIPT_READ | SNESDS_RECEIPT_MATCH;
#if SNESDS_EARLY_ECHO_MASK & 8
    flags |= SNESDS_RECEIPT_PROVEN;
#endif
    assert(r->flags == flags && r->applied_cycle > 192 && r->read_tick == 47);
    assert(r->read_cycle >= r->applied_cycle && r->match_cycle == r->read_cycle + 3);
    const SnesDsApuReceipt first = *r;

    // Equal commands at one boundary. Only the second can be read.
    g_snesds_apu_trace_frame = 21;
    SnesDs_Apu7Port(3, 0x42, 0);
    SnesDs_Apu7Port(3, 0x42, 0);
    SnesDs_Apu7Run(128);
    Drain();
    assert(r[1].flags == (SNESDS_RECEIPT_QUEUED | SNESDS_RECEIPT_APPLIED | SNESDS_RECEIPT_REPLACED));
    assert(r[2].flags == flags && r[2].read_cycle > first.read_cycle);
    assert(r[2].ring_end != r[1].ring_end);
    SnesDs_Apu7Port(3, 0x43, 100);
    SnesDs_Apu7Reset();
    Drain();
    assert(r[3].flags == (SNESDS_RECEIPT_QUEUED | SNESDS_RECEIPT_CLEARED));
    // The queue applies its oldest write under pressure. The trace never
    // reuses a slot, and no missing ticket changes the audio stream.
    Driver(3, 0);
    for (unsigned i = 0; i <= PORTQ; ++i) SnesDs_Apu7Port(3, i, 10);
    Drain();
    assert(r[4].flags & SNESDS_RECEIPT_FORCED);
    while (p->count < SNESDS_RECEIPTS_MAX) SnesDs_Apu7Port(3, 0x77, 10);
    SnesDs_Apu7Port(3, 0x55, 10);
    SnesDs_Apu7Run(512);
    Drain();
    assert(p->dropped == 1 && p->scalar == SNESDS_RECEIPTS_MAX + 1);
    assert(s_out[3] == 0x55 && !memcmp(r, &first, sizeof first));
    assert(!(r[SNESDS_RECEIPTS_MAX - 1].flags & SNESDS_RECEIPT_READ));
    g_snesds_apu_trace_frame = 22;
    SnesDs_Apu7Port(3, 0x66, 0);
    Drain();
    assert(p->dropped == 1);
    SnesDs_Apu7Reset();
    Drain();
}
#endif

// The host may reuse the mode port on the first sample after the command
// echo. Exercise different alignments of the boot wait and the port queue.
static void CheckBootHandoff(void)
{
    for (unsigned sample = 94; sample < 101; ++sample) {
        for (unsigned execute = 0; execute < 2; ++execute) {
            Reset();
            RunTo(sample * 32u);
            assert(s_out[0] == 0xaa && s_out[1] == 0xbb);
            s_ram[0x400] = 0x2f; // BRA to self
            s_ram[0x401] = 0xfe;
            PushNumberedPort(2, 0, 1, sample);
            PushNumberedPort(3, 5, 1, sample);
            PushNumberedPort(1, 1, 1, sample);
            PushNumberedPort(0, 0xcc, 1, sample);
            RunTo(s_now + 64);
            assert(s_out[0] == 0xcc);
            PushNumberedPort(1, 0x76, 2, 0);
            PushNumberedPort(0, 0, 2, 0);
            RunTo(s_now + 128);
            assert(s_ram[0x500] == 0x76 && s_out[0] == 0);
            PushNumberedPort(2, 0, 2, 0);
            PushNumberedPort(3, 4, 2, 0);
            PushNumberedPort(1, !execute, 3, 0);
            PushNumberedPort(0, 3, 3, 0);
            for (unsigned t = 0; t < 100 && s_out[0] != 3; ++t)
                RunTo(s_now + 1);
            assert(s_out[0] == 3);
            PushNumberedPort(1, execute, 4, 0);
            PushNumberedPort(0, 0, 4, 0);
            RunTo(s_now + 128);
            if (execute)
                assert(s_cpu.pc == 0x400 && s_ram[0x400] == 0x2f && s_out[0] == 3);
            else
                assert(s_cpu.pc >= 0xffc0 && s_ram[0x400] == 0 && s_out[0] == 0);
        }
    }
    Reset();
}

// Each byte is echoed before it is stored, and a host that answers at once gets the
// next echo 25 cycles later, or 31 when the address crosses a page.
static void CheckBootLoop(void)
{
    Reset();
    RunTo(4096);
    assert(s_out[0] == 0xaa && s_out[1] == 0xbb);
    s_in[2] = 0; s_in[3] = 5; s_in[1] = 1; s_in[0] = 0xcc;
    RunTo(s_now + 64);
    assert(s_out[0] == 0xcc);
    for (unsigned i = 0; i < 600; ++i) {
        const uint8_t value = (uint8_t)(i * 91u + 5u), token = (uint8_t)i;
        s_ram[0x500 + i] = (uint8_t)~value;
        s_in[1] = value;
        s_in[0] = token;
        unsigned cycles = 0;
        for (; s_out[0] != token; ++cycles) {
            assert(cycles < 100);
            RunTo(s_now + 1);
        }
        assert(s_ram[0x500 + i] == (uint8_t)~value);
        if (i) {
            assert(cycles <= (token ? 25u : 31u));
            assert(s_ram[0x4ff + i] == (uint8_t)((i - 1u) * 91u + 5u));
        }
    }
    Reset();
}

#if SNESDS_APU_ORDERED
#ifdef SPC7_ORDERED_POLLS
// One-slot runs cannot skip an opcode. Compare a single ordered command
// with that control at each interruption, including a 32-bit clock wrap.
static void CheckRepeat(void)
{
    static const uint8_t wait[] = {0xeb,0xfd,0xf0,0xfc,0xcb,0xf4,0xff};
    static const uint8_t absolute[] = {0xec,0xff,0,0xf0,0xfb,0xcb,0xf4,0xff};
    // Zero A, test timer and input, call a port publisher and repeat.
    static const uint8_t loop[] = {0xe8,0,0x2e,0xff,8,0x2e,0xf6,5,0x3f,0x40,2,0x2f,0xf3,0xff};
    static const uint8_t publish[] = {0xfa,0x29,0xf7,0x6f};
    static uint8_t ram[65536];
    Cpu7 cpu;
    Timer7 timers[3];
    uint8_t out[4];
    uint64_t sync, next;
    for (unsigned mode = 0; mode < 4; ++mode) {
        for (unsigned cut = 1; cut <= 320; ++cut) {
            for (unsigned batch = 0; batch < 2; ++batch) {
                Reset();
                s_cpu.pc = 0x200;
                s_cpu.sp = mode == 3 ? 0 : 0xee;
                if (!mode) memcpy(s_ram + 0x200, wait, sizeof wait);
                else if (mode == 1) memcpy(s_ram + 0x200, absolute, sizeof absolute);
                else {
                    memcpy(s_ram + 0x200, loop, sizeof loop);
                    memcpy(s_ram + 0x240, publish, sizeof publish);
                    s_ram[0x29] = 0x35;
                }
                s_timer[0] = (Timer7){.enabled = true, .target = 2};
                s_timer[2] = (Timer7){.enabled = mode != 3, .target = mode == 1 ? 0 : 13,
                                      .divider = mode == 1 ? 248 : 0};
                const uint64_t base = mode ? UINT32_MAX - 95u : 0;
                s_timer_sync = s_now = base;
                s_next_op += base;
                if (batch) RunAtTo(base + cut);
                else for (unsigned i = 1; i <= cut; ++i) RunAtTo(base + i);
                if (mode >= 2) {
                    if (batch && cut == 320 && mode == 3) {
                        assert(s_repeat.head == 0x200 && s_out[3] == 0x35);
                        DataWrite(0x241, 0x28);
                        assert(!s_repeat.head);
                        RunAtTo(base + 520);
                        assert(s_repeat.head == 0x200 && !s_out[3]);
                        WriteSlow(0x241, 0x29, base + 520);
                        assert(!s_repeat.head);
                    } else if (!batch && cut == 320 && mode == 3) {
                        DataWrite(0x241, 0x28);
                        for (unsigned i = 321; i <= 520; ++i) RunAtTo(base + i);
                        WriteSlow(0x241, 0x29, base + 520);
                    }
                    ApplyPort(&(PortWrite7){.port = 2, .val = 1});
                    const uint64_t end = s_now + 80;
                    if (batch) RunAtTo(end);
                    else while (s_now < end) RunAtTo(s_now + 1);
                    assert(s_cpu.stopped);
                }
                if (!batch) {
                    cpu = s_cpu;
                    memcpy(timers, s_timer, sizeof timers);
                    memcpy(out, s_out, sizeof out);
                    memcpy(ram, s_ram, sizeof ram);
                    sync = s_timer_sync;
                    next = s_next_op;
                } else {
                    assert(!memcmp(&cpu, &s_cpu, sizeof cpu));
                    assert(!memcmp(timers, s_timer, sizeof timers));
                    assert(!memcmp(out, s_out, sizeof out));
                    assert(!memcmp(ram, s_ram, sizeof ram));
                    assert(sync == s_timer_sync && next == s_next_op);
                }
            }
        }
    }
}
#endif

// An older ARM9 has zero in the request word. A firmware with a
// different reply layout also refuses the request. Probe through the
// real ring and verify that neither case writes into the extension.
static void CheckOrderedPair(void)
{
    _Static_assert(offsetof(SnesDsShared, ordered_fault) + 8 == sizeof(SnesDsShared),
                   "ordered reply follows the legacy fields");
    _Static_assert(sizeof(SnesDsShared) <= SNESDS_PACKET_REQUEST_OFFSET,
                   "ARM7 reply must fit before packet requests");
    SnesDsShared *sh = Sh();
    assert(sh->arm7_ready == SNESDS_ORDERED_ABI);
    for (unsigned trial = 0; trial < 2; ++trial) {
        sh->pad9[0] = trial ? SNESDS_ORDERED_ABI ^ 4u : 0;
        sh->ordered_fault = sh->ordered_next = 0x12345678;
        SnesDs_Apu7SetLivePorts();
        assert(sh->arm7_ready == 1 && sh->ring_read == sh->ring_write);
        assert(!s_backend.run_at && !s_backend.port_at && !s_backend.stable_at);
        assert(sh->ordered_fault == 0x12345678 && sh->ordered_next == 0x12345678);
        assert(s_backend.read_ports && s_backend.run);
    }
    // Setup in the order used by the regular runner.
    SnesDs_Apu7Init(true);
    assert(s_backend.run_at && s_backend.port_at && s_backend.stable_at);
    Driver(0, 0);
    SnesDs_Apu7Run(8);
    RunAt(1);
    assert(PortAt(0, false, 0) < 0 && sh->ordered_fault == 0xff && s_now == 8);
    SnesDs_Apu7Reset();
    Drain();
    assert(!sh->ordered_fault && !s_now);
    // Switching in the other direction must not execute a regular
    // opcode while an ordered operand is still pending. After refusal
    // even an upload containing a RESET word cannot resume execution.
    Driver(0, 0);
    RunAt(8);
    SnesDs_Apu7Run(11);
    SnesDs_Apu7Port(1, 3, 0);
    const uint32_t fake_reset = (uint32_t)SNESDS_MSG_RESET << 28;
    SnesDs_Apu7WriteAram(0x200, (const uint8_t *)&fake_reset, 4);
    Drain();
    assert(sh->ordered_fault == 0xff && s_now == 8 && s_cpu.pc == 0x200);
    assert(s_qt == s_qh && s_ram[0x200] == 0xe4);
    SnesDs_Apu7Run(1);
    SnesDs_Apu7Reset();
    Drain();
    assert(!sh->ordered_fault && !s_now);
}

static void CheckOrderedProgress(void)
{
    Driver(0, 0);
    SnesDsShared *sh = Sh();
    sh->ring_read = sh->ring_write = UINT32_MAX - 12u;
    // The last command changes the reply. A prefix is not a completed sync.
    for (unsigned i = 0; i < 20; ++i) RunAt(8192);
    PortAt(0, true, 0x67);
    RunAt(64);
    SnesDs_Apu7Flush();
    Spc7_Pump();
    assert(sh->ring_read != sh->ring_write && s_now > 0 && s_now < 20u * 8192u);
    assert(!s_out[0] && !sh->ordered_fault);
    const uint32_t before = g_snesds_apu7_sync_tries;
    pump_delay = 1;
    assert(PortAt(0, false, 0) == 0x67);
    pump_delay = 0;
    assert(g_snesds_apu7_sync_tries - before >= 1048576u);
    assert(sh->ring_read == sh->ring_write && !sh->ordered_fault);
    assert(s_now == 20u * 8192u + 64u);
    Drain();

    // A stalled consumer must time out after the original interval.
    RunAt(64);
    pump_delay = 1;
    expect_abort = true;
    if (setjmp(watchdog) == 0) {
        Sync();
        assert(false);
    }
    expect_abort = false;
    assert(pump_delay == 1048577u && sh->ring_read != sh->ring_write);
    pump_delay = 0;
    Drain();
    assert(sh->ring_read == sh->ring_write && !sh->ordered_fault);
}

static void CheckOrderedPorts(void)
{
#ifdef SPC7_ORDERED_POLLS
    CheckRepeat();
#endif
    // STOP and SLEEP must retire once even when the command has time left.
    for (unsigned i = 0; i < 2; ++i) {
        Driver(0, 0);
        const uint8_t halt[] = {i ? 0xef : 0xff, 0x8f, 0x9a, 0xf4};
        memcpy(s_ram + 0x200, halt, sizeof halt);
        g_sr_apu_backend->run_at(64);
        assert(!g_sr_apu_backend->port_at(0, false, 0));
        assert(s_cpu.stopped && s_cpu.pc == 0x201);
    }
    // MOV A,dp starts at 7, samples at 9. MOV dp,A starts at 10
    // and publishes at 13. A CPU write advances no extra SPC cycles.
    for (unsigned port = 0; port < 4; ++port) {
        Driver(port, 0);
        Sh()->ring_read = Sh()->ring_write = UINT32_MAX - 1u;
        g_sr_apu_backend->run_at(8);
        g_sr_apu_backend->port_at(port, true, 0x41);
        g_sr_apu_backend->run_at(1);
        g_sr_apu_backend->port_at(port, true, 0x54);
        g_sr_apu_backend->run_at(1);
        g_sr_apu_backend->port_at(port, true, 0x63);
        g_sr_apu_backend->run_at(3);
        assert(!g_sr_apu_backend->port_at(port, false, 0));
        assert(s_now == 13 && s_qh == s_qt && s_in[port] == 0x63);
        g_sr_apu_backend->run_at(1);
        assert(g_sr_apu_backend->port_at(port, false, 0) == 0x54);
        Drain();
        assert(s_now == 14 && Sh()->ring_read == Sh()->ring_write);
    }
    // A timer read and a taken BEQ occupy seven cycles. Even while
    // the timer is zero, preserve the boundary before each branch.
    Driver(0, 0);
    const uint8_t wait[] = {0xe4, 0xfd, 0xf0, 0xfc};
    memcpy(s_ram + s_cpu.pc, wait, sizeof wait);
    s_timer[0].enabled = true;
    s_timer[0].target = 30;
    g_sr_apu_backend->run_at(10);
    Drain();
    assert(s_next_op == 10 && s_cpu.pc == 0x202);
    g_sr_apu_backend->run_at(1);
    Drain();
    assert(s_next_op == 14 && s_cpu.pc == 0x200);
#ifdef SNESRECOMP_DSP_ENV_H
    // MOV dp,dp must not write a placeholder for a refused OUTX read
    // into an output latch within the very same opcode.
    Driver(0, 0x55);
    const uint8_t refused[] = {0xfa, 0xf3, 0xf4};
    memcpy(s_ram + s_cpu.pc, refused, sizeof refused);
    s_dsp_adr = 9;
    RunAt(32);
    assert(PortAt(0, false, 0) < 0 && Sh()->ordered_fault == 10);
    assert(s_out[0] == 0x55 && (uint8_t)Sh()->spc_ports == 0x55);
    // The playback stub has no live envelope. Read the guest result,
    // revoke it with an upload, and verify refusal survives until reset.
    Driver(0, 0);
    const uint8_t watch[] = {0xe4,0xf3,0xc4,0xf4,0x2f,0xfa};
    memcpy(s_ram + s_cpu.pc, watch, sizeof watch);
    s_ram[0x1001] = s_ram[0x1003] = 0x20;
    s_ram[0x2000] = 3;
    RunAtTo(0);
    s_t = 0;
    IoWrite(0xf2, 0x6c); IoWrite(0xf3, 0x20);
    IoWrite(0xf2, 0x5d); IoWrite(0xf3, 0x10);
    IoWrite(0xf2, 7); IoWrite(0xf3, 127);
    IoWrite(0xf2, 0x4c); IoWrite(0xf3, 1);
    IoWrite(0xf2, 0x88); // mirrored DSP read
    g_sr_apu_backend->run_at(512);
    assert(g_sr_apu_backend->port_at(0, false, 0) == 127);
    const uint8_t changed = 1;
    SnesDs_Apu7WriteAram(0x2000, &changed, 1);
    g_sr_apu_backend->run_at(32);
    assert(g_sr_apu_backend->port_at(0, false, 0) < 0 && Sh()->ordered_fault == 9);
    assert(g_sr_apu_backend->port_at(0, false, 0) < 0);
    SnesDs_Apu7Reset();
    assert(!g_sr_apu_backend->port_at(0, false, 0) && !Sh()->ordered_fault);
#endif
#ifdef SNESRECOMP_HAS_APU_STABLE_AT
    Driver(0, 0x4321);
    assert(!StableAt(0, 0x21));
    assert(!PortAt(0, true, 0x68));
    const uint32_t before = s_n;
    RunAt(2);
    RunAt(5);
    assert(s_n == before + 1 && (s_stage[before] & 0x0fffffffu) == 7);
    assert(PortAt(0, false, 0) == 0x21);
    // The instruction starting at seven has not sampled at nine.
    assert(StableAt(0, 0x21) == 3 && !StableAt(1, 0x43) && !StableAt(0, 0));
    uint32_t fence = Sh()->ring_write;
    RunAt(2);
    assert(PortAt(1, false, 0) == 0x43 && StableAt(1, 0x43) == 1);
    assert(Sh()->ring_write == fence && s_now == 7);
    RunAt(1);
    assert(!StableAt(0, 0x21));
    assert(PortAt(0, false, 0) == 0x21 && Sh()->ring_write != fence);
    assert(StableAt(0, 0x21) == 4 && !StableAt(1, 0x43));
    RunAt(3);
    assert(PortAt(0, false, 0) == 0x21);
    RunAt(1);
    assert(PortAt(0, false, 0) == 0x68);
    assert(StableAt(0, 0x68));
    assert(!PortAt(0, true, 0x68) && !StableAt(0, 0x68));
    assert(PortAt(0, false, 0) == 0x68 && StableAt(0, 0x68));
    const uint8_t replacement = 0xff;
    SnesDs_Apu7WriteAram(0x204, &replacement, 1);
    assert(!StableAt(0, 0x68));
    RunAt(32);
    assert(PortAt(0, false, 0) == 0x68 && !StableAt(0, 0x68));
    assert(!sr_spc_next_access(UINT64_MAX,UINT64_MAX,0x200,s_ram));
    assert(sr_spc_next_access(UINT32_MAX,UINT32_MAX,0x200,s_ram) == 3);
    SnesDs_Apu7Reset();
    assert(!StableAt(0, 0x68));
    Drain();
    const uint32_t word = (uint32_t)SNESDS_MSG_RUN_AT << 28 | 2;
    SnesDs_Apu7WriteAram(0x300, (const uint8_t *)&word, 4);
    const uint32_t after = s_n;
    RunAt(8191);
    RunAt(1);
    RunAt(1);
    assert(after && s_stage[after - 1] == word && s_n == after + 2);
    Drain();
    assert(!memcmp(s_ram + 0x300, &word, 4));
#endif
    // The sample-delivery API keeps its own timing.
    Driver(0, 0);
    SnesDs_Apu7Run(7);
    SnesDs_Apu7Port(0, 0x54, 0);
    SnesDs_Apu7Run(4);
    Drain();
    assert(s_qt - s_qh == 1 && !s_out[0]);
    SnesDs_Apu7SetPolicy(NULL);
    assert(!s_backend.run_at && !s_backend.port_at);
    SnesDs_Apu7SetLivePorts();
    Driver(0, 0);
}
#endif

int main(void)
{
    CheckBootHandoff();
    CheckBootLoop();
    CheckVolume();
    SnesDs_Apu7Init(true);
    assert(!Sh()->volume_cut);
    SnesDs_Apu7SetLivePorts();
#if SNESDS_APU_RECEIPTS
    CheckReceipts();
#endif
#if SNESDS_EARLY_ECHO_MASK & 8
    CheckUnwritten();
    CheckDeferredWrite();
    CheckDelayedSwap();
    CheckStableEcho();
    CheckRepeatedEffect();
    CheckUnrelatedReply();
#endif
    // Reset and observe occupy two words. The first PORT crosses UINT32_MAX.
    Sh()->ring_read = Sh()->ring_write = UINT32_MAX - 3u;
    CheckEcho(Staged);
    CheckEcho(PublishedWrite);
    CheckEcho(RetiredWrite);
    CheckSynchronousReads();
#if SNESDS_BATCH_APU_POLLS
    CheckBatchedPoll();
    CheckChangedPoll();
#endif
#if SNESDS_APU_WAITS
    CheckWaitPorts();
#endif
    CheckDriverChanges();
#if SNESDS_EARLY_ECHO_MASK & 8
    CheckProof();
    CheckRandom();
#endif
#if SNESDS_APU_ORDERED
    CheckOrderedPair();
    CheckOrderedPorts();
    CheckOrderedProgress();
#elif defined(SNESRECOMP_HAS_APU_PORT_AT)
    assert(!s_backend.run_at && !s_backend.port_at);
#ifdef SNESRECOMP_HAS_APU_STABLE_AT
    assert(!s_backend.stable_at);
#endif
    assert(!Sh()->pad9[0] && Sh()->arm7_ready == 1);
#endif
    printf("Live port checks passed (relaxed=%d, early mask=%#x)\n",
           SNESDS_RELAXED_PORTS, SNESDS_EARLY_ECHO_MASK);
}
