// Compare the actual ARM7 packet implementation to single-beat SPC700
// execution. No cartridge or DS SDK is needed by this host-only test.
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>
#ifndef SNESDS_ARM7_PACKET_BURST
#define SNESDS_ARM7_PACKET_BURST 1
#endif
#define SNESDS_TEST_IPL_PACKETS 1
#define SNESDS_BATCH_APU_POLLS 1
#define SNESDS_ARM7_LIVE_BURST 1
#define SNESDS_CHUNK_APU_TRANSFERS 1
#define SNESRECOMP_APU_IPL_BYTES 1
#ifndef SNESDS_ARM7_IPL_HANDSHAKE
#define SNESDS_ARM7_IPL_HANDSHAKE 1
#endif
#if SNESDS_ARM7_IPL_HANDSHAKE == 2
static unsigned computed;
#define SPC7_IPL_COMPUTED(n) (computed += (n))
#endif
#include "snesds_shared.h"
#if SNESDS_APU_RECEIPTS
#include "snesds_apu_receipts.h"
#endif
#include "snesrecomp/apu_packets.h"
#undef SNESDS_SHARED_ARM7
static struct {
    uint8_t pad[SNESDS_PACKET_REQUEST_OFFSET];
    SrApuPacketRequest request;
    uint8_t gap[SNESDS_PACKET_REPLY_OFFSET - SNESDS_PACKET_REQUEST_OFFSET - sizeof(SrApuPacketRequest)];
    SrApuPacketReply reply;
#if SNESDS_APU_RECEIPTS
    uint8_t reserve[SNESDS_RECEIPTS_OFFSET - SNESDS_PACKET_REPLY_OFFSET - sizeof(SrApuPacketReply)];
    SnesDsApuReceipts receipts;
#endif
} shared;
#define SNESDS_SHARED_ARM7 ((uintptr_t)&shared)
#define SPC7_H
#define ARM7_COLD
#define ARM7_UPLOAD
static unsigned Clock7(void) { return 0; }
static void Dsp7_Reset(void) {}
static uint8_t Dsp7_Read(uint8_t r) { (void)r; abort(); }
static void Dsp7_Write(uint8_t r, uint8_t v, uint64_t t) { (void)r; (void)v; (void)t; abort(); }
static void Dsp7_SamplesChanged(void) { abort(); }
#include "spc7.c"

static unsigned driver, trial, prefix;

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "Packet check failed at %d: %s (pc %04x, y %u, driver %u trial %u prefix %u)\n", \
    __LINE__, #x, s_cpu.pc, s_cpu.y, driver, trial, prefix); exit(1); } } while (0)

#if SNESDS_ARM7_PACKET_BURST
#define POLL_STATE(X) X(s_poll_stop)
#else
#define POLL_STATE(X)
#endif
#if SNESDS_EARLY_ECHO_MASK
#define PROOF_STATE(X) X(s_port_write) X(s_port_proof) X(s_echo_number) X(s_echo_port) X(s_echo_cycle)
#else
#define PROOF_STATE(X)
#endif
#define STATE(X) POLL_STATE(X) PROOF_STATE(X) X(s_cpu) X(s_ram) X(s_hidden) X(s_dsp) X(s_dsp_adr) X(s_timer) X(s_timer_sync) \
    X(s_live_ports) X(s_rom_readable) X(s_sample_data_pending) X(s_in) X(s_out) X(s_port_reads) \
    X(s_port_ack) X(s_port_transactions) X(s_port_echoes) X(s_t) X(s_now) X(s_next_op) \
    X(s_qh) X(s_qt) X(s_q) X(s_swap)
#define FIELD(v) __typeof__(v) v;
typedef struct { STATE(FIELD) } Snapshot;
#define SAVE(v) memcpy(&snap->v, &v, sizeof v);
#define RESTORE(v) memcpy(&v, &snap->v, sizeof v);
#define COMPARE(v) CHECK(memcmp(&snap->v, &v, sizeof v) == 0);
static void save(Snapshot *snap) { STATE(SAVE) }
static void restore(const Snapshot *snap) { STATE(RESTORE) }
static void compare(const Snapshot *snap) { STATE(COMPARE) }
static unsigned accepted, checked, attempts, excluded;
static uint32_t seed = 0xc4d13u;
static uint32_t rnd(void) { seed = seed * 1664525u + 1013904223u; return seed; }

