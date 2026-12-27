// ARM9 side of the ARM7 audio: forwards what the real APU would see (cycles run, CPU port
// writes, uploads, resets) to the ARM7 through the shared ring (snesds/include/snesds_shared.h).
// Policy-based replies use the staged event stream once per SNES frame. Live replies
// publish pending events before reading the ARM7 output latches.
#include <nds.h>
#include <stdlib.h>
#include <string.h>

#include "snesds_shared.h"
#include "hw_trace.h"
#include "touch_menu.h"
#include "snes/apu.h"
#include "snesrecomp/platform_hooks.h"
#include "snesrecomp/spc_upload.h"
#if SNESDS_CHUNK_APU_TRANSFERS || SNESDS_APU_WAITS
#include "snesrecomp/apu_packets.h"
#endif

// 32 KB: a full frame of RUN/PORT traffic is a few hundred words; uploads come in 16 KB
// chunks (4098 words each) and flush to the ring as the stage fills.
#ifndef SNESDS_APU_STAGE_WORDS
#define SNESDS_APU_STAGE_WORDS (8u * 1024u)
#endif
#define STAGE_WORDS SNESDS_APU_STAGE_WORDS
_Static_assert(STAGE_WORDS >= 2u + 16384u / 4u && STAGE_WORDS >= 3u + SR_SPC_UPLOAD_STOP_PC_MAX &&
               STAGE_WORDS <= 8192u, "ARM9 stage must hold a complete ARAM transfer");
#if SNESDS_APU_ORDERED
#if !defined(SNESRECOMP_HAS_APU_STABLE_AT) || !defined(SNESRECOMP_HAS_APU_PORT_AT)
#error SNESDS_APU_ORDERED needs the master-clock port and stable observation hooks
#endif
static void ConnectOrdered(void);
#include "snesrecomp/spc_access.h"
static SrSpcObservation s_snapshot;
#endif
static uint32_t s_stage[STAGE_WORDS];
static uint32_t s_n, s_last_run = UINT32_MAX;
static bool s_on;
uint32_t g_snesds_apu7_stalls;  // flushes that waited for ring space
uint32_t g_snesds_apu7_ring_peak;  // peak published queue depth, in words

// A relaxed first read may use the last published latch after ARM7 passes
// the write in the ring. Early replies additionally require a port whose
// caller retries on any mismatch with the last byte written (PORTING.md).
#ifndef SNESDS_RELAXED_PORTS
#define SNESDS_RELAXED_PORTS 0
#endif
#ifndef SNESDS_EARLY_ECHO_MASK
#define SNESDS_EARLY_ECHO_MASK 0
#endif
#if (SNESDS_EARLY_ECHO_MASK & ~0x0f) || (SNESDS_EARLY_ECHO_MASK && !SNESDS_RELAXED_PORTS)
#error SNESDS_EARLY_ECHO_MASK requires SNESDS_RELAXED_PORTS and a four-bit port mask
#endif
#if SNESDS_RELAXED_PORTS
static uint32_t s_port_at[4];   // ring position after the last write of each port
static uint8_t s_ports_read;    // ports read since the last SNES frame
static uint8_t s_sync_ports;    // first read per port after a change of driver
uint32_t g_snesds_apu7_relaxed_reads;  // answered without waiting
#if SNESDS_EARLY_ECHO_MASK
static uint8_t s_numbered_ports;       // ports written since the last driver change
static uint8_t s_port_value[4];
static uint8_t s_port_number[4];       // of the last write, 1 to 255; 0 is never sent
uint32_t g_snesds_apu7_early_reads;    // subset answered before ARM7 reached the write
uint32_t g_snesds_apu7_proven_reads;   // subset: an echo of this very write, with work queued
#endif
#endif

static SnesDsShared *Sh(void) { return (SnesDsShared *)SNESDS_SHARED_ARM9; }

