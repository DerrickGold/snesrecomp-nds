// SPC700 + APU I/O on the ARM7 (built as ARM code; all data in IWRAM).
//
// The interpreter is spc7_core.inc: the shared interpreter's semantics (snes/spc.c,
// checked instruction by instruction by snesds/tools/spc7_lockstep.sh) in a form a 33 MHz ARMv4
// can afford. The shared one through SPC_HOST_ACCESSORS cost 166% of the ARM7. Around it,
// this file replays the ARM9's APU event ring (snesds/include/snesds_shared.h) with the same
// timing rules as apu.c's apu_cycle:
//   - the first opcode after reset runs at cycle 7; each opcode runs at the cycle its
//     predecessor's cycle count ends on;
//   - an opcode at cycle t sees timer ticks of cycles < t (stage 1 ticks every 128 cycles,
//     16 for timer 2, from cycle 0) and port writes drained on a sample boundary before t;
//   - uploads write their bytes, clear the ports and the port queue, and on the first
//     upload jump to the entry point, then run until a stop PC (common_rtl.c).
// Live-port mode publishes the real output latches and tracks acknowledged writes.
#include <nds.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "snesds_shared.h"
#if SNESDS_CHUNK_APU_TRANSFERS
#include "snesrecomp/apu_packets.h"
#endif
#include "spc7.h"

#ifndef SNESDS_ARM7_NATIVE_IPL
#if SNESRECOMP_APU_IPL_BYTES && !defined(SNESDS_ARM7_PROFILE)
#define SNESDS_ARM7_NATIVE_IPL 1
#else
#define SNESDS_ARM7_NATIVE_IPL 0
#endif
#endif

static uint8_t s_ram[0x10000] __attribute__((aligned(4)));
static uint8_t s_hidden[0x40];       // ARAM under the boot ROM while it is visible
static bool s_rom_readable;
static uint8_t s_dsp[0x80], s_dsp_adr;
static uint8_t s_in[6], s_out[4];
static bool s_live_ports;
// A read joins open transactions. A same-port echo closes one and the host's
// read acknowledges the participating latches. New input revokes old evidence.
static uint8_t s_port_reads, s_port_ack, s_port_transactions[4], s_port_echoes[4];

static void ForgetPort(unsigned port)
{
    const uint8_t keep = (uint8_t)~(1u << port);
    s_port_reads &= keep;
    s_port_ack &= keep;
    s_port_transactions[port] = 0;
    for (unsigned p = 0; p < 4; ++p) {
        s_port_transactions[p] &= keep;
        s_port_echoes[p] &= keep;
    }
}

static void ResetPortEvidence(void)
{
    s_port_reads = s_port_ack = 0;
    memset(s_port_transactions, 0, sizeof s_port_transactions);
    memset(s_port_echoes, 0, sizeof s_port_echoes);
}

static void ObservePorts(unsigned mask)
{
    for (unsigned p = 0; p < 4; ++p) {
        if (mask & (1u << p)) {
            s_port_ack |= s_port_echoes[p];
            s_port_echoes[p] = 0;
        }
    }
}

typedef struct { uint8_t divider, target, counter; bool enabled; } Timer7;
static Timer7 s_timer[3];
static uint64_t s_timer_sync;        // timer ticks done for cycles < s_timer_sync
static uint64_t s_t;                 // cycle of the opcode being run (also in spc7_core.inc)
static uint64_t s_now;               // cycles run so far (all cycles < s_now are done)
static bool s_sample_data_pending;
static uint64_t s_next_op;           // cycle of the next opcode

typedef struct { uint64_t visible_after; uint8_t port, val; } PortWrite7;
#define PORTQ 32u  // apu.c has 128; games keep a few pending; tunable: an overflow applies the oldest
static PortWrite7 s_q[PORTQ];
static uint32_t s_qh, s_qt;

// Boot ROM: copied from apu.c k_recomp_boot_rom (original firmware, not a Nintendo dump).
static const uint8_t k_boot[0x40] = {
    0xcd,0xef,0xbd,0x20,0xe8,0x00,0xc6,0x1d,0xd0,0xfc,0xc6,0x8f,0xaa,0xf4,0x8f,0xbb,
    0xf5,0xe8,0xcc,0x2e,0xf4,0xfd,0xba,0xf6,0xda,0x00,0xe4,0xf4,0xc4,0xf4,0xe4,0xf5,
    0xf0,0x19,0x8d,0x00,0xe4,0xf4,0xd0,0xfc,0xe4,0xf5,0xd7,0x00,0xcb,0xf4,0xfc,0xd0,
    0x02,0xab,0x01,0x7e,0xf4,0xf0,0xf1,0x10,0xfa,0x2f,0xdb,0x1f,0x00,0x00,0xc0,0xff,
};

ARM7_COLD static void SetRomReadable(bool on)
{
    if (on == s_rom_readable) return;
    if (on) { memcpy(s_hidden, s_ram + 0xffc0, 0x40); memcpy(s_ram + 0xffc0, k_boot, 0x40); }
    else memcpy(s_ram + 0xffc0, s_hidden, 0x40);
    s_rom_readable = on;
}

static void TimerTicks(Timer7 *t, uint32_t k)
{
    while (k != 0) {
        const uint8_t need = (uint8_t)(t->target - t->divider);
        const uint32_t d = need ? need : 256u;
        if (k < d) { t->divider = (uint8_t)(t->divider + k); return; }
        k -= d;
        t->divider = 0;
        t->counter = (uint8_t)((t->counter + 1u) & 15u);
    }
}

static void SyncTimers(uint64_t t)
{
    const uint64_t a = s_timer_sync;
    if (t <= a) return;
    const uint32_t k01 = (uint32_t)(((t + 127u) >> 7) - ((a + 127u) >> 7));
    const uint32_t k2 = (uint32_t)(((t + 15u) >> 4) - ((a + 15u) >> 4));
    if (s_timer[0].enabled) TimerTicks(&s_timer[0], k01);
    if (s_timer[1].enabled) TimerTicks(&s_timer[1], k01);
    if (s_timer[2].enabled) TimerTicks(&s_timer[2], k2);
    s_timer_sync = t;
}

