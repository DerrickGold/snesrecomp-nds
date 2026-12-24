// Host test: uploads through the IPL loop, computed (IplBytes in arm7/spc7_ipl_multi.inc) and
// interpreted. Both run the same packets from the same states and must leave the same
// SPC700, ARAM, ports, port evidence, queue, clocks and replies, also after running on.
// Run by snesds/tools/spc7_transfer_test.sh.
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t g_shared[0x1000] __attribute__((aligned(64)));
static bool g_engine;
static unsigned long g_computed;
#define SNESDS_ARM7_IPL_HANDSHAKE 2
#define SPC7_IPL_ENGINE g_engine
#define SPC7_IPL_COMPUTED(bytes) (g_computed += (bytes))
#include <nds.h>
#include "snesds_shared.h"
#undef SNESDS_SHARED_ARM7
#define SNESDS_SHARED_ARM7 ((uintptr_t)g_shared)
#include "spc7.h"
#undef ARM7_COLD
#define ARM7_COLD __attribute__((noinline))
#undef ARM7_UPLOAD
#define ARM7_UPLOAD __attribute__((noinline))
uint8_t Dsp7_Read(uint8_t reg) { (void)reg; return 0; }
void Dsp7_Write(uint8_t reg, uint8_t v, uint64_t cycle) { (void)reg; (void)v; (void)cycle; }
void Dsp7_Reset(void) {}
void Dsp7_SamplesChanged(void) {}
#include "spc7.c"

typedef struct State {
    uint8_t ram[0x10000], hidden[0x40], dsp[0x80], in[6], out[4], dsp_adr;
    uint8_t reads, ack, transactions[4], echoes[4];
#if SNESDS_EARLY_ECHO_MASK
    uint8_t write[4], proof[4], echo_number, echo_port;
    uint64_t echo_cycle;
#endif
    bool rom_readable, live_ports, sample_data_pending;
    Timer7 timer[3];
    uint64_t timer_sync, t, now, next_op;
    PortWrite7 q[PORTQ];
    uint32_t qh, qt;
    Cpu7 cpu;
    uint8_t swap[sizeof s_swap];
    uint8_t reply[sizeof(SrApuPacketReply)];
} State;

#if SNESDS_EARLY_ECHO_MASK
#define EACH_PROOF(X) X(write, s_port_write) X(proof, s_port_proof) \
    X(echo_number, s_echo_number) X(echo_port, s_echo_port) X(echo_cycle, s_echo_cycle)
#else
#define EACH_PROOF(X)
#endif
#define EACH(X) EACH_PROOF(X) X(ram, s_ram) X(hidden, s_hidden) X(dsp, s_dsp) X(in, s_in) X(out, s_out) \
    X(dsp_adr, s_dsp_adr) X(reads, s_port_reads) X(ack, s_port_ack) X(transactions, s_port_transactions) \
    X(echoes, s_port_echoes) X(rom_readable, s_rom_readable) X(live_ports, s_live_ports) \
    X(sample_data_pending, s_sample_data_pending) X(timer, s_timer) X(timer_sync, s_timer_sync) X(t, s_t) \
    X(now, s_now) X(next_op, s_next_op) X(q, s_q) X(qh, s_qh) X(qt, s_qt) X(cpu, s_cpu) X(swap, s_swap)
static void Save(State *s)
{
    memset(s, 0, sizeof *s);
#define SAVE(field, global) memcpy(&s->field, &global, sizeof s->field);
    EACH(SAVE)
    memcpy(s->reply, g_shared + SNESDS_PACKET_REPLY_OFFSET, sizeof s->reply);
}
static void Load(const State *s)
{
#define LOAD(field, global) memcpy(&global, &s->field, sizeof s->field);
    EACH(LOAD)
    memcpy(g_shared + SNESDS_PACKET_REPLY_OFFSET, s->reply, sizeof s->reply);
}
static bool Same(const State *a, const State *b, const char *where)
{
    bool same = true;
#define CMP(field, global) if (memcmp(&a->field, &b->field, sizeof a->field)) { fprintf(stderr, "%s: %s differs\n", where, #field); same = false; }
    // Applied entries of the queue are dead: compare the ones that wait.
    State x = *a, z = *b;
    bool live[PORTQ] = {false};
    for (uint32_t k = x.qh; k != x.qt; ++k) live[k & (PORTQ - 1u)] = true;
    for (uint32_t i = 0; i < PORTQ; ++i)
        if (!live[i]) memset(&x.q[i], 0, sizeof x.q[i]), memset(&z.q[i], 0, sizeof z.q[i]);
    a = &x;
    b = &z;
    EACH(CMP)
    if (memcmp(a->reply, b->reply, sizeof a->reply)) { fprintf(stderr, "%s: the reply differs\n", where); same = false; }
    return same;
}