#if SNESDS_APU_RECEIPTS
#include "snesds_apu_receipts.h"
#ifndef SNESDS_APU_RECEIPTS_FROM
#define SNESDS_APU_RECEIPTS_FROM 0u
#endif
#ifndef SNESDS_APU_RECEIPTS_TO
#define SNESDS_APU_RECEIPTS_TO UINT32_MAX
#endif
#ifndef SNESDS_APU_RECEIPTS_MASK
#define SNESDS_APU_RECEIPTS_MASK 15u
#endif
_Static_assert(SNESDS_APU_RECEIPTS_FROM <= SNESDS_APU_RECEIPTS_TO &&
               SNESDS_APU_RECEIPTS_MASK > 0 && SNESDS_APU_RECEIPTS_MASK <= 15,
               "invalid audio trace window or port mask");
extern uint32_t g_snesds_apu_trace_frame;
uint32_t SnesDs_Clock(void);

static SnesDsApuReceipts *ReceiptPage9(void)
{
    return (SnesDsApuReceipts *)(SNESDS_SHARED_ARM9 + SNESDS_RECEIPTS_OFFSET);
}

// The slot travels with the write, independently of any port echo number.
// Packet requests have no individual ARM9 port writes. Count them separately.
static void TraceCommand(uint32_t *message, bool packet)
{
    SnesDsApuReceipts *page = ReceiptPage9();
    const uint32_t frame = g_snesds_apu_trace_frame;
    if (frame < page->from || frame > page->to) return;
    if (packet) {
        ++page->packets;
    } else {
        const unsigned port = (*message >> 8) & 3u;
        if (!(page->mask & (1u << port))) return;
        ++page->scalar;
        if (page->count == SNESDS_RECEIPTS_MAX) {
            ++page->dropped;
        } else {
            SnesDsApuWrite *write = &page->writes[page->count];
            *write = (SnesDsApuWrite){Sh()->ring_write + s_n, *message & 0x3ffu, frame,
                SnesDs_Clock(), message[1], message[2], page->scalar, 0};
            DC_FlushRange(write, sizeof *write);
            *message |= (++page->count) << 10;
        }
    }
    DC_FlushRange(page, 32);
}
#endif

#if SNESDS_DSP_MIX_GUARD
static uint8_t s_volume = kSnesDsVolumeMost;

// A squared curve gives finer control at low volumes.
static unsigned VolumeCut(void)
{
    const unsigned whole = kSnesDsVolumeMost * kSnesDsVolumeMost;
    return kSnesDsMixerGain - (kSnesDsMixerGain * s_volume * s_volume + whole / 2u) / whole;
}

int SnesDs_Volume(void) { return s_volume; }
void SnesDs_SetVolume(int step)
{
    s_volume = (uint8_t)(step < 0 ? 0 : step > kSnesDsVolumeMost ? kSnesDsVolumeMost : step);
    if (!s_on) return;  // Publish the initial setting with the rest of the header.
    SnesDsShared *sh = Sh();
    sh->volume_cut = VolumeCut();
    DC_FlushRange(sh, 32);
}
#else
int SnesDs_Volume(void) { return kSnesDsVolumeMost; }
void SnesDs_SetVolume(int step) { (void)step; }
#endif

void SnesDs_Apu7Init(bool live_ports)
{
#if SNESDS_APU_ORDERED
    s_snapshot.remaining = 0;
#endif
#if SNESDS_ARM7_PCM_VRAM
#if SNESDS_ARM7_PCM_BANK_D
    // The ARM7 copies its upload code as soon as the header is published.
    vramSetBankD(VRAM_D_ARM7_0x06000000);
#else
    // The ARM7's sample cache: VRAM C at 0x06000000 and D at 0x06020000 on its bus.
    // Lend C before publishing the header: the ARM7 then copies its upload code there.
    vramSetBankC(VRAM_C_ARM7_0x06000000);
#if SNESDS_M7_CAPTURE
    vramSetBankD(VRAM_D_LCD);
#elif SNESDS_3D_TEXTURES
    // Bank D is the 3D texture slot (SnesDs_VideoHwInit); the cache keeps C only.
#else
    vramSetBankD(VRAM_D_ARM7_0x06020000);
#endif
#endif
#endif
    SnesDsShared *sh = Sh();
    memset(sh, 0, sizeof *sh);
#if SNESDS_APU_RECEIPTS
    SnesDsApuReceipts *page = ReceiptPage9();
    memset(page, 0, sizeof *page);
    page->magic = SNESDS_RECEIPTS_MAGIC;
    page->mask = SNESDS_APU_RECEIPTS_MASK;
    page->from = SNESDS_APU_RECEIPTS_FROM;
    page->to = SNESDS_APU_RECEIPTS_TO;
    DC_FlushRange(page, sizeof *page); // before ARM7 takes ownership of its half
#endif
    sh->spc_live_ports = live_ports;
#if SNESDS_APU_ORDERED
    if (live_ports) sh->pad9[0] = SNESDS_ORDERED_ABI;
#endif
#if SNESDS_DSP_MIX_GUARD
    sh->volume_cut = VolumeCut();
#endif
    sh->magic = SNESDS_SHARED_MAGIC;
    DC_FlushRange(sh, sizeof *sh);
    s_on = true;
#if SNESDS_APU_ORDERED
    ConnectOrdered();
#endif
}