static void ApplyPort(const PortWrite7 *w)
{
    const unsigned port = w->port & 3u;
    if (s_live_ports && s_in[port] != w->val) ForgetPort(port);
    s_in[port] = w->val;
}

static inline __attribute__((always_inline)) void DrainPorts(uint64_t t)
{
    while (s_qh != s_qt && s_q[s_qh & (PORTQ - 1u)].visible_after < t) {
        ApplyPort(&s_q[s_qh & (PORTQ - 1u)]);
        ++s_qh;
    }
}

static uint8_t IoRead(uint16_t a)
{
    switch (a) {
    case 0xf2: return s_dsp_adr;
    case 0xf3: return Dsp7_Read((uint8_t)(s_dsp_adr & 0x7fu));
    case 0xf4: case 0xf5: case 0xf6: case 0xf7:
        if (s_live_ports) {
            const uint8_t bit = (uint8_t)(1u << (a - 0xf4u));
            s_port_reads |= bit;
            for (unsigned p = 0; p < 4; ++p)
                if (s_port_reads & (1u << p)) s_port_transactions[p] |= bit;
        }
        return s_in[a - 0xf4u];
    case 0xf8: case 0xf9: return s_in[a - 0xf4u];
    case 0xfd: case 0xfe: case 0xff: {
        SyncTimers(s_t);
        Timer7 *t = &s_timer[a - 0xfdu];
        const uint8_t v = t->counter;
        t->counter = 0;
        return v;
    }
    default: return 0;  // f0, f1, fa-fc read as 0
    }
}

static void IoWrite(uint16_t a, uint8_t v)
{
    switch (a) {
    case 0xf1:
        SyncTimers(s_t);
        for (unsigned i = 0; i < 3u; ++i) {
            const bool on = (v & (1u << i)) != 0;
            if (!s_timer[i].enabled && on) { s_timer[i].divider = 0; s_timer[i].counter = 0; }
            s_timer[i].enabled = on;
        }
        if (v & 0x10u) {
            s_in[0] = 0; s_in[1] = 0;
            if (s_live_ports) { ForgetPort(0); ForgetPort(1); }
        }
        if (v & 0x20u) {
            s_in[2] = 0; s_in[3] = 0;
            if (s_live_ports) { ForgetPort(2); ForgetPort(3); }
        }
        s_ram[0xf1] = v;
        SetRomReadable((v & 0x80u) != 0);
        return;
    case 0xf2: s_dsp_adr = v; break;
    case 0xf3: if (s_dsp_adr < 0x80u) { s_dsp[s_dsp_adr] = v; Dsp7_Write(s_dsp_adr, v, s_t); } break;
    case 0xf4: case 0xf5: case 0xf6: case 0xf7: {
        const unsigned port = a - 0xf4u;
        s_out[port] = v;
        if (s_live_ports) {
            const uint8_t bit = (uint8_t)(s_port_reads & (1u << port));
            s_port_echoes[port] = bit && s_in[port] == v ? s_port_transactions[port] : 0;
            s_port_transactions[port] = bit;
        }
        break;
    }
    case 0xf8: case 0xf9: s_in[a - 0xf4u] = v; break;
    case 0xfa: case 0xfb: case 0xfc: SyncTimers(s_t); s_timer[a - 0xfau].target = v; break;
    default: break;
    }
    s_ram[a] = v;
}

uint8_t Spc7_DspReg(uint8_t reg) { return s_dsp[reg & 0x7fu]; }
void Spc7_SetDspReg(uint8_t reg, uint8_t v) { s_dsp[reg & 0x7fu] = v; }
const uint8_t *Spc7_Ram(void) { return s_ram; }
uint32_t Spc7_Now(void) { return (uint32_t)s_now; }

// ---- the interpreter ---------------------------------------------------------------
static uint32_t IdleSkip(uint32_t ad, uint64_t t);
#ifndef SNESDS_ARM7_NO_IDLE_SKIP
#define SPC7_IDLE_SKIP(ad, t) IdleSkip((ad), (t))
#endif
#define SPC7_RAM s_ram
#ifdef SNESDS_ARM7_PROFILE  // test builds: SPC PC histogram (u16 counts would wrap: u32 per PC)
#define SPC7_COUNT_PC(p) (((volatile uint32_t *)(SNESDS_SHARED_ARM7 + SNESDS_DSPLOG_OFFSET))[(p) & 0xfffcu]++)
#endif
#include "spc7_core.inc"

static Cpu7 s_cpu;

// Accuracy traded for speed: the driver's `MOV r,$Fx / BEQ -4` wait for its timer is
// skipped to just after the tick that ends it (ports are not watched in that loop).
static uint32_t IdleSkip(uint32_t ad, uint64_t t)
{
    const Timer7 *tm = &s_timer[ad - 0xfdu];
    if (!tm->enabled) return 0;
#ifdef SNESDS_ARM7_PROFILE
    ((SnesDsShared *)SNESDS_SHARED_ARM7)->idle_skips++;  // test builds
#endif
    const uint32_t shift = ad == 0xffu ? 4u : 7u;
    const uint8_t need = (uint8_t)(tm->target - tm->divider);
    const uint64_t d = need ? need : 256u;
    const uint64_t first = ((t + (1u << shift) - 1u) >> shift) << shift;  // next stage-1 tick
    return (uint32_t)(first + ((d - 1u) << shift) + 1u - t);
}

// A held compare_exchange_spc_pc (SNESDS_MSG_PCSWAP): applied once the PC is in range and
// the ARAM bytes match, checked between slices of at most 256 cycles while it is held.
static struct { bool on; uint16_t low, high, repl, addr; uint8_t n, bytes[16]; } s_swap;