static uint64_t s_rng = 0x9e3779b97f4a7c15u;
static uint32_t Rnd(void)
{
    s_rng ^= s_rng << 13; s_rng ^= s_rng >> 7; s_rng ^= s_rng << 17;
    return (uint32_t)s_rng;
}
static uint32_t Pick(uint32_t n) { return Rnd() % n; }
static bool Rare(void) { return Pick(16) == 0; }

// An SPC700 in the boot ROM's upload loop, waiting for token y, and the CPU's request.
static void Scenario(SrApuPacketRequest *rq)
{
    Reset();  // the boot ROM is visible
    s_live_ports = !Rare();
    static const uint16_t pcs[] = {0xfff3, 0xfff5, 0xfff6, 0xfff8, 0xffe9, 0xffeb, 0xffed, 0xffd6, 0xffe3, 0xfff1};
    s_cpu.pc = pcs[Rare() ? Pick(10) : Pick(8)];
    // On the way to the next page the token is zero.
    const bool wraps = s_cpu.pc == 0xfff8 || s_cpu.pc == 0xffe9 || (s_cpu.pc <= 0xfff6 && s_cpu.pc >= 0xfff3 && Pick(4) == 0);
    const uint8_t y = wraps ? 0 : (uint8_t)Rnd(), old = Rare() ? (uint8_t)Rnd() : (uint8_t)(y - 1u);
    s_now = 100000u + Rnd() % 50000000u;
    s_next_op = s_now + Pick(9);
    s_cpu.y = s_cpu.pc == 0xfff3 || s_cpu.pc == 0xfff5 ? (uint8_t)(y - 1u) : y;
    s_cpu.a = (uint8_t)Rnd();
    s_cpu.c = Rnd() & 1u;
    s_cpu.zv = s_cpu.nv = s_cpu.pc == 0xffed || s_cpu.pc == 0xffd6 ? (uint8_t)(s_cpu.y - old) :
                          s_cpu.pc == 0xfff6 || s_cpu.pc == 0xfff8 ? s_cpu.y : (uint8_t)Rnd();
    s_cpu.p = Rare();
    // The pointer, now and then near a page, the I/O page or the boot ROM.
    uint16_t base = (uint16_t)Rnd();
    if (Pick(4) == 0) base = (uint16_t)(0xff00u + Pick(0x100) - y);
    s_ram[0] = (uint8_t)base;
    s_ram[1] = (uint8_t)(base >> 8);
    s_in[0] = old;
    s_in[1] = (uint8_t)Rnd();
    s_out[0] = Rare() ? y : old;
    s_port_reads = (uint8_t)(Rnd() & 15u);
    s_port_ack = (uint8_t)(Rnd() & 15u);
    for (unsigned p = 0; p < 4; ++p) {
        s_port_transactions[p] = (uint8_t)(Rnd() & 15u);
        s_port_echoes[p] = Rare() ? (uint8_t)(Rnd() & 15u) : 0;
    }
    // The pending data and token, visible on a sample boundary, sometimes held.
    const uint64_t slot = (s_now + 31u) & ~(uint64_t)31u;
    const uint64_t visible = slot + 32u * (Pick(8) == 0 ? Pick(140) : Pick(3));
    const unsigned shape = Rare() ? Pick(4) : 0;
    s_qh = s_qt = Rnd() % 64u;
    if (shape != 1) PushPort(1, (uint8_t)Rnd(), visible >> 5);
    if (shape != 2) PushPort(0, Rare() ? (uint8_t)Rnd() : y, (shape == 3 ? visible + 32u : visible) >> 5);
    if (shape == 3) PushPort(2, (uint8_t)Rnd(), visible >> 5);

    memset(rq, 0, sizeof *rq);
    rq->sample_clock = s_now >> 5;
    rq->dsp_slot = (uint32_t)(s_now & 31u);
    rq->port_clock = (visible >> 5) - Pick(3);
    for (unsigned p = 0; p < 3; ++p) rq->last_target[p] = (visible >> 5) - Pick(140);
    rq->valid_mask = Rare() ? Rnd() & 7u : 3u;
    rq->last_values = (uint32_t)y | (uint32_t)s_in[1] << 8;
    rq->minimum_dwell = 128u;
    rq->maximum_lead = 8u * 533u;
    rq->format = SR_APU_PACKET_IPL_BYTE;
    rq->token = y;
    rq->count = 1u + Pick(SR_APU_PACKET_WORDS);
    // The beat of the CPU's polls, as common_rtl.c derives it from its estimate. Long beats
    // let the SPC700 run past the echo into the compare loop before the next write.
    const double step = (Rare() ? 4 + Pick(70) : 8) * 2.0 / 7.0, first = (Rnd() % 1000u) / 1000.0 + step;
    rq->first_cycles = (uint32_t)first;
    rq->phase_after_first = (uint64_t)((first - rq->first_cycles) * SR_APU_PACKET_PHASE_UNIT);
    rq->phase_step = (uint64_t)(step * SR_APU_PACKET_PHASE_UNIT);
    for (unsigned i = 0; i < rq->count; ++i)
        rq->words[i] = Pick(3) == 0 && i ? rq->words[i - 1] : (uint8_t)Rnd();
}