static void Publish(void)
{
    if (!s_on || s_n == 0) return;
    SnesDsShared *sh = Sh();
    volatile uint32_t *ring = (volatile uint32_t *)(SNESDS_SHARED_ARM9 + SNESDS_RING_OFFSET);
    uint32_t w = sh->ring_write;
    uint32_t pending;
    for (;;) {  // wait for room (the ARM7 empties the ring every vblank)
        DC_InvalidateRange((void *)&sh->ring_read, 32);
        pending = w - sh->ring_read;
        if (SNESDS_RING_WORDS - pending > s_n) break;
        ++g_snesds_apu7_stalls;
        swiDelay(2000);
    }
    if (pending + s_n > g_snesds_apu7_ring_peak) g_snesds_apu7_ring_peak = pending + s_n;
    const uint32_t start = w & (SNESDS_RING_WORDS - 1u);
    const uint32_t first = s_n < SNESDS_RING_WORDS - start ? s_n : SNESDS_RING_WORDS - start;
    memcpy((void *)(ring + start), s_stage, first * 4u);
    DC_FlushRange((void *)(ring + start), first * 4u);
    if (first < s_n) {
        memcpy((void *)ring, s_stage + first, (s_n - first) * 4u);
        DC_FlushRange((void *)ring, (s_n - first) * 4u);
    }
    sh->ring_write = w + s_n;
    DC_FlushRange(sh, 32);
    // Tell a waiting ARM7, which watches this nibble and not main RAM.
    static unsigned bell;
    REG_IPC_SYNC = (uint16_t)((REG_IPC_SYNC & 0xf0ffu) | (++bell & 15u) << 8);
    s_n = 0;
    s_last_run = UINT32_MAX;
}

// Once per SNES frame (main.c).
void SnesDs_Apu7Flush(void)
{
    Publish();
#if SNESDS_RELAXED_PORTS
    s_ports_read = 0;
#endif
}

#if SNESDS_APU_ORDERED
static uint32_t *Stage(uint32_t words)
#else
static uint32_t *Reserve(uint32_t words)
#endif
{
    if (s_n + words > STAGE_WORDS) Publish();
    uint32_t *p = s_stage + s_n;
    s_n += words;
    return p;
}

#if SNESDS_APU_ORDERED
// Any command other than an ordered advance or an observation is a
// barrier, including a same-value latch write, reset or raw ARAM upload.
static uint32_t *Reserve(uint32_t words)
{
    s_snapshot.remaining = 0;
    return Stage(words);
}
#endif

static void SnesDs_Apu7Run(uint32_t cycles)
{
    if (!s_on || cycles == 0) return;
    if (s_n != 0 && s_last_run == s_n - 1u &&
#if SNESDS_APU_ORDERED
        s_stage[s_last_run] >> 28 == SNESDS_MSG_RUN &&
#endif
        (s_stage[s_last_run] & 0x0fffffffu) + cycles < 0x0fffffffu) {
        s_stage[s_last_run] += cycles;
        return;
    }
    uint32_t *p = Reserve(1);
    *p = (uint32_t)SNESDS_MSG_RUN << 28 | cycles;
    s_last_run = s_n - 1u;
}

