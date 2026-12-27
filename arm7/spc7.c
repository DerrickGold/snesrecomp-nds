// SPC700 + APU I/O on the ARM7 (built as ARM code; all data in IWRAM).
//
// The interpreter is spc7_core.inc: the shared interpreter's semantics (snes/spc.c,
// checked instruction by instruction by snesds/tools/spc7_lockstep.sh) in a form a 33 MHz ARMv4
// can afford. The shared one through SPC_HOST_ACCESSORS cost 166% of the ARM7. Around it,
// this file replays the ARM9's APU event ring (snesds/include/snesds_shared.h) with the same
// timing rules as apu.c's apu_cycle:
//   - the first opcode after reset runs at cycle 7; each opcode runs at the cycle its
//     predecessor's cycle count ends on (apu.c runs it up to six cycles later, on the
//     cycle of its data access; here it still reads and writes on its first cycle);
//   - an opcode at cycle t sees timer ticks of cycles < t (stage 1 ticks every 128 cycles,
//     16 for timer 2, from cycle 0) and port writes drained on a sample boundary before t;
//   - uploads write their bytes, clear the ports and the port queue, and on the first
//     upload jump to the entry point, then run until a stop PC (common_rtl.c).
// Live-port mode publishes the real output latches and tracks acknowledged writes.
#ifndef SNESDS_TEST_IPL_PACKETS
#include <nds.h>
#endif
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

// Host comparisons disable every native IPL shortcut on the reference side.
#ifndef SPC7_IPL_ENGINE
#define SPC7_IPL_ENGINE 1
#endif

// The ARM9 option, forwarded by tools/build_arm7.sh. Without it spc_proof stays zero.
#ifndef SNESDS_EARLY_ECHO_MASK
#define SNESDS_EARLY_ECHO_MASK 0
#endif
#ifndef SNESDS_ARM7_IPL_HANDSHAKE
#define SNESDS_ARM7_IPL_HANDSHAKE 0
#endif
#if SNESDS_ARM7_IPL_HANDSHAKE < 0 || SNESDS_ARM7_IPL_HANDSHAKE > 2
#error SNESDS_ARM7_IPL_HANDSHAKE must be 0 (scalar), 1 (single byte), or 2 (multiple bytes)
#endif

static uint8_t s_ram[0x10000] __attribute__((aligned(4)));
static uint8_t s_hidden[0x40];       // ARAM under the boot ROM while it is visible
static bool s_rom_readable;
static uint8_t s_dsp[0x80], s_dsp_adr;
#if SNESDS_APU_ORDERED
#define SR_ENV_CODE ARM7_COLD
#include "snesrecomp/dsp_env.h"
#if defined(ARM7) && defined(__NDS__)
__attribute__((section(".ewram_data")))
#endif
static SrDspEnv s_env;
static bool s_ordered, s_ordinary;
static uint8_t s_fault;
#define SPC7_STORE_BARRIER(a) sr_env_store(&s_env, (uint16_t)(a))
#endif
static uint8_t s_in[6], s_out[4];
static bool s_live_ports;
// A read joins open transactions. A same-port echo closes one and the host's
// read acknowledges the participating latches. New input revokes old evidence.
static uint8_t s_port_reads, s_port_ack, s_port_transactions[4], s_port_echoes[4];

typedef struct {
    uint64_t visible_after;
    uint8_t port, val, number;
#if SNESDS_APU_RECEIPTS
    uint8_t ticket;
#endif
} PortWrite7;
#define PORTQ 32u  // apu.c has 128; games keep a few pending; tunable: an overflow applies the oldest
static PortWrite7 s_q[PORTQ];
static uint32_t s_qh, s_qt;

// A published byte alone cannot tell a new echo from an equal older one. Number
// each write: an output proves write N if the driver read N before echoing it.
// Anything that bypasses numbered writes drops the proof, and the ARM9 waits.
#if SNESDS_EARLY_ECHO_MASK
static uint8_t s_port_write[4], s_port_proof[4];
// A candidate belongs to the accumulator. Only a verified store at the
// predicted cycle can promote it to a published echo.
static uint8_t s_echo_number, s_echo_port;
static uint64_t s_echo_cycle;

static void ForgetProof(unsigned port)
{
    s_port_write[port] = s_port_proof[port] = 0;
    if (s_echo_port == port) s_echo_number = 0;
}