static PacketClock new_clock(uint64_t phase)
{
    const uint64_t step = 16u * SR_APU_PACKET_PHASE_UNIT / 7u;
    return (PacketClock){ .phase_step = step, .phase_after_first =
        (phase + step) % SR_APU_PACKET_PHASE_UNIT, .first_cycles =
        (unsigned)((phase + step) / SR_APU_PACKET_PHASE_UNIT) };
}

// Snapshot a single speculative transaction, then run the ordinary SPC
// interpreter one port access at a time. The scalar result feeds the next byte.
static bool one(PacketClock *clock, SrApuPacketRequest *state, uint8_t token, uint8_t next,
                SrApuPacketTiming *timing)
{
    static Snapshot initial, actual;
    save(&initial);
    PacketClock fast = *clock;
    SrApuPacketRequest copy = *state;
    SrApuPacketTiming out = {0};
    bool ok = TryIplByte(&fast, &copy, token, next, &out);
    ++attempts;
    if (ok) {
        ++accepted;
        save(&actual);
        restore(&initial);
    } else {
        compare(&initial);
        CHECK(!memcmp(state, &copy, sizeof copy) && !memcmp(clock, &fast, sizeof fast));
    }
    const PacketClock start = *clock;
    unsigned polls = 0;
    do {
        PacketBeat(clock);
        ObservePorts(1u);
        ++polls;
        if (ok) {
            // Each suppressed poll must have seen the old value. Check the
            // exact bus beat, including polls at the ACK opcode's start.
            uint64_t phase;
            const unsigned elapsed = PacketSpan(&start, polls, &phase);
            CHECK(initial.s_now + elapsed == s_now && phase == clock->phase);
            CHECK(polls <= out.polls);
            CHECK(s_out[0] == (polls < out.polls ? initial.s_out[0] : token));
            CHECK((s_now > actual.s_t) == (s_out[0] == token));
            ++checked;
        }
    } while (s_out[0] != token && polls < 256);
    CHECK(s_out[0] == token);
    timing->polls = polls;
    PacketBeat(clock);
    timing->data_cycle = timing->token_cycle = clock->elapsed;
    const uint64_t sample = state->sample_clock + ((state->dsp_slot + clock->elapsed) >> 5);
    timing->target[1] = PacketWrite(state, sample, 1, next);
    timing->target[0] = PacketWrite(state, sample, 0, (uint8_t)(token + 1u));
    if (ok) {
        compare(&actual);
        CHECK(!memcmp(&fast, clock, sizeof fast));
        CHECK(!memcmp(&copy, state, sizeof copy));
        CHECK(!memcmp(timing, &out, sizeof out));
    }
    return ok;
}