static void SnesDs_Apu7Port(uint8_t port, uint8_t value, uint64_t target_sample)
{
    if (!s_on) return;
    uint32_t *p = Reserve(3);
    p[0] = (uint32_t)SNESDS_MSG_PORT << 28 | (uint32_t)(port & 3u) << 8 | value;
    p[1] = (uint32_t)target_sample;
    p[2] = (uint32_t)(target_sample >> 32);
#if SNESDS_APU_RECEIPTS
    TraceCommand(p, false);
#endif
#if SNESDS_RELAXED_PORTS
    s_port_at[port & 3u] = Sh()->ring_write + s_n;
#if SNESDS_EARLY_ECHO_MASK
    s_numbered_ports |= (uint8_t)(1u << (port & 3u));
    s_port_value[port & 3u] = value;
    if (++s_port_number[port & 3u] == 0) s_port_number[port & 3u] = 1;
    p[0] |= (uint32_t)s_port_number[port & 3u] << 16;
#endif
#endif
}

// A reset or an upload: no reply from before it answers a later read.
static void PortsChanged(void)
{
#if SNESDS_RELAXED_PORTS
    // Subsequent port writes and frame flushes must not lose the read fence.
    // ACKs have their own progress check: a batched poll can observe an
    // echo without a scalar read, even for data on another port.
    s_sync_ports = 0x0fu;
#if SNESDS_EARLY_ECHO_MASK
    // Keep the counters advancing across fences. No pre-fence command can
    // qualify, even after a synchronous read clears its first-read fence.
    s_numbered_ports = 0;
#endif
    for (unsigned port = 0; port < 4; ++port) s_port_at[port] = Sh()->ring_write + s_n;
#endif
}

static void SnesDs_Apu7Reset(void)
{
    if (!s_on) return;
    *Reserve(1) = (uint32_t)SNESDS_MSG_RESET << 28;
    PortsChanged();
}

// After an upload wrote ARAM (apu->ramWritten marks the bytes, apu->auditWritesEnabled is
// set at startup): send the written runs, then the control the runtime applies next.
static void SnesDs_Apu7Upload(Apu *apu, const SrSpcUploadContext *up)
{
    if (!s_on) return;
    for (uint32_t a = 0; a < 0x10000u;) {
        if (!(apu->ramWritten[a >> 3] & (1u << (a & 7u)))) {
            a = (apu->ramWritten[a >> 3] == 0 && (a & 7u) == 0) ? a + 8u : a + 1u;
            continue;
        }
        uint32_t e = a;
        while (e < 0x10000u) {
            const uint8_t bits = apu->ramWritten[e >> 3];
            if (bits == 0xffu) e = (e | 7u) + 1u;
            else if (bits & (1u << (e & 7u))) ++e;
            else break;
        }
        for (uint32_t s = a; s < e;) {  // chunks that fit the stage
            const uint32_t len = e - s < 16384u ? e - s : 16384u;
            uint32_t *p = Reserve(2 + ((len + 3u) >> 2));
            p[0] = (uint32_t)SNESDS_MSG_DATA << 28 | s;
            p[1] = len;
            memset(p + 2, 0, ((len + 3u) >> 2) * 4u);
            memcpy(p + 2, apu->ram + s, len);
            s += len;
        }
        a = e;
    }
    memset(apu->ramWritten, 0, sizeof apu->ramWritten);
    const unsigned n = up->stop_pc_count <= SR_SPC_UPLOAD_STOP_PC_MAX ? up->stop_pc_count : 0u;
    uint32_t *p = Reserve(3 + n);
    p[0] = (uint32_t)SNESDS_MSG_UPLOAD << 28 | n << 8 | (up->control_flags & 3u);
    p[1] = up->entry_point | (uint32_t)up->requested_pc << 16;
    p[2] = up->max_cycles;
    for (unsigned i = 0; i < n; ++i) p[3 + i] = up->stop_pc[i];
    PortsChanged();
}

// A port's native ARAM upload: the same data message as SnesDs_Apu7Upload, with no control
// after it. Bit 16 asks the ARM7 to drop its decoded samples once the bytes are written.
void SnesDs_Apu7WriteAram(uint16_t address, const uint8_t *bytes, uint32_t length)
{
    if (!s_on) return;
    while (length) {
        const uint32_t len = length < 16384u ? length : 16384u;
        uint32_t *p = Reserve(2 + ((len + 3u) >> 2));
        p[0] = (uint32_t)SNESDS_MSG_DATA << 28 | 1u << 16 | address;
        p[1] = len;
        memset(p + 2, 0, ((len + 3u) >> 2) * 4u);
        memcpy(p + 2, bytes, len);
        address = (uint16_t)(address + len);
        bytes += len;
        length -= len;
        PortsChanged();
    }
}