ARM7_COLD static void ForgetProofs(void)
{
    for (unsigned port = 0; port < 4; ++port) ForgetProof(port);
    // A ring-retired command can still be awaiting its sample. Preserve
    // the byte and its deadline, but never certify it in the next driver.
    for (uint32_t q = s_qh; q != s_qt; ++q)
        s_q[q & (PORTQ - 1u)].number = 0;
}
#else
static inline void ForgetProofs(void) {}
#endif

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
    ForgetProofs();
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

#if SNESDS_APU_RECEIPTS
#include "spc7_receipts.inc"
#endif

// Boot ROM: copied from apu.c k_recomp_boot_rom (original firmware, not a Nintendo dump).
// Read the command mode before the host sees the echo and reuses port 1. A data byte is
// read, echoed, then stored.
static const uint8_t k_boot[0x40] = {
    0xcd,0xef,0xbd,0x20,0xe8,0x00,0xc6,0x1d,0xd0,0xfc,0xc6,0x8f,0xaa,0xf4,0x8f,0xbb,
    0xf5,0xe8,0xcc,0x2e,0xf4,0xfd,0x10,0x13,0xba,0xf6,0xda,0x00,0xeb,0xf5,0xfa,0xf4,
    0xf4,0xf0,0x17,0xeb,0xf4,0xd0,0xfc,0x2f,0x02,0xab,0x01,0x7e,0xf4,0xd0,0xe7,0xe4,
    0xf5,0xcb,0xf4,0xd7,0x00,0xfc,0xd0,0xf3,0xf0,0xef,0xdd,0x1f,0x00,0x00,0xc0,0xff,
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
#if SNESDS_EARLY_ECHO_MASK
    // Even an equal byte is a new command: the driver has not read it yet.
    ForgetProof(port);
    s_port_write[port] = w->number;
#endif
}

static inline __attribute__((always_inline)) void DrainPorts(uint64_t t)
{
    while (s_qh != s_qt && s_q[s_qh & (PORTQ - 1u)].visible_after < t) {
        ApplyPort(&s_q[s_qh & (PORTQ - 1u)]);
#if SNESDS_APU_RECEIPTS
        TraceApplied(&s_q[s_qh & (PORTQ - 1u)], (uint32_t)t, 0);
#endif
        ++s_qh;
    }
}