// Keep the infrequent PC comparison in Thumb to leave room for the live wait loop.
static __attribute__((target("thumb"), optimize("Os"), noinline)) void TrySwap(void)
{
    if (s_cpu.pc < s_swap.low || s_cpu.pc > s_swap.high) return;
    for (unsigned i = 0; i < s_swap.n; ++i)
        if (s_ram[(uint16_t)(s_swap.addr + i)] != s_swap.bytes[i]) return;
    s_cpu.pc = s_swap.repl;
    s_swap.on = false;
}

static void RunTo(uint64_t end)
{
    while (s_next_op < end) {
        if (s_swap.on) { TrySwap(); }
        // Port writes become visible at the opcode that follows them, as in apu_cycle.
        if (s_qh != s_qt) DrainPorts(s_next_op);
        uint64_t stop = end;
        if (s_qh != s_qt && s_q[s_qh & (PORTQ - 1u)].visible_after < stop)
            stop = s_q[s_qh & (PORTQ - 1u)].visible_after + 1u;
        if (s_swap.on && stop - s_next_op > 256u) stop = s_next_op + 256u;
        s_next_op += Spc7f_Run(&s_cpu, s_ram, s_next_op, (uint32_t)(stop - s_next_op),
                              UINT32_MAX, NULL);
    }
    s_now = end;
}

ARM7_COLD static void Reset(void)
{
    memset(s_ram, 0, sizeof s_ram);
    s_rom_readable = false;
    SetRomReadable(true);
    memset(s_dsp, 0, sizeof s_dsp);
    s_dsp_adr = 0;
    memset(s_in, 0, sizeof s_in);
    memset(s_out, 0, sizeof s_out);
    ResetPortEvidence();
    memset(s_timer, 0, sizeof s_timer);
    s_timer_sync = s_now = s_t = 0;
    s_next_op = 7;  // apu_reset: cpuCyclesLeft = 7
    s_qh = s_qt = 0;
    s_swap.on = false;
    s_sample_data_pending = false;
    memset(&s_cpu, 0, sizeof s_cpu);
    s_cpu.zv = 1;
    s_cpu.pc = s_ram[0xfffe] | s_ram[0xffff] << 8;  // the boot ROM's reset vector
    Dsp7_Reset();
}

ARM7_COLD void Spc7_Init(void) { Reset(); }

#if SNESDS_CHUNK_APU_TRANSFERS
ARM7_UPLOAD
#endif
static void PushPort(uint8_t port, uint8_t val, uint64_t target)
{
    if (s_qt - s_qh >= PORTQ) { ApplyPort(&s_q[s_qh & (PORTQ - 1u)]); ++s_qh; }
    // Drained by the first sample boundary at or after both the target sample and now.
    uint64_t at = target << 5;
    const uint64_t now_slot = (s_now + 31u) & ~(uint64_t)31u;
    if (at < now_slot) at = now_slot;
    PortWrite7 *w = &s_q[s_qt & (PORTQ - 1u)];
    w->visible_after = at;
    w->port = port;
    w->val = val;
    ++s_qt;
}

ARM7_COLD static void Upload(uint32_t entry, uint32_t requested_pc, uint32_t max_cycles,
                             uint32_t control, const uint32_t *stops, unsigned nstops)
{
    s_qh = s_qt = 0;
    memset(s_in, 0, sizeof s_in);
    memset(s_out, 0, sizeof s_out);
    ResetPortEvidence();
    if (s_rom_readable) {  // the first upload: leave the boot ROM, jump to the entry point
        SetRomReadable(false);
        s_next_op = s_now;
        if (entry != 0) {
            s_cpu.a = s_cpu.x = s_cpu.y = 0;
            if (s_cpu.sp == 0) s_cpu.sp = 0xef;
            s_cpu.pc = (uint16_t)entry;
        }
    }
    if (control & 1u) s_cpu.pc = (uint16_t)requested_pc;  // SR_SPC_UPLOAD_CONTROL_SET_PC
    if (!(control & 2u) || nstops == 0) return;           // SR_SPC_UPLOAD_CONTROL_RUN_UNTIL_PC
    const uint64_t end = s_now + max_cycles;
    while (s_now < end && !s_cpu.stopped) {
        for (unsigned i = 0; i < nstops; ++i)
            if (s_cpu.pc == stops[i]) return;
        // PC cannot change between opcodes. Preserve the cycle immediately after
        // a matching opcode, which the one-cycle upload loop used to return.
        const uint64_t next = s_next_op > s_now ? s_next_op : s_now;
        if (nstops == 1 && !s_swap.on && next < end) {
            // The upload cleared the port queue. Run a slice with the same PC
            // boundary as the single-step path, and publish progress for the DSP.
            const uint32_t remaining = (uint32_t)(end - next);
            const uint32_t slice = remaining < 2048u ? remaining : 2048u;
            uint32_t elapsed = slice;
            s_next_op = next + Spc7f_Run(&s_cpu, s_ram, next, slice, stops[0], &elapsed);
            s_now = next + elapsed;
        } else {
            RunTo(next < end ? next + 1u : end);
        }
    }
}

// ---- the ring ------------------------------------------------------------------------
static inline uint32_t RingWord(const volatile uint32_t *ring, uint32_t i)
{
    return ring[i & (SNESDS_RING_WORDS - 1u)];
}

static void DataWrite(uint16_t addr, uint8_t v)
{
    // Uploads write raw ARAM (common_rtl.c writes apu->ram), under the boot ROM too.
    if (s_rom_readable && addr >= 0xffc0u) s_hidden[addr - 0xffc0u] = v;
    else s_ram[addr] = v;
}