// The runner's compare_exchange_spc_pc (a game resuming a resident uploader in ARAM):
// the ARM7 holds the request until its SPC700 matches, so report it as written here.
static void SnesDs_Apu7PcSwap(uint16_t low, uint16_t high, uint16_t replacement, uint16_t aram_address,
                              const uint8_t *aram, uint32_t count)
{
    if (!s_on) return;
    uint32_t *p = Reserve(3 + ((count + 3u) >> 2));
    p[0] = (uint32_t)SNESDS_MSG_PCSWAP << 28 | (count & 0xffu);
    p[1] = low | (uint32_t)high << 16;
    p[2] = replacement | (uint32_t)aram_address << 16;
    memset(p + 3, 0, ((count + 3u) >> 2) * 4u);
    memcpy(p + 3, aram, count);
    PortsChanged();
}

// Either an ARM9 reply policy or a synchronous ARM7 reply completes this backend.
static SrApuBackend s_backend = {
    .run = SnesDs_Apu7Run,
    .port_deliver = SnesDs_Apu7Port,
    .reset = SnesDs_Apu7Reset,
    .upload = SnesDs_Apu7Upload,
    .pc_swap = SnesDs_Apu7PcSwap,
};

uint32_t g_snesds_apu7_live_reads;
uint32_t g_snesds_apu7_live_writes_acknowledged;
// Round trips: times the ARM9 stopped until the ARM7 had caught up, and how
// often it looked whether it had.
uint32_t g_snesds_apu7_syncs, g_snesds_apu7_sync_tries;

static SnesDsShared *Sync(void)
{
#if SNESDS_HW_TRACE && SNESDS_HW_TRACE_SYNC
    const uint32_t start = SnesDs_Clock();
#endif
    Publish();
    ++g_snesds_apu7_syncs;
    SnesDsShared *sh = Sh();
    const uint32_t target = sh->ring_write;
#if SNESDS_APU_ORDERED
    uint32_t pending = 0;
#endif
    unsigned tries = 0;
    while (tries < 1048576u) {
        DC_InvalidateRange((void *)&sh->ring_read, sizeof(*sh) - 32u);
        const uint32_t read = sh->ring_read;
        if (read == target) {
            g_snesds_apu7_sync_tries += tries;
#if SNESDS_HW_TRACE && SNESDS_HW_TRACE_SYNC
            ++g_snesds_trace_sync_count;
            g_snesds_trace_sync_ticks += SnesDs_Clock() - start;
#endif
            return sh;
        }
        swiDelay(2);
        ++tries;
#if SNESDS_APU_ORDERED
        if (tries == 1) pending = target - read;
        // Only renew on a strictly smaller outstanding count for this
        // fixed target. Unsigned subtraction covers ring counter wrap.
        if (tries == 1048576u && sh->arm7_ready == SNESDS_ORDERED_ABI &&
            pending < SNESDS_RING_WORDS && target - read < pending) {
            g_snesds_apu7_sync_tries += tries;
            tries = 0;
        }
#endif
    }
    abort();
}

#if SNESDS_RELAXED_PORTS
// ARM7 publishes ring_read last. Read it before sampling either latch or ACK.
static uint32_t Arm7Position(void)
{
    const SnesDsShared *sh = Sh();
    DC_InvalidateRange((void *)&sh->ring_read, sizeof(*sh) - 32u);
    return sh->ring_read;
}