static void boot(void)
{
    // Reset discards live entries, but their storage can still contain
    // nonzero numbers from an earlier stream of scalar port writes.
    Reset();
    for (unsigned q = 0; q < PORTQ; ++q)
        PushNumberedPort(q & 3u, 0x42, q + 1, 10000);
    Reset();
    s_live_ports = true;
    RunTo(5000);
    CHECK(s_out[0] == 0xaa && s_out[1] == 0xbb);
    ObservePorts(3);
    PushPort(2, 0, 0);
    PushPort(3, 2, 0);
    PushPort(1, 1, 0);
    PushPort(0, 0xcc, 0);
    RunTo(5200);
    CHECK(s_out[0] == 0xcc);
    ObservePorts(1);
    PushPort(1, 0x45, 0);
    PushPort(0, 0, 0);
    CHECK(s_rom_readable && Spc7IplMapped(s_ram));

    uint64_t phase = 0;
    SrApuPacketRequest state = {.format = SR_APU_PACKET_IPL_BYTE, .minimum_dwell = 128,
                                .maximum_lead = 8u * 2048u};
    uint8_t token = 0;
    for (unsigned packet = 0; packet < 1024; ++packet) {
        static Snapshot before, expected;
        save(&before);
        PacketClock clock = new_clock(phase);
        state.count = 1 + rnd() % SR_APU_PACKET_WORDS;
        state.sample_clock = s_now >> 5;
        state.dsp_slot = s_now & 31u;
        state.token = token;
        state.first_cycles = clock.first_cycles;
        state.phase_step = clock.phase_step;
        state.phase_after_first = clock.phase_after_first;
        for (unsigned i = 0; i < state.count; ++i) state.words[i] = i % 3 ? rnd() >> 24 : 0;
        shared.request = state;
        SrApuPacketReply result = {0};
        memset(&shared.reply, 0, sizeof shared.reply);
        for (unsigned i = 0; i < state.count; ++i) {
            one(&clock, &state, token, state.words[i], &result.packets[i]);
            result.last_reply = token++;
        }
        result.phase = phase = clock.phase;
        result.count = state.count;
        result.elapsed_cycles = clock.elapsed;
        save(&expected);
        restore(&before);
#if SNESDS_APU_RECEIPTS && SNESDS_ARM7_IPL_HANDSHAKE == 2
        // Switching from scalar writes to computed IPL transfers must
        // retire the tickets without fabricating driver read times.
        if (packet == 1) {
            CHECK(s_qt - s_qh == 2);
            s_q[s_qh & (PORTQ - 1u)].ticket = 1;
            s_q[(s_qh + 1u) & (PORTQ - 1u)].ticket = 2;
        }
#endif
        TransferPackets();
#if SNESDS_ARM7_IPL_HANDSHAKE == 2
#if SNESDS_APU_RECEIPTS
        if (packet == 1) {
            CHECK(shared.receipts.replies[0].flags == SNESDS_RECEIPT_COMPUTED);
            CHECK(shared.receipts.replies[1].flags == SNESDS_RECEIPT_COMPUTED);
        }
#endif
        // Only pending writes are observable. The computed run skips materializing
        // writes that were consumed before the end of the packet.
        CHECK(s_qt == expected.s_qt && s_qh == expected.s_qh && s_qt - s_qh <= PORTQ);
        for (uint32_t q = s_qh; q != s_qt; ++q)
            CHECK(!s_q[q & (PORTQ - 1u)].number);
        for (uint32_t q = s_qt; q != s_qh + PORTQ; ++q)
            expected.s_q[q & (PORTQ - 1u)] = s_q[q & (PORTQ - 1u)];
#endif
        compare(&expected);
        CHECK(!memcmp(&result, &shared.reply, sizeof result));
    }
#if SNESDS_ARM7_IPL_HANDSHAKE == 2
    CHECK(computed > 0);
    printf("Multi-byte IPL computed %u bytes against the single-beat oracle\n", computed);
#endif
    CHECK(accepted * 100u > attempts * 95u);
    printf("IPL from reset, %u of %u bytes accelerated, %u poll responses checked\n",
           accepted, attempts, checked);
}

static void boundaries(void)
{
    for (unsigned i = 0; i < 16384; ++i) {
        uint8_t token = (uint8_t)(1 + rnd() % 255);
        s_cpu.pc = (i & 1u) ? 0xfff3 : 0xfff5;
        s_cpu.y = token - 1u;
        s_cpu.a = rnd();
        s_cpu.zv = s_cpu.nv = rnd();
        s_ram[0] = 0x30;
        s_ram[1] = 0x24;
        s_now = (UINT64_C(1) << 35) + 1024u * i;
        s_next_op = s_now + (i >> 1) % 8;
        s_port_echoes[0] = 0;
        s_port_ack = rnd() & 15;
        s_port_reads = rnd() & 15;
        for (unsigned j = 0; j < 4; ++j) s_port_transactions[j] = (rnd() >> 16) & 15;
        s_out[0] = s_in[0] = token - 1u;
        s_in[1] = rnd();
        const uint64_t when = s_now + (i >> 4) % 257;
        s_qh = UINT32_MAX - (i & (PORTQ - 1));
        s_qt = s_qh + 2;
        s_q[s_qh & (PORTQ - 1)] = (PortWrite7){.visible_after = when, .port = 1,
            .val = i & 2 ? s_in[1] : (uint8_t)rnd()};
        s_q[(s_qh + 1) & (PORTQ - 1)] = (PortWrite7){.visible_after = when, .port = 0, .val = token};
        SrApuPacketRequest request = { .sample_clock = s_now >> 5, .dsp_slot = i & 31u,
            .port_clock = (s_now >> 5) + i % 8, .valid_mask = 7, .last_values = rnd(),
            .minimum_dwell = 128, .maximum_lead = 16384 };
        PacketClock clock = new_clock((((uint64_t)rnd()<<32) | rnd()) % SR_APU_PACKET_PHASE_UNIT);
        SrApuPacketTiming timing = {0};
        CHECK(one(&clock, &request, token, rnd(), &timing));
    }
    printf("Including boundary cases, %u transactions and %u poll responses checked\n", attempts, checked);
}