#if SNESDS_BATCH_APU_POLLS
static unsigned PollPorts(uint32_t message, uint32_t long_polls)
{
    const unsigned port = (message >> 16) & 3u;
    const bool word = (message & (1u << 18)) != 0;
    const unsigned mask = (word ? 3u : 1u) << port;
    const uint16_t token = (uint16_t)message;
    for (unsigned count = 1; count <= 32; ++count, long_polls >>= 1) {
        RunTo(s_now + 2u + (long_polls & 1u));
        uint16_t value = s_out[port];
        if (word) value |= (uint16_t)s_out[port + 1u] << 8;
        ObservePorts(mask);
        if (value == token) return count;
    }
    return 32;
}
#endif

#if SNESDS_CHUNK_APU_TRANSFERS
#if SNESDS_ARM7_NATIVE_IPL
#include "spc7_ipl.inc"
#endif

static bool PortConsumed(unsigned port)
{
    if (!(s_port_ack & (1u << port))) return false;
    for (uint32_t q = s_qh; q != s_qt; ++q) {
        if (s_q[q & (PORTQ - 1u)].port == port) return false;
    }
    return true;
}

typedef struct PacketClock {
    uint64_t phase, phase_after_first, phase_step;
    uint32_t elapsed, first_cycles;
} PacketClock;

// The cycles of the next bus beat.
static inline __attribute__((always_inline)) uint32_t PacketCycles(PacketClock *clock)
{
    uint32_t cycles;
    if (clock->elapsed == 0) {
        cycles = clock->first_cycles;
        clock->phase = clock->phase_after_first;
    } else {
        const uint64_t next = clock->phase + clock->phase_step;
        cycles = (uint32_t)(next >> SR_APU_PACKET_PHASE_BITS);
        clock->phase = next & (SR_APU_PACKET_PHASE_UNIT - 1u);
    }
    clock->elapsed += cycles;
    return cycles;
}

static inline __attribute__((always_inline)) void PacketBeat(PacketClock *clock)
{
    const uint64_t end = s_now + PacketCycles(clock);
    if (s_next_op < end)
        RunTo(end);
    else
        s_now = end;
}

#if SNESDS_ARM7_NATIVE_IPL
// Compose exactly the same fixed-point beats as PacketBeat.
static inline uint32_t PacketSpan(const PacketClock *clock, unsigned count, uint64_t *phase)
{
    uint32_t prefix = 0;
    uint64_t start_phase = clock->phase;
    if (!count) {
        *phase = start_phase;
        return 0;
    }
    if (!clock->elapsed) {
        prefix = clock->first_cycles;
        start_phase = clock->phase_after_first;
        --count;
    }
    const uint64_t ticks = start_phase + count * clock->phase_step;
    *phase = ticks & (SR_APU_PACKET_PHASE_UNIT - 1u);
    return prefix + (uint32_t)(ticks >> SR_APU_PACKET_PHASE_BITS);
}

ARM7_UPLOAD static unsigned SkipIplPolls(PacketClock *clock, unsigned count)
{
    // The caller checked that the expected token and pending echo were
    // both absent. Reads have no effect until the first output write.
    uint64_t phase;
    const uint64_t end = s_now + PacketSpan(clock, count, &phase);
    while (s_next_op < end && s_rom_readable && !s_cpu.p && !s_cpu.stopped && !s_swap.on) {
        if (s_qh != s_qt) DrainPorts(s_next_op);
        uint64_t stop = end;
        if (s_qh != s_qt && s_q[s_qh & (PORTQ - 1u)].visible_after < stop)
            stop = s_q[s_qh & (PORTQ - 1u)].visible_after + 1u;
        const unsigned cycles = Spc7IplQuiet(&s_cpu, s_ram, s_next_op, (unsigned)(stop - s_next_op));
        if (!cycles) break;
        s_next_op += cycles;
    }

    // RunTo executes opcodes strictly before a poll's timestamp. A poll
    // at the boundary still sees the old output.
    const uint64_t limit = s_next_op < end ? s_next_op : end;
    const unsigned budget = (unsigned)(limit - s_now);
    // Start near the 16/7-cycle beat count, then check the exact poll phase.
    unsigned skip = (budget * 7u) >> 4;
    if (skip > count) skip = count;
    uint32_t cycles = PacketSpan(clock, skip, &phase);
    while (cycles > budget)
        cycles = PacketSpan(clock, --skip, &phase);
    while (skip < count) {
        uint64_t next_phase;
        const uint32_t next = PacketSpan(clock, skip + 1u, &next_phase);
        if (next > budget) break;
        ++skip;
        cycles = next;
        phase = next_phase;
    }
    clock->phase = phase;
    clock->elapsed += cycles;
    s_now += cycles;
    return skip;
}
#endif

ARM7_UPLOAD static uint64_t PacketWrite(SrApuPacketRequest *state, uint64_t sample, unsigned port, uint8_t value);

#if SNESDS_ARM7_NATIVE_IPL
#ifndef SPC7_IPL_ENGINE
#define SPC7_IPL_ENGINE 1
#endif
#ifndef SPC7_IPL_COMPUTED
#define SPC7_IPL_COMPUTED(bytes) ((void)0)
#endif

// Port evidence in three words for the computed upload: the reads and acknowledgements
// as port masks, and the transactions (bits 0-15) and echoes (bits 16-31), four bits a port.
static inline __attribute__((always_inline)) uint32_t PortsBy4(uint32_t mask)
{
    return (mask & 1u) | (mask & 2u) << 3 | (mask & 4u) << 6 | (mask & 8u) << 9;
}