static uint8_t IoRead(uint16_t a)
{
    switch (a) {
    case 0xf2: return s_dsp_adr;
    case 0xf3: {
        const uint8_t reg = s_dsp_adr & 0x7fu;
#if SNESDS_APU_ORDERED
        if (s_ordered && ((reg & 15) == 8 || (reg & 15) == 9 || reg == 0x7c)) {
            const int result = (reg & 15) == 8 ?
                sr_env_read(&s_env, s_dsp, s_ram, reg >> 4, s_t) : -1;
            if (result >= 0) return (uint8_t)result;
            // Stop at this instruction. There is no concurrent exact DSP
            // on ARM7. The enclosing transaction must not publish a byte.
            if (!s_fault) s_fault = reg + 1;
            return 0;
        }
#endif
        return Dsp7_Read(reg);
    }
    case 0xf4: case 0xf5: case 0xf6: case 0xf7:
#if SNESDS_APU_RECEIPTS
        // Only tickets 1..63 are unread. A read sets the high bit.
        if (s_latch_ticket[a - 0xf4u] - 1u < SNESDS_RECEIPTS_MAX) TraceRead(a - 0xf4u);
#endif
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

#if SNESDS_APU_POLL_MESSAGE && SNESDS_ARM7_LIVE_BURST
#define SPC7_LIVE_STOP 1
static bool s_live_stop;
#endif
#if (SNESDS_CHUNK_APU_TRANSFERS && SNESDS_ARM7_PACKET_BURST) || defined(SPC7_LIVE_STOP)
// Live polls can observe any output. The packet driver observes port zero.
#define SPC7_POLL_STOP 1
static enum { POLL_OFF, POLL_ARMED, POLL_WRITE, POLL_SLEEP } s_poll_stop;
#endif

// Leave local RAM for the interpreter and audio IRQ when tracking echoes.
// Control register writes (timer setup and latch resets) are infrequent.
#if SNESDS_EARLY_ECHO_MASK
ARM7_COLD
#endif
static void WriteControl(uint8_t v)
{
    SyncTimers(s_t);
    for (unsigned i = 0; i < 3u; ++i) {
        const bool on = (v & (1u << i)) != 0;
        if (!s_timer[i].enabled && on) { s_timer[i].divider = 0; s_timer[i].counter = 0; }
        s_timer[i].enabled = on;
    }
    if (v & 0x10u) {
        s_in[0] = 0; s_in[1] = 0;
#if SNESDS_APU_RECEIPTS
        CloseLatch(0, SNESDS_RECEIPT_CLEARED);
        CloseLatch(1, SNESDS_RECEIPT_CLEARED);
#endif
        if (s_live_ports) { ForgetPort(0); ForgetPort(1); }
#if SNESDS_EARLY_ECHO_MASK
        ForgetProof(0); ForgetProof(1);
#endif
    }
    if (v & 0x20u) {
        s_in[2] = 0; s_in[3] = 0;
#if SNESDS_APU_RECEIPTS
        CloseLatch(2, SNESDS_RECEIPT_CLEARED);
        CloseLatch(3, SNESDS_RECEIPT_CLEARED);
#endif
        if (s_live_ports) { ForgetPort(2); ForgetPort(3); }
#if SNESDS_EARLY_ECHO_MASK
        ForgetProof(2); ForgetProof(3);
#endif
    }
    s_ram[0xf1] = v;
    SetRomReadable((v & 0x80u) != 0);
}

static void IoWrite(uint16_t a, uint8_t v)
{
#if SNESDS_APU_ORDERED
    // MOV dp,dp can deliver a refused DSP operand to a port in this opcode.
    if (s_fault) return;
#endif
    switch (a) {
    case 0xf1:
        WriteControl(v);
        return;
    case 0xf2: s_dsp_adr = v; break;
    case 0xf3:
        if (s_dsp_adr < 0x80u) {
#if SNESDS_APU_ORDERED
            if (s_ordered) sr_env_write(&s_env, s_dsp, s_dsp_adr, v, s_t);
#endif
            s_dsp[s_dsp_adr] = v;
            Dsp7_Write(s_dsp_adr, v, s_t);
        }
        break;
    case 0xf4: case 0xf5: case 0xf6: case 0xf7: {
        const unsigned port = a - 0xf4u;
#ifdef SPC7_POLL_STOP
        if (s_poll_stop == POLL_ARMED && (!port
#ifdef SPC7_LIVE_STOP
            || s_live_stop
#endif
        )) s_poll_stop = POLL_WRITE;
#endif
        s_out[port] = v;
        if (s_live_ports) {
            const uint8_t bit = (uint8_t)(s_port_reads & (1u << port));
            s_port_echoes[port] = bit && s_in[port] == v ? s_port_transactions[port] : 0;
            s_port_transactions[port] = bit;
#if SNESDS_EARLY_ECHO_MASK
            s_port_proof[port] = s_echo_number && port == s_echo_port && s_t == s_echo_cycle &&
                                 s_in[port] == v ? s_echo_number : 0;
            if (port == s_echo_port) s_echo_number = 0;
#endif
        }
#if SNESDS_APU_RECEIPTS
        if ((s_latch_ticket[port] & RECEIPT_READ_BIT) && s_in[port] == v) TraceMatch(port);
#endif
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
#if SNESDS_EARLY_ECHO_MASK
// Only direct MOV loads from I/O enter this path. Ordinary RAM reads and
// opcode dispatch pay no tracking cost.
static uint8_t ReadMovPort(uint32_t ad, uint64_t t, uint32_t pc, uint32_t op);
#define SPC7_MOV_IO(ad, t, pc, op) ReadMovPort(ad, t, pc, op)
#endif
#if SNESDS_APU_ORDERED
#define SPC7_HAS_ORDERED 1
#include "snesrecomp/spc_access.h"
#endif
// Keep per-opcode observation and early MOV echo tracking on the scalar
// path. The stock diagnostic builds need the same room for their counters.
#if SNESDS_APU_ORDERED && \
    !defined(SNESDS_ARM7_NO_IDLE_SKIP) && !defined(SNESDS_ARM7_PROFILE) && \
    !SNESDS_EARLY_ECHO_MASK && !SNESDS_ARM7_PCM_STATS && !SNESDS_APU_RECEIPTS
#define SPC7_ORDERED_POLLS 1
#define SR_SPC_DECODE ARM7_COLD
#include "snesrecomp/spc_poll.h"
static SrSpcPoll s_repeat;
static inline void ChangedCode(uint16_t addr)
{
    if (addr >= s_repeat.low && addr <= s_repeat.high) s_repeat.head = 0;
}
#undef SPC7_STORE_BARRIER
#define SPC7_STORE_BARRIER(a) do { sr_env_store(&s_env, (uint16_t)(a)); ChangedCode((uint16_t)(a)); } while (0)
static uint32_t Repeat(uint16_t head, uint32_t zero, uint32_t sp, uint64_t now, uint32_t span);
#endif
#include "spc7_core.inc"

#if SNESDS_EARLY_ECHO_MASK
// Follow a short, straight-line copy from the input latch to the output
// latch. A stable double read may compare A against the same port and
// retry on a mismatch. A payload byte may be copied through X. No other
// control flow, writes to code, or changes to A qualify. A new command
// cancels the prediction even if its byte is identical.
ARM7_COLD static void PredictEcho(unsigned ad, uint64_t cycle, uint32_t pc, bool page_zero)
{
    const unsigned port = ad - 0xf4u;
    if (port >= 4 || !(SNESDS_EARLY_ECHO_MASK & (1u << port)) || !s_port_write[port]) return;
    // Decline wrapping instruction streams and the switchable boot window.
    if (pc < 0x100u || pc > 0xffc0u - 8u) return;
    const uint8_t *p = s_ram + pc;
    if ((p[0] == 0x65 && p[1] == ad && !p[2] && p[3] == 0xd0) ||
        (page_zero && p[0] == 0x64 && p[1] == ad && p[2] == 0xd0)) {
        // Direct-page addressing can select page 1. Only allow the
        // direct-page compare when the load already proved page 0.
        cycle += k_cyc7[p[0]] + k_cyc7[0xd0];
        p += p[0] == 0x65 ? 5 : 4;
    } else if (page_zero && p[0] == 0xf8 && p[2] == 0xd8 && p[3] >= 0xf4 && p[3] <= 0xf7 && p[3] != ad) {
        cycle += k_cyc7[0xf8] + k_cyc7[0xd8];
        p += 4;
    }
    if (p[1] != ad || !((page_zero && p[0] == 0xc4) || (p[0] == 0xc5 && !p[2]))) return;
    s_echo_port = port;
    s_echo_number = s_port_write[port];
    s_echo_cycle = cycle;
}

static uint8_t ReadMovPort(uint32_t ad, uint64_t t, uint32_t pc, uint32_t op)
{
    const uint8_t value = IoReadAt(ad, t);
    if (op == 0xe4 || op == 0xe5) {
        s_echo_number = 0;
        if (ad >= 0xf4 && ad <= 0xf7)
            PredictEcho(ad, t + k_cyc7[op], pc, op == 0xe4);
    }
    return value;
}
#endif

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
#ifdef SPC7_ORDERED_POLLS
    return sr_spc_timer_post(t, ad - 0xfdu, tm->target, tm->divider);
#else
    const uint32_t shift = ad == 0xffu ? 4u : 7u;
    const uint8_t need = (uint8_t)(tm->target - tm->divider);
    const uint64_t d = need ? need : 256u;
    const uint64_t first = ((t + (1u << shift) - 1u) >> shift) << shift;  // next stage-1 tick
    return (uint32_t)(first + ((d - 1u) << shift) + 1u - t);
#endif
}

#ifdef SPC7_ORDERED_POLLS
// An eventful loop still reads a port and publishes every output at
// the original slot. Leave internal RAM for the scalar instruction loop.
ARM7_COLD static void ReplayPorts(const SrSpcPoll *p, uint64_t now, unsigned elapsed)
{
    for (unsigned lap = 0; lap < elapsed; lap += p->period) {
        for (unsigned i = 0; i < p->count; ++i) {
            const SrSpcEvent *e = &p->events[i];
            s_t = now + lap + e->at;
            if (e->destination) IoWrite(e->destination, s_ram[e->source]);
            else (void)IoRead(e->source);
        }
    }
}

// No new command can enter before the ordered deadline. Only timer
// posts can change the proved comparisons. Replay each retained port
// effect in order, including a repeated write of the same value.
ARM7_COLD static uint32_t Repeat(uint16_t head, uint32_t zero, uint32_t sp,
                                 uint64_t now, uint32_t span)
{
    SrSpcPoll *p = &s_repeat;
    if (head < 0x200 || (head != p->head && !sr_spc_poll_build(p, s_ram, k_cyc7, head))) return 0;
    if (span <= p->period || !sr_spc_poll_guard(p, zero, sp, s_ram, s_in)) return 0;
    uint32_t change[3];
    const uint64_t since = now - s_timer_sync;
    for (unsigned j = 0; j < 3; ++j) {
        if (!p->timer[j]) continue;
        if (s_timer[j].counter) return 0;
        const uint32_t post = IdleSkip(0xfdu + j, s_timer_sync);
        if (post && post <= since) return 0;
        change[j] = post ? post - (uint32_t)since : span;
    }
    const unsigned count = sr_spc_poll_laps(p, change, span);
    if (!count) return 0;
    const unsigned elapsed = count * p->period;
    if (p->count) ReplayPorts(p, now, elapsed);
    const uint64_t last = now + elapsed - p->period + p->last_timer;
    SyncTimers(last);
    if (!p->count || p->events[p->count-1].at < p->last_timer) s_t = last;
    return elapsed;
}
#endif

// A held compare_exchange_spc_pc (SNESDS_MSG_PCSWAP): applied once the PC is in range and
// the ARAM bytes match, checked between slices of at most 256 cycles while it is held.
static struct { bool on; uint16_t low, high, repl, addr; uint8_t n, bytes[16]; } s_swap;

// Keep the infrequent PC comparison in Thumb to leave room for the live wait loop.
#if defined(__arm__) && !defined(SNESDS_TEST_IPL_PACKETS)
__attribute__((target("thumb"), optimize("Os"), noinline))
#endif
#if SNESDS_APU_RECEIPTS
// Trace callbacks already run in main RAM. Keep this infrequent PC
// check there too so the extra call sites leave the full ARM7 stack.
ARM7_COLD
#endif
static void TrySwap(void)
{
    if (s_cpu.pc < s_swap.low || s_cpu.pc > s_swap.high) return;
    for (unsigned i = 0; i < s_swap.n; ++i)
        if (s_ram[(uint16_t)(s_swap.addr + i)] != s_swap.bytes[i]) return;
    s_cpu.pc = s_swap.repl;
    ForgetProofs();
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
#ifdef SPC7_POLL_STOP
        if (s_poll_stop >= POLL_WRITE) return;  // BurstPolls finishes the interrupted beat.
#endif
    }
    s_now = end;
}

#if SNESDS_APU_ORDERED
// One ordered command owns [s_now,end). Keep the instruction origin
// separate from its data access. A partial opcode waits at its original
// PC and start time, so a latch between commands can affect its read.
static void RunAtTo(uint64_t end)
{
    if (!s_ordered) {
        s_ordered = true;
        s_dsp[0x6c] = 0xe0;
    }
    if (s_next_op < end && !s_cpu.stopped) {
        if (s_fault) return;
        // RUN_AT carries 28 bits. A deferred access can add at most
        // one opcode's lead to the next slice.
        s_next_op += Spc7f_Run(&s_cpu, s_ram, s_next_op, (uint32_t)(end - s_next_op),
                                SPC7_ORDERED, NULL);
    }
    s_now = end;
}
#endif

ARM7_COLD static void Reset(void)
{
    memset(s_ram, 0, sizeof s_ram);
    s_rom_readable = false;
    SetRomReadable(true);
    memset(s_dsp, 0, sizeof s_dsp);
#if SNESDS_APU_ORDERED
    memset(&s_env, 0, sizeof s_env);
#ifdef SPC7_ORDERED_POLLS
    s_repeat.head = 0;
#endif
    s_ordinary = s_ordered = false;
    s_fault = 0;
#endif
    s_dsp_adr = 0;
    memset(s_in, 0, sizeof s_in);
    memset(s_out, 0, sizeof s_out);
    ResetPortEvidence();
    memset(s_timer, 0, sizeof s_timer);
    s_timer_sync = s_now = s_t = 0;
    s_next_op = 7;  // apu_reset: cpuCyclesLeft = 7
#if SNESDS_APU_RECEIPTS
    ClearReceipts();
#endif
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
static void PushNumberedPort(uint8_t port, uint8_t val, uint8_t number, uint64_t target)
{
    if (s_qt - s_qh >= PORTQ) {
        ApplyPort(&s_q[s_qh & (PORTQ - 1u)]);
#if SNESDS_APU_RECEIPTS
        TraceApplied(&s_q[s_qh & (PORTQ - 1u)], (uint32_t)s_now, SNESDS_RECEIPT_FORCED);
#endif
        ++s_qh;
    }
    // Drained by the first sample boundary at or after both the target sample and now.
    uint64_t at = target << 5;
    const uint64_t now_slot = (s_now + 31u) & ~(uint64_t)31u;
    if (at < now_slot) at = now_slot;
    PortWrite7 *w = &s_q[s_qt & (PORTQ - 1u)];
    w->visible_after = at;
    w->port = port;
    w->val = val;
    w->number = number;
#if SNESDS_APU_RECEIPTS
    w->ticket = 0;
#endif
    ++s_qt;
}

// A write made here for a packet transfer: it has no number, so nothing proves it.
static inline __attribute__((always_inline)) void PushPort(uint8_t port, uint8_t val, uint64_t target)
{
    PushNumberedPort(port, val, 0, target);
}

ARM7_COLD static void Upload(uint32_t entry, uint32_t requested_pc, uint32_t max_cycles,
                             uint32_t control, const uint32_t *stops, unsigned nstops)
{
#if SNESDS_APU_RECEIPTS
    ClearReceipts();
#endif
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
#if SNESDS_APU_ORDERED
    if (s_ordered) { SPC7_STORE_BARRIER(addr); }
#endif
    // Uploads write raw ARAM (common_rtl.c writes apu->ram), under the boot ROM too.
    if (s_rom_readable && addr >= 0xffc0u) s_hidden[addr - 0xffc0u] = v;
    else s_ram[addr] = v;
}

#if SNESDS_APU_POLL_MESSAGE
static unsigned PollPorts(uint32_t message, uint32_t long_polls)
{
    const unsigned port = (message >> 16) & 3u;
    const bool word = (message & (1u << 18)) != 0;
    const unsigned mask = (word ? 3u : 1u) << port;
    const uint16_t token = (uint16_t)message;
    for (unsigned count = 1; count <= 32; ++count, long_polls >>= 1) {
#ifdef SPC7_LIVE_STOP
        // A scalar first beat consumes any pending echo. Subsequent reads
        // see the same value and no new echo until the next output write.
        // Stop before STOP/SLEEP so they charge only their own scalar beat.
        if (count == 2 && !s_swap.on && !s_cpu.stopped) {
            const uint64_t start = s_now;
            const unsigned cycles = 62u + __builtin_popcount(long_polls);
            s_live_stop = true;
            s_poll_stop = POLL_ARMED;
            RunTo(start + cycles);
            const unsigned reason = s_poll_stop;
            s_poll_stop = POLL_OFF;
            s_live_stop = false;
            if (reason == POLL_ARMED) return 32;
            // RunTo leaves s_now at start when interrupted. Locate the
            // first beat ending strictly after the opcode started.
            const unsigned at = (unsigned)((reason == POLL_WRITE ? s_t : s_next_op) - start);
            unsigned prefix = 0;
            while (count < 32 && prefix + 2u + (long_polls & 1u) <= at) {
                prefix += 2u + (long_polls & 1u);
                long_polls >>= 1;
                ++count;
            }
            s_now = start + prefix;
        }
#endif
        RunTo(s_now + 2u + (long_polls & 1u));
        uint16_t value = s_out[port];
        if (word) value |= (uint16_t)s_out[port + 1u] << 8;
        ObservePorts(mask);
        if ((value == token) != ((message & (1u << 19)) != 0)) return count;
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

#if SNESDS_ARM7_NATIVE_IPL || SNESDS_ARM7_PACKET_BURST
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

#endif

#if SNESDS_ARM7_PACKET_BURST
// Until the interpreter writes $F4, an unmatched token remains unmatched
// and the port-zero echo remains empty. Run the same opcodes, including
// queued input deadlines, but only observe the first beat that can differ.
// Return zero without side effects if even the first beat needs scalar handling.
ARM7_UPLOAD static unsigned BurstPolls(PacketClock *clock, uint8_t token, unsigned limit)
{
    if (!limit || limit > 256 || s_swap.on || s_cpu.stopped || s_out[0] == token ||
        s_port_echoes[0] || clock->phase_step != 16u * SR_APU_PACKET_PHASE_UNIT / 7u ||
        (!clock->elapsed && (!clock->first_cycles || clock->first_cycles > 3u)))
        return 0;

    uint64_t phase;
    uint32_t cycles = PacketSpan(clock, limit, &phase);
    unsigned polls = limit;
    s_poll_stop = POLL_ARMED;
    RunTo(s_now + cycles);
    const unsigned reason = s_poll_stop;
    s_poll_stop = POLL_OFF;
    if (reason != POLL_ARMED) {
        // RunTo left s_now at the start of the grant. The event belongs
        // to the first beat ending strictly after its opcode starts.
        const uint32_t t = (uint32_t)((reason == POLL_WRITE ? s_t : s_next_op) - s_now);
        polls = 1u + (t * 7u >> 4);
        if (polls > limit) polls = limit;
        while (polls > 1 && PacketSpan(clock, polls - 1u, &phase) > t) --polls;
        while (polls < limit && PacketSpan(clock, polls, &phase) <= t) ++polls;
        cycles = PacketSpan(clock, polls, &phase);
        RunTo(s_now + cycles);
    }
    clock->phase = phase;
    clock->elapsed += cycles;
    ObservePorts(1u);
    return polls;
}
#endif

#if SNESDS_ARM7_NATIVE_IPL
#if SNESDS_ARM7_IPL_HANDSHAKE == 1 || defined(SNESDS_TEST_IPL_PACKETS)
#include "spc7_ipl_packet.inc"
#endif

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

#if SNESDS_ARM7_NATIVE_IPL && SNESDS_ARM7_IPL_HANDSHAKE == 2
#include "spc7_ipl_multi.inc"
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
    const bool native_ipl = SPC7_IPL_ENGINE && state.format == SR_APU_PACKET_IPL_BYTE && s_rom_readable &&
        Spc7IplMapped(s_ram);
#endif
    PacketClock clock = {
        .phase = reply->phase,
        .phase_after_first = state.phase_after_first, .phase_step = state.phase_step,
        .first_cycles = state.first_cycles,
    };
    uint32_t count = 0, tail_polls = 0, last_reply = reply->last_reply;
    for (unsigned i = 0; i < state.count; ++i) {
#if SNESDS_ARM7_NATIVE_IPL && SNESDS_ARM7_IPL_HANDSHAKE == 1
        if (native_ipl &&
            TryIplByte(&clock, &state, token, (uint8_t)state.words[i], &reply->packets[i])) {
            last_reply = token++;
            ++count;
            continue;
        }
#elif SNESDS_ARM7_NATIVE_IPL && SNESDS_ARM7_IPL_HANDSHAKE == 2
        if (native_ipl) {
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
#if SNESDS_ARM7_PACKET_BURST
            if (!s_rom_readable) {
                const unsigned span = BurstPolls(&clock, token, 256u - polls);
                if (span) {
                    polls += span;
                    last_reply = s_out[0];
                    continue;
                }
            }
#endif
#if SNESDS_ARM7_NATIVE_IPL
            if (native_ipl && s_rom_readable && s_cpu.pc != 0xfff1 && s_out[0] != token && !s_port_echoes[0]) {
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

#if SPC7_UPLOAD_IN_VRAM
extern uint32_t __vram7_text_start[], __vram7_text_end[], __vram7_text_lma[];
static bool s_vram7_code;
#endif

ARM7_COLD void Spc7_Pump(void)
{
    SnesDsShared *sh = (SnesDsShared *)SNESDS_SHARED_ARM7;
    if (sh->magic != SNESDS_SHARED_MAGIC) return;
#if SPC7_UPLOAD_IN_VRAM
    // The ARM9 maps the banks before it publishes the header. VRAM takes no byte writes.
    if (!s_vram7_code) {
        for (uint32_t *to = __vram7_text_start, *from = __vram7_text_lma; to < __vram7_text_end; )
            *to++ = *from++;
        s_vram7_code = true;
    }
#endif
#if SNESDS_APU_RECEIPTS
    if (!sh->arm7_ready) ReceiptPage7()->ready = SNESDS_RECEIPTS_MAGIC;
#endif
#if SNESDS_APU_ORDERED
    const bool paired = sh->pad9[0] == SNESDS_ORDERED_ABI;
    uint32_t ordered_cycles = 0;
    sh->arm7_ready = paired ? SNESDS_ORDERED_ABI : 1;
#else
    sh->arm7_ready = 1;
#endif
    s_live_ports = sh->spc_live_ports;
    const volatile uint32_t *ring = (const volatile uint32_t *)(SNESDS_SHARED_ARM7 + SNESDS_RING_OFFSET);
    uint32_t r = sh->ring_read;
    const uint32_t w = sh->ring_write;
    if (r == w) return;
    const uint32_t t0 = Clock7();
    while (r != w) {
        const uint32_t m = RingWord(ring, r);
#if SNESDS_APU_ORDERED
        // A raw ARAM write is observable in either mode. Neither mode
        // can take over the other's in-flight pipeline without a reset.
        const unsigned kind = m >> 28;
        if (kind == SNESDS_MSG_LATCH || kind == SNESDS_MSG_RUN_AT) {
            if ((!paired || s_ordinary) && !s_fault) s_fault = 0xff;
        } else if (kind != SNESDS_MSG_RESET && kind != SNESDS_MSG_DATA &&
                   kind != SNESDS_MSG_OBSERVE) {
            if (s_ordered && !s_fault) s_fault = 0xff;
            s_ordinary = true;
        }
        if (s_fault && kind != SNESDS_MSG_RESET) {
            // No effects until reset. Consume the complete message so a
            // payload cannot be mistaken for a reset or hide a real one.
            switch (kind) {
            case SNESDS_MSG_DATA: r += 2 + ((RingWord(ring, r + 1) + 3u) >> 2); break;
            case SNESDS_MSG_PCSWAP: r += 3 + (((m & 0xffu) + 3u) >> 2); break;
            case SNESDS_MSG_UPLOAD: r += 3 + ((m >> 8) & 0xffu); break;
            case SNESDS_MSG_PORT: r += 3; break;
            case SNESDS_MSG_POLL: r += 2; break;
            default: ++r; break;
            }
            continue;
        }
#endif
        switch (m >> 28) {
        case SNESDS_MSG_RUN: RunTo(s_now + (m & 0x0fffffffu)); r += 1; break;
#if SNESDS_APU_ORDERED
        case SNESDS_MSG_RUN_AT: RunAtTo(s_now + (m & 0x0fffffffu)); ++r; break;
        case SNESDS_MSG_LATCH: {
            if (!s_ordered) RunAtTo(s_now);
            // RUN retired every earlier opcode. Several writes may arrive
            // at one cycle, including immediately before a port read.
            const PortWrite7 latch = {.port = (uint8_t)((m >> 8) & 3u), .val = (uint8_t)m};
            ApplyPort(&latch);
            ++r;
            break;
        }
#endif
        case SNESDS_MSG_PORT:
            PushNumberedPort((uint8_t)((m >> 8) & 3u), (uint8_t)m, (uint8_t)(m >> 16),
                             RingWord(ring, r + 1) | (uint64_t)RingWord(ring, r + 2) << 32);
#if SNESDS_APU_RECEIPTS
            if ((m >> 10) & SNESDS_RECEIPTS_MAX) TraceQueued(m, r + 3u);
#endif
            r += 3;
            break;
        case SNESDS_MSG_RESET: Reset(); r += 1; break;
        case SNESDS_MSG_DATA: {
            ForgetProofs();
            uint16_t addr = (uint16_t)m;
            const uint32_t len = RingWord(ring, r + 1);
            for (uint32_t i = 0; i < len; ++i)
                DataWrite((uint16_t)(addr + i), (uint8_t)(RingWord(ring, r + 2 + (i >> 2)) >> ((i & 3u) * 8u)));
            r += 2 + ((len + 3u) >> 2);
            s_sample_data_pending |= len != 0;
            if ((m & (1u << 16)) && s_sample_data_pending) {  // SnesDs_Apu7WriteAram
                Dsp7_SamplesChanged();
                s_sample_data_pending = false;
            }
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
            ForgetProofs();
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
#if SNESDS_APU_POLL_MESSAGE
        case SNESDS_MSG_POLL:
            sh->spc_poll_count = PollPorts(m, RingWord(ring, r + 1));
            r += 2;
            break;
#endif
#if SNESDS_CHUNK_APU_TRANSFERS
        case SNESDS_MSG_PACKETS: ForgetProofs(); TransferPackets(); r += 1; break;
#endif
        default: r = w; break;  // corrupt: drop the rest
        }
#if SNESDS_APU_ORDERED
        // Give the waiting CPU proof of progress during a long catch-up.
        // Stop only at a complete command. The live pump immediately
        // resumes any suffix after publishing the corresponding reply.
        if (kind == SNESDS_MSG_RUN_AT) {
            ordered_cycles += m & 0x0fffffffu;
            if (ordered_cycles >= 65536u) break;
        }
#endif
    }
    if (s_live_ports) {
        uint32_t ack = s_port_ack;
        for (uint32_t q = s_qh; q != s_qt; ++q)
            ack &= ~(1u << s_q[q & (PORTQ - 1u)].port);
        sh->spc_ack_mask = ack;
        sh->spc_ports = (uint32_t)s_out[0] | (uint32_t)s_out[1] << 8 |
                        (uint32_t)s_out[2] << 16 | (uint32_t)s_out[3] << 24;
#if SNESDS_EARLY_ECHO_MASK
        sh->spc_proof = (uint32_t)s_port_proof[0] | (uint32_t)s_port_proof[1] << 8 |
                        (uint32_t)s_port_proof[2] << 16 | (uint32_t)s_port_proof[3] << 24;
#endif
    }
#if SNESDS_APU_ORDERED
    if (paired) {
        sh->ordered_fault = s_fault;
        sh->ordered_next = s_live_ports && s_ordered && !s_fault && !s_cpu.stopped
            ? sr_spc_next_access(s_now, s_next_op, (uint16_t)s_cpu.pc, s_ram) : 0;
    }
#endif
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