// Use a real packet entry, with every steady-state condition satisfied
// except the ROM identity or request kind. Reach the interpreter's STOP
// through the modified boot ROM and compare a genuine timeout. A request
// for a word must perform the data and token writes on separate beats.
static void other_paths(uint8_t token)
{
    static Snapshot initial, expected;
    for (unsigned word = 0; word < 2; ++word) {
        save(&initial);
        PacketClock clock = new_clock(0);
        SrApuPacketRequest req = { .count = 1, .token = token, .words = {0x4567},
            .phase_step = clock.phase_step, .first_cycles = clock.first_cycles,
            .phase_after_first = clock.phase_after_first,
            .format = word ? SR_APU_PACKET_WORD : SR_APU_PACKET_IPL_BYTE };
        shared.request = req;
        memset(&shared.reply, 0, sizeof shared.reply);
        if (!word) s_ram[0xfff5] = 0xff; // STOP
        SrApuPacketReply result = {0};
        unsigned polls = 0;
        do {
            PacketBeat(&clock);
            ObservePorts(1u);
            ++polls;
        } while (s_out[0] != token && polls < 256);
        result.last_reply = s_out[0];
        if (word) {
            CHECK(s_out[0] == token);
            result.count = 1;
            SrApuPacketTiming *t = &result.packets[0];
            t->polls = polls;
            PacketBeat(&clock);
            t->data_cycle = clock.elapsed;
            t->target[2] = PacketWrite(&req, clock.elapsed >> 5, 2, 0x45);
            t->target[1] = PacketWrite(&req, clock.elapsed >> 5, 1, 0x67);
            PacketBeat(&clock);
            t->token_cycle = clock.elapsed;
            t->target[0] = PacketWrite(&req, clock.elapsed >> 5, 0, token+1);
        } else {
            CHECK(s_cpu.stopped && polls == 256 && s_out[0] != token);
            result.tail_polls = polls;
        }
        result.elapsed_cycles = clock.elapsed;
        result.phase = clock.phase;
        save(&expected);
        restore(&initial);
        if (!word) s_ram[0xfff5] = 0xff;
        TransferPackets();
        compare(&expected);
        CHECK(!memcmp(&result, &shared.reply, sizeof result));
        restore(&initial);
    }
    puts("Changed ROM timeout and two-beat word packet matched");
}