static bool ReadPublished(uint8_t mask, uint32_t *ports, bool *observe)
{
    if (mask & (s_ports_read | s_sync_ports)) return false;
#if SNESDS_EARLY_ECHO_MASK
    // In a mixed protocol, other ports can implement non-echo handshakes.
    if (!(mask & SNESDS_EARLY_ECHO_MASK & s_numbered_ports)) return false;
#endif
    unsigned port;
    switch (mask) {
    case 1: port = 0; break;
    case 2: port = 1; break;
    case 4: port = 2; break;
    case 8: port = 3; break;
    default: return false; // word reads always synchronize
    }
    const uint32_t read = Arm7Position();
    const uint32_t reply = Sh()->spc_ports;
    const bool caught_up = read == Sh()->ring_write + s_n;
#if SNESDS_EARLY_ECHO_MASK
    // Taking a PORT from the ring queues it for a sample boundary. A
    // pending RUN can still invalidate a match with the previous command,
    // so a match counts only if the driver read this write and then echoed
    // it. The queue is far shorter than 255 writes: once ARM7 has taken the
    // last one, an equal number cannot belong to an older write.
    const bool taken = (int32_t)(read - s_port_at[port]) >= 0;
    if (!caught_up && (uint8_t)(reply >> (port * 8u)) == s_port_value[port]) {
        if (!taken) return false;
        const uint8_t proof = (uint8_t)(Sh()->spc_proof >> (port * 8u));
        if (!proof || proof != s_port_number[port]) return false;
        ++g_snesds_apu7_proven_reads;
    }
    if (!taken) ++g_snesds_apu7_early_reads;
#else
    if ((int32_t)(read - s_port_at[port]) < 0) return false;
#endif
    *ports = reply;
    // OBSERVE runs after queued work. Even a RUN after a retired PORT
    // could produce a different echo that the caller has never seen.
    *observe = caught_up;
    ++g_snesds_apu7_relaxed_reads;
    return true;
}
#endif

static void ReadPorts(Apu *apu, uint8_t mask)
{
    bool observe = true;
#if SNESDS_RELAXED_PORTS
    uint32_t ports;
    if (!ReadPublished(mask, &ports, &observe)) {
        ports = Sync()->spc_ports;
        s_sync_ports &= (uint8_t)~mask;
    }
    s_ports_read |= mask;
#else
    const uint32_t ports = Sync()->spc_ports;
#endif
    for (unsigned port = 0; port < 4; ++port)
        if (mask & (1u << port)) apu->outPorts[port] = (uint8_t)(ports >> (port * 8u));
    ++g_snesds_apu7_live_reads;
    if (observe) *Reserve(1) = (uint32_t)SNESDS_MSG_OBSERVE << 28 | mask;
}

static bool PortAcknowledged(uint8_t port)
{
#if SNESDS_RELAXED_PORTS
    if (port >= 4 || (int32_t)(Arm7Position() - s_port_at[port]) < 0 ||
        !(Sh()->spc_ack_mask & (1u << port))) return false;
#else
    if (!(Sync()->spc_ack_mask & (1u << port))) return false;
#endif
    ++g_snesds_apu7_live_writes_acknowledged;
    return true;
}

#if SNESDS_APU_POLL_MESSAGE
uint32_t g_snesds_apu7_poll_batches;
uint32_t g_snesds_apu7_batched_reads;

static unsigned PollUntil(Apu *apu, unsigned port, unsigned width,
                          uint16_t token, uint32_t long_polls, bool changed)
{
    uint32_t *command = Reserve(2);
    command[0] = (uint32_t)SNESDS_MSG_POLL << 28 | (changed ? 1u << 19 : 0u) | (width == 2u ? 1u << 18 : 0u) |
                 port << 16 | token;
    command[1] = long_polls;
    const SnesDsShared *sh = Sync();
    const uint32_t ports = sh->spc_ports;
    for (unsigned i = port; i < port + width; ++i) apu->outPorts[i] = ports >> (i * 8u);
#if SNESDS_RELAXED_PORTS
    const uint8_t mask = (uint8_t)(((1u << width) - 1u) << port);
    s_ports_read |= mask;
    s_sync_ports &= (uint8_t)~mask;
#endif
    ++g_snesds_apu7_poll_batches;
    g_snesds_apu7_batched_reads += sh->spc_poll_count;
    return sh->spc_poll_count;
}