// The CPU's next request after a reply, the way transfer_apu_packets would build it.
static void Follow(SrApuPacketRequest *rq, const SrApuPacketReply *reply)
{
    rq->token = (uint8_t)(rq->token + reply->count);
    if (reply->count) {
        const SrApuPacketTiming *last = &reply->packets[reply->count - 1u];
        rq->last_target[0] = last->target[0];
        rq->last_target[1] = last->target[1];
        rq->port_clock = last->target[0];
        rq->valid_mask |= 3u;
        rq->last_values = rq->token | (uint32_t)rq->words[reply->count - 1u] << 8;
    }
    rq->sample_clock = s_now >> 5;
    rq->dsp_slot = (uint32_t)(s_now & 31u);
    const double first = (Rnd() % 1000u) / 1000.0 + (double)rq->phase_step / SR_APU_PACKET_PHASE_UNIT;
    rq->first_cycles = (uint32_t)first;
    rq->phase_after_first = (uint64_t)((first - rq->first_cycles) * SR_APU_PACKET_PHASE_UNIT);
    rq->count = 1u + Pick(SR_APU_PACKET_WORDS);
    for (unsigned i = 0; i < rq->count; ++i) rq->words[i] = (uint8_t)Rnd();
}

int main(int argc, char **argv)
{
    const unsigned trials = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 0) : 20000u;
    unsigned long bytes = 0, computed = 0;
    static State start, slow, fast;
    for (unsigned trial = 0; trial < trials; ++trial) {
        SrApuPacketRequest rq;
        Scenario(&rq);
        for (unsigned packet = 0; packet < 4u; ++packet) {
            memcpy(g_shared + SNESDS_PACKET_REQUEST_OFFSET, &rq, sizeof rq);
            Save(&start);
            g_engine = false;
            TransferPackets();
            Save(&slow);
            Load(&start);
            g_engine = true;
            const unsigned long before = g_computed;
            TransferPackets();
            Save(&fast);
            char where[64];
            snprintf(where, sizeof where, "trial %u packet %u", trial, packet);
            if (!Same(&slow, &fast, where)) return 1;
            const SrApuPacketReply *reply = (const SrApuPacketReply *)(g_shared + SNESDS_PACKET_REPLY_OFFSET);
            bytes += reply->count;
            computed += g_computed - before;
            if (reply->tail_polls || !reply->count) break;
            Follow(&rq, reply);
        }
        // Both must go on the same way.
        Load(&slow);
        RunTo(s_now + 2000u + Pick(2000));
        Save(&slow);
        Load(&fast);
        RunTo(slow.now);
        Save(&fast);
        if (!Same(&slow, &fast, "running on")) return 1;
    }
    if (!computed) {
        fprintf(stderr, "No computed IPL transfers were exercised\n");
        return 1;
    }
    printf("IPL uploads: %u trials, %lu bytes, %lu of them computed, all the same\n", trials, bytes, computed);
    return 0;
}