static void guards(void)
{
    const uint8_t token = 34;
    s_cpu.pc = 0xfff5;
    s_out[0] = s_in[0] = s_cpu.y = token - 1u;
    s_next_op = s_now + 1;
    s_qh = 0;
    s_qt = 2;
    s_q[0] = (PortWrite7){.visible_after = s_now+8, .port = 1, .val = 0xab};
    s_q[1] = (PortWrite7){.visible_after = s_now+8, .port = 0, .val = token};
    PacketClock clock = new_clock(0);
    SrApuPacketRequest request = {0};
    SrApuPacketTiming timing = {0};
    static Snapshot before;
    save(&before);
#define REJECT(mod) do { \
    restore(&before); PacketClock test = clock; mod; save(&bad); \
    CHECK(!TryIplByte(&test, &request, token, 3, &timing)); \
    compare(&bad); ++excluded; \
} while (0)
    static Snapshot bad;
    REJECT(s_rom_readable = false);
    REJECT(s_swap.on = true);
    REJECT(s_live_ports = false);
    REJECT(s_cpu.stopped = 1);
    REJECT(s_cpu.p = 1);
    REJECT(s_cpu.y++);
    REJECT(s_cpu.pc = 0xfff1);
    REJECT(s_cpu.pc = 0xfff6);
    REJECT(s_next_op = s_now + 8);
    REJECT(s_out[0]++);
    REJECT(s_in[0]++);
    REJECT(s_port_echoes[0] = 1);
    REJECT(s_qt = 3);
    REJECT(s_q[0].port = 2);
    REJECT(s_q[1].val++);
    REJECT(s_q[0].visible_after++);
    REJECT(s_q[0].visible_after = s_q[1].visible_after = s_now + 300);
    REJECT(s_ram[0] = 0xf4 - token; s_ram[1] = 0);
    REJECT(s_ram[0] = 0 - token; s_ram[1] = 0);  // the last byte at $00FF
    REJECT(s_ram[0] = 0xe0 - token; s_ram[1] = 255);
    REJECT(test.phase_step++);
    REJECT(test.first_cycles = 4);
    REJECT(test.phase_after_first = SR_APU_PACKET_PHASE_UNIT);
    restore(&before);
    other_paths(token);
    CHECK(TryIplByte(&clock, &request, token, 3, &timing));
    printf("Declined %u unsafe transactions without changing the SPC\n", excluded);
}

#if SNESDS_ARM7_PACKET_BURST
// ARAM-resident upload drivers. Each case starts with the boot ROM unmapped.
// These are SPC700 instructions, including real reads/writes to the I/O page.
enum Driver {
    Receive, Echo, Pulse, Clear, Pair, Wrong, Quiet, Sleep, Stop, TimerAbs, TimerDp,
    Full, Last, Late, Swap, DriverCount
};
static unsigned probes, taken, grouped, resumed;
static unsigned packets[2], words[2], timeouts[2], scalar_polls;
static void driver_start(uint8_t token)
{
    // CMP Y,$F4 / BNE wait. Scatter the payload to $0400+Y and $0500+Y,
    // echo Y, and wait for the next token. Exercise Y wrapping from $ff.
    static const uint8_t receive[] = {
        0x7e,0xf4, 0xd0,0xfc, 0xe4,0xf5, 0xd6,0,4, 0xe4,0xf6, 0xd6,0,5,
        0xcb,0xf4, 0xfc, 0x2f,0xed
    };
    static const uint8_t code[][16] = {
        [Echo]     = {0xfa,0xf5,0xf7, 0xfa,0xf4,0xf4, 0x2f,0xf8},
        [Pulse]    = {0xfa,0xf4,0xf4, 0x8f,0x55,0xf4, 0xcb,0xf4, 0x8f,0x66,0xf4, 0xff},
        [Clear]    = {0xfa,0xf4,0xf4, 0x8f,0x37,0xf1, 0xe4,0xff, 0xcb,0xf4, 0xff},
        [Pair]     = {0xba,0xf4, 0xda,0xf4, 0x2f,0xfa}, // MOVW YA,$F4 / MOVW $F4,YA
        [Wrong]    = {0x8f,0x55,0xf4, 0x2f,0xfb},
        [Quiet]    = {0x2f,0xfe},
        [Sleep]    = {0xef},
        [Stop]     = {0x00,0xff},
        [TimerAbs] = {0xe5,0xff,0, 0xf0,0xfb, 0xcb,0xf4, 0xff},
        [TimerDp]  = {0xe4,0xff, 0xf0,0xfc, 0xcb,0xf4, 0xff},
        [Full]     = {0xcb,0xf4, 0xfc, 0x2f,0xfb},
        [Last]     = {0xcb,0xf4, 0xff},
        [Late]     = {0xcb,0xf4, 0xff},
        [Swap]     = {0x00, 0x2f,0xfd, 0xcb,0xf4, 0xff},
    };
    Reset();
    s_live_ports = true;
    IoWrite(0xf1, 4);
    IoWrite(0xfc, 9);
    CHECK(!s_rom_readable);
    s_cpu.pc = 0x200;
    if (driver == Receive) memcpy(s_ram + s_cpu.pc, receive, sizeof receive);
    else memcpy(s_ram + s_cpu.pc, code[driver], sizeof code[0]);
    s_cpu.y = token;
    s_in[0] = token - 1;
    s_out[0] = token - 2;
    s_now = (UINT64_C(1) << 35) + 65536u * trial + ((trial * 13u) & 31u);
    s_next_op = s_now + trial % 5;
    s_t = s_timer_sync = s_now;
    s_qh = s_qt = UINT32_MAX - (trial % 8);
    if (driver == Swap) {
        s_swap.low = s_swap.high = 0x201;
        s_swap.repl = 0x203;
        s_swap.n = 0;
        s_swap.on = true;
    }
    if (driver == Full) {
        for (unsigned i = 0; i < PORTQ; ++i)
            PushPort(i & 3u, rnd() >> 24, (s_now >> 5) + 32u);
        return;
    }
    if (driver != Receive && driver != Last && driver != Late) {
        // Pre-existing evidence must be observed exactly once, even across
        // another F4 write, a host latch change or a CONTROL clear.
        s_port_transactions[0] = s_port_reads = 7;
        if (trial & 1) s_port_echoes[0] = 3;
        if (trial & 2) s_out[0] = token;
        if (trial & 4) s_live_ports = false;
    }
    const uint64_t at = (s_now >> 5) + trial % 8;
    PushPort(2, 0xb2, at);
    PushPort(1, 0xb1, at);
    if (trial & 8) PushPort(0, token ^ 0x80, at);
    PushPort(0, token, at + (trial & 1));
}