#if SNESDS_APU_WAITS
#if !defined(SNESRECOMP_HAS_APU_WAIT_PORTS) || SNESRECOMP_HAS_APU_WAIT_PORTS < 2
#error SNESDS_APU_WAITS needs a runtime whose wait hook names the byte that ends the wait
#endif
uint32_t g_snesds_apu7_waits;       // waits of the main processor on a port
uint32_t g_snesds_apu7_wait_reads;  // reads that they covered

// The main processor stands in a loop that reads a port until the SPC700
// has written the byte that the loop waits for, or anything but the byte
// that it has. The SPC700 is on the ARM7, so the ARM9 hands it the reads that
// the loop would make, 32 to a message, and waits for each answer in the
// ordinary round trip of this link. The ARM7 runs to the first read that
// ends the wait and stops there. The times of the reads are the runtime's.
static unsigned WaitPorts(Apu *apu, unsigned port, unsigned width, uint16_t value, bool equal,
                          uint64_t first, uint64_t step, unsigned limit)
{
    unsigned made = 0;
    ++g_snesds_apu7_waits;
    while (made + 32u <= limit) {
        const unsigned reads = PollUntil(apu, port, width, value, sr_apu_poll_longs(first, step, made), !equal);
        uint16_t seen = apu->outPorts[port];
        if (width == 2u) seen |= (uint16_t)apu->outPorts[port + 1u] << 8;
        made += reads;
        if (reads != 32u || (seen == value) == equal) break;
    }
    g_snesds_apu7_wait_reads += made;
    return made;
}
#endif

#if SNESDS_BATCH_APU_POLLS
static unsigned PollPorts(Apu *apu, unsigned port, unsigned width, uint16_t token, uint32_t cycles)
{
    return PollUntil(apu, port, width, token, cycles, false);
}

#ifdef SNESRECOMP_HAS_APU_POLL_CHANGED
static unsigned PollChanged(Apu *apu, unsigned port, unsigned width, uint16_t token, uint32_t cycles)
{
    return PollUntil(apu, port, width, token, cycles, true);
}
#endif
#endif
#endif

#if SNESDS_CHUNK_APU_TRANSFERS
_Static_assert(SNESDS_PACKET_REQUEST_OFFSET + sizeof(SrApuPacketRequest) <= SNESDS_PACKET_REPLY_OFFSET,
               "packet request must not overlap reply");
_Static_assert(SNESDS_PACKET_REPLY_OFFSET + sizeof(SrApuPacketReply) <= SNESDS_RING_OFFSET,
               "packet reply must fit the shared header");
uint32_t g_snesds_apu7_packet_chunks, g_snesds_apu7_packet_words, g_snesds_apu7_packet_polls;

static void TransferPackets(const SrApuPacketRequest *request, SrApuPacketReply *reply)
{
    SrApuPacketRequest *shared_request = (SrApuPacketRequest *)(SNESDS_SHARED_ARM9 + SNESDS_PACKET_REQUEST_OFFSET);
    const SrApuPacketReply *shared_reply = (const SrApuPacketReply *)(SNESDS_SHARED_ARM9 + SNESDS_PACKET_REPLY_OFFSET);
    *shared_request = *request;
    DC_FlushRange(shared_request, sizeof(*shared_request));
    *Reserve(1) = (uint32_t)SNESDS_MSG_PACKETS << 28;
#if SNESDS_APU_RECEIPTS
    TraceCommand(NULL, true);
#endif
    Sync();
    PortsChanged();
    DC_InvalidateRange((void *)shared_reply, sizeof(*shared_reply));
    *reply = *shared_reply;
    ++g_snesds_apu7_packet_chunks;
    g_snesds_apu7_packet_words += reply->count;
    g_snesds_apu7_packet_polls += reply->tail_polls;
    for (unsigned i = 0; i < reply->count; ++i)
        g_snesds_apu7_packet_polls += reply->packets[i].polls;
}
#endif