// Bytes of an upload to the IPL loop from byte `first` on, computed instead of
// interpreted: each from the wait for the echo of the current token to the writes of the
// next byte and token. Only the steady state qualifies, with the SPC700 between the echo
// and the compare at $FFF3, the token not yet visible, and exactly the pending data and
// token in the port queue. It stops before the first byte that leaves it, which the caller
// then runs as before, and returns how many it did. Both ways give the same cycles, ARAM,
// registers, ports and port evidence: snesds/tools/spc7_transfer_test.c compares them.
// Outside IWRAM every load and store also costs a nonsequential fetch, so the machine stays
// in locals, with times as 32-bit offsets from the start.
ARM7_UPLOAD __attribute__((optimize("Os"))) static unsigned IplBytes(SrApuPacketRequest *state,
    PacketClock *clock, uint8_t token, unsigned first, SrApuPacketReply *reply)
{
    if (!s_live_ports || s_swap.on || s_cpu.p || s_cpu.stopped || s_port_echoes[0] ||
        s_out[0] == token || s_qt - s_qh != 2u)
        return 0;
    const PortWrite7 *q1 = &s_q[s_qh & (PORTQ - 1u)];
    const PortWrite7 *q0 = &s_q[(s_qh + 1u) & (PORTQ - 1u)];
    if (q1->port != 1u || q0->port != 0u || q0->val != token || q1->visible_after != q0->visible_after)
        return 0;
    const uint64_t base = s_now;
    const uint64_t span = 1u << 30;
    if (s_next_op - base >= span || q0->visible_after + span - base >= 2u * span)
        return 0;
    uint32_t ports = 0;  // transactions and echoes
    for (unsigned p = 0; p < 4; ++p) {
        if ((s_port_transactions[p] | s_port_echoes[p]) > 15u) return 0;
        ports |= (uint32_t)s_port_transactions[p] << (4u * p) | (uint32_t)s_port_echoes[p] << (16u + 4u * p);
    }
    uint32_t reads = s_port_reads, ack = s_port_ack;
    if ((reads | ack) > 15u) return 0;

    int32_t visible = (int32_t)(q0->visible_after - base), visible1 = visible;
    int32_t t = (int32_t)(s_next_op - base), now = 0, io = 0;
    uint32_t data = q1->val, in0 = s_in[0], in1 = s_in[1], out0 = s_out[0];
    uint32_t y = s_cpu.y, page = s_ram[1], a = s_cpu.a, c = s_cpu.c, zv = s_cpu.zv, nv = s_cpu.nv;
    uint32_t pc = s_cpu.pc;
    const uint32_t low = s_ram[0];
    uint64_t phase = clock->phase;
    uint32_t elapsed = clock->elapsed;
    const uint64_t step = clock->phase_step;
    uint64_t port_clock = state->port_clock, last1 = state->last_target[1], last0 = state->last_target[0];
    uint32_t valid = state->valid_mask, values = state->last_values;
    const unsigned turn = k_cyc7[0x7e] + k_cyc7[0xf0] + k_cyc7[0x10] + 2u;
    unsigned done = 0;

    for (unsigned i = first; i < state->count; ++i) {
        if (visible1 != visible || now >= (int32_t)(span / 2u)) break;
        // To the compare at $FFF3. Nothing on the way reads a port.
        uint32_t ty = y, tpage = page, tz = zv, tn = nv;
        int32_t tt = t;
        switch (pc) {
        case 0xffee:  // INC Y
            tz = tn = ty = (ty + 1u) & 0xffu;
            tt += k_cyc7[0xfc];
            /* fall through */
        case 0xffef:  // BNE, to INC $01 when Y wrapped
            tt += k_cyc7[0xd0];
            if (tz) {
                tt += 2;
                break;
            }
            /* fall through */
        case 0xfff1:
            tz = tn = tpage = (tpage + 1u) & 0xffu;
            tt += k_cyc7[0xab];
            break;
        case 0xfff5:  // BEQ, not taken
            if (!tz) goto stop;
            tt += k_cyc7[0xf0];
            /* fall through */
        case 0xfff7:  // BPL, taken
            if (tn & 0x80u) goto stop;
            tt += k_cyc7[0x10] + 2;
            break;
        case 0xfff3:
            break;
        default:
            goto stop;
        }

        // The compare reads the old token up to `visible`, once a turn of the loop, and
        // accepts the new one after it. Then MOV A,$F5, MOV [$00]+Y,A and the echo.
        const uint32_t behind = (ty - in0) & 0xffu;
        if (ty != token || !behind || (behind & 0x80u)) goto stop;
        unsigned spins = 0;
        if (tt <= visible) {
            if (visible - tt >= 0x10000) goto stop;
            spins = (unsigned)(visible - tt) / turn + 1u;
        }
        const uint32_t address = ((low | tpage << 8) + ty) & 0xffffu;
        if (address < 2u || address - 0xf0u < 16u || address >= 0xffc0u) goto stop;
        const int32_t echo = tt + (int32_t)(spins * turn) +
            k_cyc7[0x7e] + k_cyc7[0xf0] + 2 + k_cyc7[0xe4] + k_cyc7[0xd7];

        // The CPU polls until a poll ends after the echo, then takes one beat to write.
        uint64_t bphase = phase;
        uint32_t belapsed = elapsed;
        int32_t tnow = now;
        unsigned polls = 1;
        if (!belapsed) {  // the first beat of the packet
            belapsed = clock->first_cycles;
            bphase = clock->phase_after_first;
            tnow += (int32_t)belapsed;
        } else {
            bphase += step;
            const uint32_t cycles = (uint32_t)(bphase >> SR_APU_PACKET_PHASE_BITS);
            bphase &= SR_APU_PACKET_PHASE_UNIT - 1u;
            belapsed += cycles;
            tnow += (int32_t)cycles;
        }
        if (!belapsed) goto stop;
        if (tnow <= echo) {
            // m more beats take floor((bphase + m * step) / 2^51) cycles. Find the
            // fewest that end after the echo, from the guess of 16/7 cycles a beat.
            const uint32_t gap = (uint32_t)(echo - tnow);
            // A poll can wait 256 beats: the cap keeps m * step inside 64 bits.
            uint32_t m = ((gap + 1u) * 7u) >> 4;
            if (m > 256u) m = 256u;
            uint64_t sum = bphase + (uint64_t)m * step;
            if ((uint32_t)(sum >> SR_APU_PACKET_PHASE_BITS) > gap) {
                while (m && (uint32_t)((sum - step) >> SR_APU_PACKET_PHASE_BITS) > gap) {
                    sum -= step;
                    --m;
                }
            } else {
                do {
                    sum += step;
                    ++m;
                } while (m <= 256u && (uint32_t)(sum >> SR_APU_PACKET_PHASE_BITS) <= gap);
            }
            polls += m;
            if (polls > 256u) goto stop;
            const uint32_t cycles = (uint32_t)(sum >> SR_APU_PACKET_PHASE_BITS);
            bphase = sum & (SR_APU_PACKET_PHASE_UNIT - 1u);
            belapsed += cycles;
            tnow += (int32_t)cycles;
        }
        {
            bphase += step;
            const uint32_t cycles = (uint32_t)(bphase >> SR_APU_PACKET_PHASE_BITS);
            bphase &= SR_APU_PACKET_PHASE_UNIT - 1u;
            belapsed += cycles;
            tnow += (int32_t)cycles;
        }

        // Meanwhile the SPC700 goes on: INC Y, BNE, INC $01 when Y wrapped, then the
        // compare with the token it accepted. It runs what starts before the end of the beat.
        uint32_t y2 = ty, page2 = tpage, c2 = 1u, z2 = data, n2 = data;
        uint32_t pc2 = 0xffee;
        int32_t at = echo + k_cyc7[0xcb], io2 = echo;
        bool reread = false;
        while (at < tnow) {
            if (at - echo > 64) goto stop;
            switch (pc2) {
            case 0xffee:
                z2 = n2 = y2 = (y2 + 1u) & 0xffu;
                at += k_cyc7[0xfc];
                pc2 = 0xffef;
                break;
            case 0xffef:
                at += k_cyc7[0xd0];
                if (z2) {
                    at += 2;
                    pc2 = 0xfff3;
                } else {
                    pc2 = 0xfff1;
                }
                break;
            case 0xfff1:
                z2 = n2 = page2 = (page2 + 1u) & 0xffu;
                at += k_cyc7[0xab];
                pc2 = 0xfff3;
                break;
            case 0xfff3:
                io2 = at;
                reread = true;
                c2 = y2 >= token;
                z2 = n2 = (y2 - token) & 0xffu;
                at += k_cyc7[0x7e];
                pc2 = 0xfff5;
                break;
            case 0xfff5:
                if (!z2) goto stop;
                at += k_cyc7[0xf0];
                pc2 = 0xfff7;
                break;
            default:
                if (n2 & 0x80u) goto stop;
                at += k_cyc7[0x10] + 2;
                pc2 = 0xfff3;
                break;
            }
        }

        // The byte goes through. Its port evidence follows the interpreter's order: reads
        // before the token, the token and data arriving, the compare, MOV A,$F5, the echo,
        // a compare after it, and the poll that sees the echo.
        if (spins) {
            reads |= 1u;
            ports |= PortsBy4(reads);
        }
        if (in1 != data) {
            reads &= ~2u;
            ack &= ~2u;
            ports &= ~(0x22222222u | 0xf0u);
        }
        in1 = data;
        reads &= ~1u;  // the token always changes
        ack &= ~1u;
        ports &= ~(0x11111111u | 0xfu);
        in0 = token;
        reads |= 1u;
        ports |= PortsBy4(reads);
        reads |= 2u;
        ports |= PortsBy4(reads) << 1;
        s_ram[address] = (uint8_t)data;
        a = data;
        out0 = ty;
        {
            const uint32_t trans0 = ports & 0xfu;
            ports &= ~0x000f000fu;
            if (reads & 1u) ports |= trans0 << 16 | 1u;
        }
        if (reread) ports |= PortsBy4(reads);
        ack |= (ports >> 16) & 0xfu;
        ports &= ~0x000f0000u;
        y = y2;
        page = page2;
        c = c2;
        zv = z2;
        nv = n2;
        pc = pc2;
        t = at;
        io = io2;
        now = tnow;
        phase = bphase;
        elapsed = belapsed;

        // The writes of the next byte and token, as PacketWrite and PushPort make them.
        // The queue is empty when port 1 is written and holds only that when port 0 is.
        SrApuPacketTiming *timing = &reply->packets[i];
        timing->polls = polls;
        timing->data_cycle = timing->token_cycle = elapsed;
        const uint64_t sample = state->sample_clock + ((state->dsp_slot + elapsed) >> 5);
        const uint32_t value = (uint8_t)state->words[i], next = (token + 1u) & 0xffu;
        const bool hold1 = (valid & 2u) && value != ((values >> 8) & 0xffu) && !(ack & 2u);
        last1 = port_clock = sr_apu_port_deadline(sample, port_clock, last1, hold1,
                                                  state->minimum_dwell, state->maximum_lead);
        valid |= 2u;
        values = (values & ~0xff00u) | value << 8;
        const bool hold0 = (valid & 1u) && next != (values & 0xffu) && !(ack & 1u);
        last0 = port_clock = sr_apu_port_deadline(sample, port_clock, last0, hold0,
                                                  state->minimum_dwell, state->maximum_lead);
        valid |= 1u;
        values = (values & ~0xffu) | next;
        timing->target[1] = last1;
        timing->target[0] = last0;
        const uint64_t slot = (base + (uint32_t)now + 31u) & ~(uint64_t)31u;
        visible1 = (int32_t)((last1 << 5 > slot ? last1 << 5 : slot) - base);
        visible = (int32_t)((last0 << 5 > slot ? last0 << 5 : slot) - base);
        data = value;
        token = (uint8_t)next;
        ++done;
    }

stop:
    if (!done) return 0;
    s_in[0] = (uint8_t)in0;
    s_in[1] = (uint8_t)in1;
    s_out[0] = (uint8_t)out0;
    s_ram[0xf4] = (uint8_t)out0;
    s_port_reads = (uint8_t)reads;
    s_port_ack = (uint8_t)ack;
    for (unsigned p = 0; p < 4; ++p) {
        s_port_transactions[p] = (uint8_t)((ports >> (4u * p)) & 0xfu);
        s_port_echoes[p] = (uint8_t)((ports >> (16u + 4u * p)) & 0xfu);
    }
    s_cpu.pc = pc;
    s_cpu.a = (uint8_t)a;
    s_cpu.y = (uint8_t)y;
    s_cpu.c = (uint8_t)c;
    s_cpu.zv = (uint8_t)zv;
    s_cpu.nv = (uint8_t)nv;
    s_ram[1] = (uint8_t)page;
    s_next_op = base + (uint32_t)t;
    s_now = base + (uint32_t)now;
    s_t = base + (uint32_t)io;
    clock->phase = phase;
    clock->elapsed = elapsed;
    state->port_clock = port_clock;
    state->last_target[1] = last1;
    state->last_target[0] = last0;
    state->valid_mask = valid;
    state->last_values = values;
    // The queue as PushPort leaves it: the earlier entries were applied, these two wait.
    s_qh += 2u * done;
    s_qt += 2u * done;
    PortWrite7 *w = &s_q[(s_qt - 2u) & (PORTQ - 1u)];
    w->visible_after = base + (uint32_t)visible1;
    w->port = 1u;
    w->val = (uint8_t)data;
    w = &s_q[(s_qt - 1u) & (PORTQ - 1u)];
    w->visible_after = base + (uint32_t)visible;
    w->port = 0u;
    w->val = token;
    return done;
}
#endif