static unsigned individual(PacketClock *clock, uint8_t token, unsigned limit)
{
    for (unsigned i = 1; i <= limit; ++i) {
        PacketBeat(clock);
        ObservePorts(1);
        if (s_out[0] == token) return i;
    }
    return limit;
}

// Every live request has exactly 32 possible beat lengths. Compare the
// complete machine at the first qualifying read or the timeout boundary.
static void live_inputs(void)
{
    static Snapshot initial, expected;
    unsigned cases = 0;
    for (driver = 0; driver < DriverCount; ++driver)
    for (trial = 0; trial < 192; ++trial) {
        const uint32_t lengths = trial < 32 ? 1u << trial : rnd();
        const unsigned port = trial % 4;
        const bool word = (trial & 4) && port < 3;
        const bool changed = (trial & 8) != 0;
        driver_start(0x3a);
        const uint16_t output = s_out[port] | (word ? s_out[port+1] << 8 : 0);
        const uint16_t token = (trial & 16) ? output : 0x3a;
        const uint32_t command = port << 16 | word << 18 | changed << 19 | token;
        save(&initial);
        for (prefix = 1; prefix <= 32; ++prefix) {
            RunTo(s_now + 2u + ((lengths >> (prefix - 1u)) & 1u));
            const uint16_t value = s_out[port] | (word ? s_out[port+1] << 8 : 0);
            ObservePorts((word ? 3u : 1u) << port);
            if ((value == token) != changed || prefix == 32) break;
        }
        save(&expected);
        restore(&initial);
        CHECK(PollPorts(command, lengths) == prefix);
        CHECK(!s_live_stop && s_poll_stop == POLL_OFF);
        compare(&expected);
        ++cases;
    }
    printf("Verified %u live byte/word waits against scalar reads\n", cases);
}