#if SNESDS_APU_ORDERED
// The master-clock API uses an ordered stream from reset. Its writes
// have no sample delay, and even a repeated read must see all prior RUNs.
static void RunAt(uint32_t cycles)
{
    // The largest master-clock delta accepted by the runtime is UINT32_MAX,
    // fewer than 2^28 SPC cycles. Keep regular RUNs in their original stream.
    sr_spc_elapse(&s_snapshot, cycles);
    if (!cycles) return;
    // Only unpublished, adjacent advances can share an interval. Keep
    // observations and latches as boundaries even on a snapshot hit.
    // Use the saved command index as an upload can end with any word.
    if (s_n && s_last_run == s_n - 1u &&
        s_stage[s_last_run] >> 28 == SNESDS_MSG_RUN_AT &&
        (s_stage[s_last_run] & 0x0fffffffu) + cycles <= 8192u) {
        s_stage[s_last_run] += cycles;
        return;
    }
    *Stage(1) = (uint32_t)SNESDS_MSG_RUN_AT << 28 | cycles;
    s_last_run = s_n - 1u;
}

static int PortAt(uint8_t port, bool write, uint8_t value)
{
    if (port >= 4) return -1;
    if (write) {
        *Reserve(1) = (uint32_t)SNESDS_MSG_LATCH << 28 | (uint32_t)port << 8 | value;
        return 0;
    }
    uint32_t ports;
    if (s_snapshot.remaining) {
        ports = s_snapshot.latches;
    } else {
        const SnesDsShared *reply = Sync();
        if (reply->ordered_fault) return -1;
        ports = reply->spc_ports;
        s_snapshot = (SrSpcObservation){.latches = ports, .remaining = reply->ordered_next};
    }
    s_snapshot.seen |= 1u << port;
    ++g_snesds_apu7_live_reads;
    // All reads still observe in order. A compiler-proved retry may
    // omit duplicates only after the first observation of its port.
    *Stage(1) = (uint32_t)SNESDS_MSG_OBSERVE << 28 | (1u << port);
    return (uint8_t)(ports >> (8u * port));
}

static uint32_t StableAt(uint8_t port, uint8_t observed)
{
    return sr_spc_stable(&s_snapshot, port, observed);
}

// The regular runner installs live ports before Init. Other callers
// initialize first. Probe once both sides of the setup are available.
// OBSERVE with an empty mask is understood by both firmware versions.
static void ConnectOrdered(void)
{
    s_snapshot.remaining = 0;
    s_backend.run_at = NULL;
    s_backend.port_at = NULL;
    s_backend.stable_at = NULL;
    if (!s_on || !s_backend.read_ports || !Sh()->spc_live_ports) return;
    *Reserve(1) = (uint32_t)SNESDS_MSG_OBSERVE << 28;
    if (Sync()->arm7_ready != SNESDS_ORDERED_ABI) return;
    s_backend.run_at = RunAt;
    s_backend.port_at = PortAt;
    s_backend.stable_at = StableAt;
}
#endif

void SnesDs_Apu7SetLivePorts(void)
{
    s_backend.port_write = NULL;
    s_backend.read_ports = ReadPorts;
    s_backend.port_acknowledged = PortAcknowledged;
#if SNESDS_BATCH_APU_POLLS
    s_backend.poll_ports = PollPorts;
#ifdef SNESRECOMP_HAS_APU_POLL_CHANGED
    s_backend.poll_changed = PollChanged;
#endif
#endif
#if SNESDS_APU_WAITS
    s_backend.wait_ports = WaitPorts;
#endif
#if SNESDS_CHUNK_APU_TRANSFERS
    s_backend.transfer_packets = TransferPackets;
#endif
#if SNESDS_APU_ORDERED
    ConnectOrdered();
#endif
    g_sr_apu_backend = &s_backend;
}

void SnesDs_Apu7SetPolicy(void (*policy)(Apu *, uint8_t, uint8_t))
{
#if SNESDS_APU_ORDERED
    s_snapshot.remaining = 0;
    s_backend.stable_at = NULL;
    s_backend.run_at = NULL;
    s_backend.port_at = NULL;
#endif
    s_backend.port_write = policy;
    s_backend.read_ports = NULL;
    s_backend.port_acknowledged = NULL;
    s_backend.poll_ports = NULL;
#ifdef SNESRECOMP_HAS_APU_POLL_CHANGED
    s_backend.poll_changed = NULL;
#endif
#ifdef SNESRECOMP_HAS_APU_WAIT_PORTS
    s_backend.wait_ports = NULL;
#endif
    s_backend.transfer_packets = NULL;
    g_sr_apu_backend = policy ? &s_backend : NULL;
}