ARM7_UPLOAD static uint64_t PacketWrite(SrApuPacketRequest *state, uint64_t sample, unsigned port, uint8_t value)
{
    const unsigned shift = port * 8u;
    const bool hold = (state->valid_mask & (1u << port)) &&
        value != (uint8_t)(state->last_values >> shift) && !PortConsumed(port);
    const uint64_t target = sr_apu_port_deadline(sample, state->port_clock, state->last_target[port],
                                                 hold, state->minimum_dwell, state->maximum_lead);
    state->last_target[port] = target;
    state->port_clock = target;
    state->valid_mask |= 1u << port;
    state->last_values = (state->last_values & ~(0xffu << shift)) | ((uint32_t)value << shift);
    PushPort((uint8_t)port, value, target);
    return target;
}

ARM7_UPLOAD static void TransferPackets(void)
{
    const SrApuPacketRequest *request =
        (const SrApuPacketRequest *)(SNESDS_SHARED_ARM7 + SNESDS_PACKET_REQUEST_OFFSET);
    SrApuPacketReply *reply = (SrApuPacketReply *)(SNESDS_SHARED_ARM7 + SNESDS_PACKET_REPLY_OFFSET);
    SrApuPacketRequest state = *request;
    uint8_t token = (uint8_t)state.token;
    const bool word = state.format == SR_APU_PACKET_WORD;
#if SNESDS_ARM7_NATIVE_IPL
    const bool native_ipl = !word && s_rom_readable &&
        memcmp(s_ram + 0xffe2u, kIplUploadLoop, sizeof kIplUploadLoop) == 0;
#endif
    PacketClock clock = {
        .phase = reply->phase,
        .phase_after_first = state.phase_after_first, .phase_step = state.phase_step,
        .first_cycles = state.first_cycles,
    };
    uint32_t count = 0, tail_polls = 0, last_reply = reply->last_reply;
    for (unsigned i = 0; i < state.count; ++i) {
#if SNESDS_ARM7_NATIVE_IPL
        if (SPC7_IPL_ENGINE && native_ipl) {
            const unsigned done = IplBytes(&state, &clock, token, i, reply);
            if (done) {
                SPC7_IPL_COMPUTED(done);
                last_reply = s_out[0];
                token = (uint8_t)(token + done);
                count += done;
                i += done - 1u;
                continue;
            }
        }
#endif
        unsigned polls = 0;
        do {
#if SNESDS_ARM7_NATIVE_IPL
            if (native_ipl && s_cpu.pc != 0xffec && s_out[0] != token && !s_port_echoes[0]) {
                polls += SkipIplPolls(&clock, 256u - polls);
                if (polls == 256u) {
                    last_reply = s_out[0];
                    break;
                }
            }
#endif
            PacketBeat(&clock);
            last_reply = s_out[0];
            ObservePorts(1u);
            ++polls;
        } while (last_reply != token && polls < 256u);
        if (last_reply != token) {
            tail_polls = polls;
            break;
        }

        SrApuPacketTiming *timing = &reply->packets[i];
        timing->polls = polls;
        PacketBeat(&clock);
        timing->data_cycle = clock.elapsed;
        const uint64_t sample = state.sample_clock + ((state.dsp_slot + clock.elapsed) >> 5);
        const uint16_t value = state.words[i];
        if (word) timing->target[2] = PacketWrite(&state, sample, 2u, (uint8_t)(value >> 8));
        timing->target[1] = PacketWrite(&state, sample, 1u, (uint8_t)value);
        if (word) PacketBeat(&clock);
        timing->token_cycle = clock.elapsed;
        const uint64_t token_sample = state.sample_clock + ((state.dsp_slot + clock.elapsed) >> 5);
        timing->target[0] = PacketWrite(&state, token_sample, 0u, ++token);
        ++count;
    }
    // ARM9 reads the reply only after Spc7_Pump publishes ring_read.
    reply->count = count;
    reply->tail_polls = tail_polls;
    reply->elapsed_cycles = clock.elapsed;
    reply->last_reply = last_reply;
    reply->phase = clock.phase;
}
#endif