// Restart at the same instruction for every prefix. Check the complete
// machine at each poll, including the first poll observing a short-lived ACK.
static void prefixes(PacketClock clock, uint8_t token)
{
    static Snapshot initial, expected;
    save(&initial);
    for (prefix = 1; prefix <= 256; ++prefix) {
        PacketClock fast = clock, slow = clock;
        unsigned total = 0;
        do {
            unsigned got = BurstPolls(&fast, token, prefix - total);
            CHECK(got <= prefix - total && s_poll_stop == POLL_OFF);
            if (!total) {
                ++probes;
                taken += got != 0;
                grouped += got > 1;
                if (!got) {
                    compare(&initial);
                    CHECK(!memcmp(&fast, &clock, sizeof fast));
                }
            } else if (got) ++resumed;
            // A nonmatching F4 write can interrupt a grant. The remainder
            // may require another grant or a scalar beat to clear evidence.
            total += got ? got : individual(&fast, token, 1);
        } while (total < prefix && s_out[0] != token);
        save(&expected);
        restore(&initial);
        CHECK(individual(&slow, token, prefix) == total);
        compare(&expected);
        CHECK(!memcmp(&fast, &slow, sizeof slow));
        restore(&initial);
    }
    prefix = 0;
}

// Independent scalar schedule. Reuse just the fixed-point beat and the
// individual latch write to retain the real queue and port deadline rules.
static void packet_reference(PacketClock clock, SrApuPacketRequest state, SrApuPacketReply *reply)
{
    bool word = state.format == SR_APU_PACKET_WORD;
    uint8_t token = state.token;
    reply->count = reply->tail_polls = 0;
    for (unsigned i = 0; i < state.count; ++i) {
        unsigned polls = individual(&clock, token, 256);
        scalar_polls += polls;
        reply->last_reply = s_out[0];
        if (s_out[0] != token) {
            reply->tail_polls = polls;
            break;
        }
        SrApuPacketTiming *t = &reply->packets[i];
        t->polls = polls;
        PacketBeat(&clock);
        t->data_cycle = clock.elapsed;
        uint64_t sample = state.sample_clock + ((state.dsp_slot + clock.elapsed) >> 5);
        if (word) t->target[2] = PacketWrite(&state, sample, 2, state.words[i] >> 8);
        t->target[1] = PacketWrite(&state, sample, 1, (uint8_t)state.words[i]);
        if (word) PacketBeat(&clock);
        t->token_cycle = clock.elapsed;
        sample = state.sample_clock + ((state.dsp_slot + clock.elapsed) >> 5);
        t->target[0] = PacketWrite(&state, sample, 0, ++token);
        ++reply->count;
    }
    reply->phase = clock.phase;
    reply->elapsed_cycles = clock.elapsed;
}

static void burst_guards(void)
{
    static Snapshot original;
    driver_start(0);
    save(&original);
    for (unsigned i = 0; i < 5; ++i) {
        PacketClock t = new_clock(0);
        unsigned limit = 256;
        if (i == 0) limit = 0;
        if (i == 1) limit = 257;
        if (i == 2) ++t.phase_step;
        if (i == 3) t.first_cycles = 0;
        if (i == 4) t.first_cycles = 4;
        PacketClock old = t;
        CHECK(!BurstPolls(&t, 0, limit));
        CHECK(!memcmp(&old, &t, sizeof old));
        compare(&original);
    }
}