#if SNESDS_ARM7_PCM_VRAM
extern uint32_t __vram7_text_start[], __vram7_text_end[], __vram7_text_lma[];
static bool s_vram7_code;
#endif

ARM7_COLD void Spc7_Pump(void)
{
    SnesDsShared *sh = (SnesDsShared *)SNESDS_SHARED_ARM7;
    if (sh->magic != SNESDS_SHARED_MAGIC) return;
#if SNESDS_ARM7_PCM_VRAM
    // The ARM9 maps the banks before it publishes the header. VRAM takes no byte writes.
    if (!s_vram7_code) {
        for (uint32_t *to = __vram7_text_start, *from = __vram7_text_lma; to < __vram7_text_end; )
            *to++ = *from++;
        s_vram7_code = true;
    }
#endif
    sh->arm7_ready = 1;
    s_live_ports = sh->spc_live_ports;
    const volatile uint32_t *ring = (const volatile uint32_t *)(SNESDS_SHARED_ARM7 + SNESDS_RING_OFFSET);
    uint32_t r = sh->ring_read;
    const uint32_t w = sh->ring_write;
    if (r == w) return;
    const uint32_t t0 = Clock7();
    while (r != w) {
        const uint32_t m = RingWord(ring, r);
        switch (m >> 28) {
        case SNESDS_MSG_RUN: RunTo(s_now + (m & 0x0fffffffu)); r += 1; break;
        case SNESDS_MSG_PORT:
            PushPort((uint8_t)((m >> 8) & 3u), (uint8_t)m,
                     RingWord(ring, r + 1) | (uint64_t)RingWord(ring, r + 2) << 32);
            r += 3;
            break;
        case SNESDS_MSG_RESET: Reset(); r += 1; break;
        case SNESDS_MSG_DATA: {
            uint16_t addr = (uint16_t)m;
            const uint32_t len = RingWord(ring, r + 1);
            for (uint32_t i = 0; i < len; ++i)
                DataWrite((uint16_t)(addr + i), (uint8_t)(RingWord(ring, r + 2 + (i >> 2)) >> ((i & 3u) * 8u)));
            r += 2 + ((len + 3u) >> 2);
            s_sample_data_pending |= len != 0;
            break;
        }
        case SNESDS_MSG_UPLOAD: {
            uint32_t stops[4];
            const unsigned n = (m >> 8) & 0xffu;
            for (unsigned i = 0; i < n && i < 4u; ++i) stops[i] = RingWord(ring, r + 3 + i);
            const uint32_t pcs = RingWord(ring, r + 1);
            if (s_sample_data_pending) {
                Dsp7_SamplesChanged();
                s_sample_data_pending = false;
            }
            Upload(pcs & 0xffffu, pcs >> 16, RingWord(ring, r + 2), m & 3u, stops, n < 4u ? n : 4u);
            r += 3 + n;
            break;
        }
        case SNESDS_MSG_PCSWAP: {
            const unsigned n = m & 0xffu;
            const uint32_t w1 = RingWord(ring, r + 1), w2 = RingWord(ring, r + 2);
            s_swap.low = (uint16_t)w1; s_swap.high = (uint16_t)(w1 >> 16);
            s_swap.repl = (uint16_t)w2; s_swap.addr = (uint16_t)(w2 >> 16);
            s_swap.n = (uint8_t)(n < 16u ? n : 16u);
            for (unsigned i = 0; i < s_swap.n; ++i)
                s_swap.bytes[i] = (uint8_t)(RingWord(ring, r + 3 + (i >> 2)) >> ((i & 3u) * 8u));
            s_swap.on = true;
            TrySwap();
            r += 3 + ((n + 3u) >> 2);
            break;
        }
        case SNESDS_MSG_OBSERVE: ObservePorts(m & 15u); r += 1; break;
#if SNESDS_BATCH_APU_POLLS
        case SNESDS_MSG_POLL:
            sh->spc_poll_count = PollPorts(m, RingWord(ring, r + 1));
            r += 2;
            break;
#endif
#if SNESDS_CHUNK_APU_TRANSFERS
        case SNESDS_MSG_PACKETS: TransferPackets(); r += 1; break;
#endif
        default: r = w; break;  // corrupt: drop the rest
        }
    }
    if (s_live_ports) {
        uint32_t ack = s_port_ack;
        for (uint32_t q = s_qh; q != s_qt; ++q)
            ack &= ~(1u << s_q[q & (PORTQ - 1u)].port);
        sh->spc_ack_mask = ack;
        sh->spc_ports = (uint32_t)s_out[0] | (uint32_t)s_out[1] << 8 |
                        (uint32_t)s_out[2] << 16 | (uint32_t)s_out[3] << 24;
    }
    sh->spc_cycles_lo = (uint32_t)s_now;
    sh->spc_cycles_hi = (uint32_t)(s_now >> 32);
    sh->busy_ticks += Clock7() - t0;
    __asm__ volatile("" ::: "memory");  // Publish shared replies before retiring the command.
    sh->ring_read = r;
#ifdef SNESDS_ARM7_ARAMDUMP  // test builds: the ARM7's ARAM, for comparing with the ARM9's
    memcpy((void *)(SNESDS_SHARED_ARM7 + SNESDS_DSPLOG_OFFSET), s_ram, sizeof s_ram);
#endif
}

#ifdef SNESDS_ARM7_BENCH
// Test builds: run one second of SPC time from an ARAM image at the driver's idle loop.
ARM7_COLD void Spc7_Bench(void)
{
    SnesDsShared *sh = (SnesDsShared *)SNESDS_SHARED_ARM7;
    while (sh->bench_flag != 1) swiWaitForVBlank();
    Reset();
    memcpy(s_ram, (const void *)(SNESDS_SHARED_ARM7 + SNESDS_BENCH_OFFSET), 0x10000);
    s_rom_readable = (s_ram[0xf1] & 0x80u) != 0;  // the image already holds what is visible
    for (unsigned i = 0; i < 3u; ++i) {
        s_timer[i].enabled = (s_ram[0xf1] >> i) & 1u;
        s_timer[i].target = s_ram[0xfa + i];
    }
    s_cpu.pc = 0x0460; s_cpu.sp = 0xef;
    s_next_op = 0;
    const uint32_t t0 = Clock7();
    RunTo(1024000u);
    sh->bench_ticks = Clock7() - t0;
    sh->bench_cycles = (uint32_t)s_now;
    sh->bench_done = 1;
}
#endif