static void bursts(void)
{
    burst_guards();
    static Snapshot initial, expected;
    for (driver = 0; driver < DriverCount; ++driver) {
        for (trial = 0; trial < 16; ++trial) {
            static const uint8_t tokens[] = {
                0xff,0xfe,0xfd,0xfc,0xfb,0xfa,0xf9,0xf8,0,1,0x55,0x66,0x7f,0x80,0xaa,0xbb
            };
            const uint8_t token = tokens[trial];
            driver_start(token);
            PacketClock clock = new_clock((((uint64_t)rnd()<<32) | rnd()) % SR_APU_PACKET_PHASE_UNIT);
            if (driver == Last || driver == Late) {
                uint64_t phase;
                s_next_op = s_now + PacketSpan(&clock, driver == Last ? 255 : 256, &phase);
            }
            PacketClock start = clock;
            if ((trial & 1u) && driver != Last && driver != Late) {
                // A subsequent token within a request uses the ongoing phase.
                start.elapsed = 17;
                start.phase = clock.phase_after_first;
            }
            prefixes(start, token);
            if (driver == Receive) CHECK(grouped);
            save(&initial);
            for (unsigned word = 0; word < 2; ++word) {
                SrApuPacketRequest req = {
                    .sample_clock = s_now >> 5, .dsp_slot = s_now & 31u,
                    .count = SR_APU_PACKET_WORDS, .token = token,
                    .phase_step = clock.phase_step, .first_cycles = clock.first_cycles,
                    .phase_after_first = clock.phase_after_first,
                    .format = word ? SR_APU_PACKET_WORD : SR_APU_PACKET_IPL_BYTE,
                    .minimum_dwell = 128, .maximum_lead = 16384,
                    .valid_mask = 7, .last_values = rnd()
                };
                for (unsigned i = 0; i < req.count; ++i) req.words[i] = rnd() >> 16;
                shared.request = req;
                memset(&shared.reply, 0xa5, sizeof shared.reply);
                shared.reply.phase = clock.phase;
                SrApuPacketReply result = shared.reply;
                packet_reference(clock, req, &result);
                if (driver == Receive) CHECK(result.count == req.count);
                if (driver == Last) CHECK(result.count == 1 && result.packets[0].polls == 256);
                if (driver == Late) CHECK(!result.count && result.tail_polls == 256);
                save(&expected);
                restore(&initial);
                TransferPackets();
                compare(&expected);
                CHECK(!memcmp(&result, &shared.reply, sizeof result));
                CHECK(!memcmp(&req, &shared.request, sizeof req));
                restore(&initial);
                ++packets[word];
                words[word] += result.count;
                timeouts[word] += result.tail_polls != 0;
            }
        }
    }
    CHECK(resumed && words[0] && words[1] && timeouts[0] && timeouts[1]);
    printf("ARAM drivers: %u/%u burst prefixes accepted, %u multi-poll, %u continuations; "
           "%u byte + %u word requests, %u + %u tokens, %u + %u timeouts, %u scalar polls\n",
           taken, probes, grouped, resumed, packets[0], packets[1], words[0], words[1],
           timeouts[0], timeouts[1], scalar_polls);
}
#endif

// An IPL packet can unmap the boot ROM on its first store to CONTROL.
// RAM below the ROM can keep the same PC while running unrelated code.
// This catches engines that check IPL visibility only at packet entry.
static void unmap_during_packet(void)
{
    Reset();
    s_live_ports = true;
    s_t = s_now = s_next_op = s_timer_sync = 32;
    s_cpu.pc = 0xffeb;
    s_cpu.y = 1;
    s_cpu.p = 0;
    s_ram[0] = 0xf0;  // [$00]+Y now points to $F1
    s_ram[1] = 0;
    s_in[0] = s_in[1] = s_out[0] = 0;
    // The store follows the echo of 1. Hidden $FFF5: change the destination
    // page, increment Y, then STOP where IPL would go on to the next token.
    const uint8_t after[] = {0x8f, 2, 1, 0xfc, 0xff};
    memcpy(s_hidden + 0x35, after, sizeof after);
    PushPort(1, 0, 1);
    PushPort(0, 1, 1);
    PacketClock clock = new_clock(0);
    shared.request = (SrApuPacketRequest){
        .sample_clock = 1, .port_clock = 1, .first_cycles = clock.first_cycles,
        .token = 1, .count = 2, .format = SR_APU_PACKET_IPL_BYTE,
        .minimum_dwell = 128, .maximum_lead = 4264, .phase_step = clock.phase_step,
        .phase_after_first = clock.phase_after_first, .words = {0x77, 0x43},
        .valid_mask = 3, .last_values = 1, .last_target = {1, 1, 0}
    };
    memset(&shared.reply, 0, sizeof shared.reply);
    CHECK(s_rom_readable && !s_ram[0x2f2]);
    TransferPackets();
    CHECK(!s_rom_readable && s_cpu.stopped && s_cpu.pc == 0xfffa);
    CHECK(shared.reply.count == 1 && shared.reply.tail_polls == 256);
    CHECK(shared.reply.last_reply == 1 && !s_ram[0x2f2]);
    puts("Unmapping IPL mid-packet reached the RAM stop without a second ACK");
}

int main(void)
{
    boot();
    boundaries();
    guards();
#if SNESDS_ARM7_PACKET_BURST
    bursts();
    live_inputs();
#endif
    unmap_during_packet();
    return 0;
}
