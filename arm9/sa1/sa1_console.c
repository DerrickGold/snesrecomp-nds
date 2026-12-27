// The console around an SA-1 board: its registers, the timing of a frame, picture, sound
// processor and controller, and the two 65C816 programs under the scheduler of the runtime.
// Portable C with no DS call, so the same file runs on a PC for comparison (tools/host/sa1_host.c).
// It follows the reference replay of the compiler project byte for byte: every device event is
// placed at the same master clock, so that the digests of each frame can be compared.
//
// The reference configuration uses the portable software renderer and a local APU.
// The platform may supply either backend. The counters track their costs separately.
#include "snesds_sa1.h"
#if SNESDS_SA1_PAGED_ROM
#if !SNESDS_ROM_PAGING || !SNESRECOMP_ROM_PAGING || !SNESRECOMP_PLATFORM_HOOKS || SNESDS_ROM_SHADOW
#error SA-1 paged ROM needs the DS demand pager and platform hooks
#endif
#include "rom_shadow.h"
#include "rom_verify.h"
#endif
#include "snesrecomp/platform_hooks.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "snesrecomp/sa1_clock.h"
#include "snesrecomp/sa1_wait.h"
#include "snesrecomp/sa1_window.h"
#include "apu.h"
#include "ppu.h"
#include "snes.h"
#include "input.h"
#include "snesrecomp/runner/input.h"

#if SNESDS_SA1_LANES
// The driver of compiled programs is a test header of the compiler project. It defines lane[2].
#if SNESDS_SA1_STACK_SLOTS
#define L_POOL_SLOTS SNESDS_SA1_STACK_SLOTS
#endif
#include "lane.h"
#endif

#if !SNESDS_SA1_PLAY && defined(SNESDS_SA1_NOW)
uint32_t SNESDS_SA1_NOW(void);
#define TICKS() SNESDS_SA1_NOW()
#else
#define TICKS() 0u
#endif
#if SNESDS_SA1_PLAY
#define ADD_TICKS(kind, start) ((void)(start))
#else
uint32_t g_snesds_sa1_ticks[SNESDS_SA1_T_COUNT];
#define ADD_TICKS(kind, start) (g_snesds_sa1_ticks[kind] += TICKS() - (start))
#endif

// Placement is the platform's: SNESDS_SA1_RAM names the section of the memories of the board.
#ifndef SNESDS_SA1_RAM
#define SNESDS_SA1_RAM
#endif
enum { kWork = 131072, kInternal = 2048, kBattery = 262144 };
static uint8_t SNESDS_SA1_RAM s_work[kWork];
static uint8_t SNESDS_SA1_RAM s_internal[kInternal];
static uint8_t SNESDS_SA1_RAM s_battery[kBattery];
#if !SNESDS_SA1_PLAY
static uint32_t s_picture[224][256];
#endif

static const SnesDsSA1Game *s_game;
static SnesDsSA1Options s_options;
static SrSA1Bus s_bus;
static SrSA1Clock s_clock;
static SrSA1System s_system;
static SrSA1Waits s_waits;
static SrSA1Window s_window;
static Sr816Program s_program[2];
static bool s_window_on, s_lanes_on;
static uint64_t s_window_cycles;
#if SNESDS_SA1_LANES
static SrSA1Runner s_runner[2];
#if SNESDS_SA1_STACK_SLOTS
static LanePool s_pool;
#endif
#endif

static Ppu *s_ppu;
#if SNESDS_SA1_VIDEO_HOOK
extern Snes *g_snes;
#endif
static Apu *s_apu;
static ApuMasterClock s_master;
static Snes s_pad;

#if SNESDS_SA1_PLAY
// Extract from the ARM object before the linker discards unused sections.
// The emulator combines these offsets with the linked symbols of this build.
__attribute__((used, section(".rodata.sa1_layout")))
static const uint32_t sa1_layout[] = {
    sizeof(Snes), offsetof(Snes, input1_currentState),
    sizeof(Lane), offsetof(Lane, clock.blocks), offsetof(Lane, clock.replies),
    sizeof(SrSA1Waits), offsetof(SrSA1Waits, loop[0].instructions), offsetof(SrSA1Waits, loop[1].instructions),
};
#endif
static unsigned s_frame;
static uint64_t s_events;
static SnesDsSA1Counters s_stop;

// ---- The sound processor. ----

// Both local and remote execution use the same master clock and access order.
static bool sound_advance(uint64_t now) { return apu_advanceMaster(s_apu, &s_master, now); }
static bool sound_port(uint64_t now, uint16_t address, bool write, uint8_t *value) {
    return apu_portAt(s_apu, &s_master, now, address, write, value);
}

// ---- Time of a frame, in master clocks from power-on. ----

// Every second field has a line that is four clocks short.
static uint64_t line_start(uint64_t n) {
    const uint64_t field = n / 262;
    return n * 1364 - 4ull * (field / 2 + ((field & 1) && n % 262 > 240));
}
// Refresh keeps an eight clock phase and stays closest to clock 536 of its line.
static uint64_t refresh_at(uint64_t n) {
    const uint64_t t = line_start(n) + 534;
    return t + (2 - t % 8 + 8) % 8;
}
#ifdef SR_SA1_WINDOW_ENTRIES // a runtime with the clock per block
// For a scheduler that refreshes by itself (SrSA1System.refresh): the same clocks.
// The scheduler asks for the same few lines again and again, and the clock of a line takes
// 64-bit divisions: remember the last ones.
static uint64 refresh_clock(void *context, uint64 n) {
    static struct { uint64_t line, at; } known[8]; // line + 1, so that zero is empty
    const unsigned i = (unsigned)n & 7;
    (void)context;
    if (known[i].line != n + 1) known[i].line = n + 1, known[i].at = refresh_at(n);
    return known[i].at;
}
static const SrSA1Refresh k_refresh = {refresh_clock, NULL, 40};
#define REFRESHED (s_system.refresh != NULL)
#else
#define REFRESHED false
#endif
// The line that the clock is in, and its first clock. The scheduler only moves forward.
static uint64_t s_line, s_line_first, s_line_next;
static void line_of(uint64_t now) {
    while (s_line_next <= now) {
        ++s_line;
        s_line_first = s_line_next;
        s_line_next = line_start(s_line + 1);
    }
}

// ---- Multiplier and divider of the console: one step for each of its cycles. ----

typedef struct {
    uint16_t dividend, quotient, product;
    uint8_t factor, multiply, divide;
    uint32_t shift;
} ConsoleMath;
static ConsoleMath s_math;
static void math_advance(ConsoleMath *m, unsigned ticks) {
    while (ticks-- && (m->multiply || m->divide)) {
        if (m->multiply) {
            if (m->quotient & 1) m->product += m->shift;
            m->quotient >>= 1;
            m->shift <<= 1;
            --m->multiply;
        } else {
            m->quotient <<= 1;
            m->shift >>= 1;
            if (m->product >= m->shift) {
                m->product -= m->shift;
                m->quotient |= 1;
            }
            --m->divide;
        }
    }
}
static void math_write(ConsoleMath *m, unsigned port, uint8_t v) {
    switch (port) {
    case 0x4202: m->factor = v; break;
    case 0x4203:
        m->product = 0;
        if (!m->multiply && !m->divide) {
            m->quotient = (uint16_t)((v << 8) | m->factor);
            m->shift = v;
            m->multiply = 8;
        }
        break;
    case 0x4204: m->dividend = (uint16_t)((m->dividend & 0xff00) | v); break;
    case 0x4205: m->dividend = (uint16_t)((v << 8) | (m->dividend & 255)); break;
    default:
        m->product = m->dividend;
        if (!m->multiply && !m->divide) {
            m->shift = (uint32_t)v << 16;
            m->divide = 16;
        }
        break;
    }
}
static uint8_t math_read(const ConsoleMath *m, unsigned port) {
    return (uint8_t)((port < 0x4216 ? m->quotient : m->product) >> (8 * (port & 1)));
}
// With a window the scheduler counts the cycles of the console.
static void math_catch_up(unsigned behind) {
    if (s_window_on) {
        math_advance(&s_math, (unsigned)(s_window.cycles - s_window_cycles));
        s_window_cycles = s_window.cycles + behind;
    }
}

// Without a window an observer counts them: one for the byte, and the internal ones behind it.
static void count_console(const Sr816Event *e, bool dma) {
    if (s_window_on || dma || e->owner) return;
#if SNESDS_SA1_LANES
    unsigned steps = 1 + (s_lanes_on ? lane[0].idle : sr816_idle_ticks(&s_clock.cpu[0]));
#else
    unsigned steps = 1 + sr816_idle_ticks(&s_clock.cpu[0]);
#endif
    if (e->access == SR816_WRITE && (e->address & 65535) >= 0x4202 && (e->address & 65535) <= 0x4206 &&
        sr_sa1_resolve(&s_bus.map, 0, e->address).kind == SR_SA1_CONSOLE)
        --steps;
    math_advance(&s_math, steps);
}
static void observe_light(void *context, uint64 at, const Sr816Event *e, bool dma) {
    (void)context, (void)at;
    count_console(e, dma);
}
// The same digest of all accesses as the reference replay prints at its end.
static void observe_all(void *context, uint64 at, const Sr816Event *e, bool dma) {
    (void)context;
    const uint64_t packed = e->address | ((uint64_t)e->pc << 24) | ((uint64_t)e->mode << 48) | ((uint64_t)e->owner << 51) |
                            ((uint64_t)dma << 52) | ((uint64_t)e->access << 53) | ((uint64_t)e->value << 56);
    s_events = (s_events ^ at ^ packed) * 1099511628211ULL;
    count_console(e, dma);
}

// ---- Devices. ----

static uint8_t s_nmitimen, s_io_port = 255;
static bool s_nmi_flag, s_in_blank;
static unsigned s_vtime = 511, s_port_address;

static uint8_t *memory_of(SrSA1Byte p) {
    switch (p.kind) {
    case SR_SA1_WRAM: return s_work + p.offset;
    case SR_SA1_IRAM: return s_internal + p.offset;
    case SR_SA1_BWRAM: return s_battery + p.offset;
    }
    return NULL;
}
// The mapper already resolved this byte, including bank selection and
// mirroring. A compiled peek needs a value even on a cold page. It may fill
// the host cache but cannot issue a guest transfer or retain a slot pointer.
static uint8_t rom_byte(uint32_t offset) {
#if SNESDS_SA1_PAGED_ROM
    return sr_platform_rom_read8(offset);
#else
    return s_game->rom[offset];
#endif
}
static uint8 peek(void *context, SrSA1Byte p) {
    if (p.kind == SR_SA1_ROM) return rom_byte(p.offset);
    const uint8_t *at = memory_of(p);
    (void)context;
    return at ? *at : 0;
}

#if defined(SNESRECOMP_HAS_SA1_PPU_SPAN) && defined(SNESRECOMP_PLATFORM_HOOKS)
// The window proves a single physical interval. Only resident storage
// can be borrowed for the duration of the PPU operation.
static bool ppu_span(void *context, SrSA1Byte p, uint8_t port, bool pair,
                     uint32_t bytes, uint32_t step, uint8_t *last) {
    (void)context;
    if (!g_sr_dma_fast) return false;
    const uint8_t *src = memory_of(p);
#if !SNESDS_SA1_PAGED_ROM
    if (p.kind == SR_SA1_ROM) src = s_game->rom + p.offset;
#endif
    if (!src) return false;
    const uint32_t start = TICKS();
    if (!ppu_tryDmaSpan(s_ppu, port, pair, src, bytes, step)) return false;
    ADD_TICKS(SNESDS_SA1_T_PICTURE, start);
    *last = src[(bytes - 1u) * step];
    return true;
}
#endif

static bool plain(SrSA1Byte p, Sr816Event *e) {
    const bool write = e->access == SR816_WRITE;
    if (p.kind == SR_SA1_ROM) {
        if (write) return true;
        if (!p.readable) return false;
        e->value = rom_byte(p.offset);
        return true;
    }
    uint8_t *at = memory_of(p);
    if (!at) {
        if (p.kind == SR_SA1_CONSOLE) return write;
        if (p.kind == SR_SA1_REGISTER) {
            if (write) return p.writable;
            if (p.readable && (p.offset == 0x2300 || p.offset == 0x2301)) {
                e->value = 0;
                return true;
            }
        }
        return false;
    }
    if (write) {
        if (p.writable) *at = e->value;
        return true;
    }
    if (!p.readable) return false;
    e->value = *at;
    return true;
}

#ifdef SNESRECOMP_HAS_SA1_STABLE_READ
#include "snesrecomp/game/hvbjoy.h"
static SrHvbjoy beam_line(void) {
    return (SrHvbjoy){s_line_first, s_line_next, (uint32_t)(s_line % 262), s_in_blank, (s_nmitimen & 1) != 0};
}

static uint64_t stable_read(void *context, SrSA1Byte p, uint64_t at, uint8_t before, uint8_t value) {
    (void)context;
    if (p.kind != SR_SA1_CONSOLE || p.offset != 0x4212) return 0;
    return sr_hvbjoy_until(beam_line(), at, before, value);
}
#endif

static bool device(void *context, SrSA1Byte p, Sr816Event *e) {
    (void)context;
    if (p.kind != SR_SA1_CONSOLE) return plain(p, e);
    const bool write = e->access == SR816_WRITE, read = e->access == SR816_READ;
    const unsigned port = p.offset;
    if (port >= 0x2100 && port < 0x2140) {
        if (write && port <= 0x2133) {
            if (port == 0x2133 && (e->value & 1)) return false; // interlace would change the line count
            const uint32_t t = TICKS();
            ppu_write(s_ppu, (uint8_t)port, e->value);
            ADD_TICKS(SNESDS_SA1_T_PICTURE, t);
            return true;
        }
        if (!read || port < 0x2134 || port == 0x2137) return false;
        e->value = ppu_read(s_ppu, (uint8_t)port);
        return true;
    }
    if (port >= 0x2140 && port < 0x2180) {
        if (e->owner || e->access == SR816_FETCH) return false;
        const uint32_t t = TICKS();
        const bool ok = sound_port(s_clock.now, (uint16_t)port, write, &e->value);
        ADD_TICKS(SNESDS_SA1_T_SOUND, t);
        return ok;
    }
    if (write) switch (port) {
    case 0x2180:
        // As the reference does it. The scheduler ends every wait at a write to a port.
        s_work[s_port_address] = e->value;
        s_port_address = (s_port_address + 1) & 0x1ffff;
        return true;
    case 0x2181: s_port_address = (s_port_address & 0x1ff00) | e->value; return true;
    case 0x2182: s_port_address = (s_port_address & 0x100ff) | (unsigned)(e->value << 8); return true;
    case 0x2183: s_port_address = (s_port_address & 65535) | (unsigned)((e->value & 1) << 16); return true;
    case 0x4016: snes_input_latch(&s_pad, e->value & 1); return true;
    case 0x4200:
        if ((e->value & 128) && !(s_nmitimen & 128) && s_nmi_flag) s_clock.nmi = true;
        if (e->value & 0x10) return false; // no horizontal timer yet
        s_nmitimen = e->value;
        if (!(s_nmitimen & 0x20)) s_bus.console_irq = false;
        return true;
    case 0x4201: s_io_port = e->value; return true;
    case 0x4202: case 0x4203: case 0x4204: case 0x4205: case 0x4206:
        if (e->owner || s_clock.dma_mask) return false;
        math_catch_up(1);
        math_advance(&s_math, 1);
        math_write(&s_math, port, e->value);
        return true;
    case 0x4209: s_vtime = (s_vtime & 256) | e->value; return true;
    case 0x420a: s_vtime = (s_vtime & 255) | (unsigned)((e->value & 1) << 8); return true;
    default: return true;
    }
    if (!read) return false;
    switch (port) {
    case 0x4016: case 0x4017: e->value = snes_input_read(&s_pad, port & 1); return true;
    case 0x4210:
        e->value = (uint8_t)((s_nmi_flag ? 128 : 0) | (s_bus.last_byte[0] & 0x70) | 2);
        s_nmi_flag = false;
        return true;
    case 0x4211:
        e->value = (uint8_t)((s_bus.last_byte[0] & 127) | (s_bus.console_irq ? 128 : 0));
        s_bus.console_irq = false;
        return true;
    case 0x4212: {
        line_of(s_clock.now);
#ifdef SNESRECOMP_HAS_SA1_STABLE_READ
        e->value = sr_hvbjoy_read(beam_line(), s_clock.now, s_bus.last_byte[0]);
#else
        const uint64_t in_line = s_clock.now - s_line_first, position = (s_line % 262) * 1364 + in_line;
        e->value = (uint8_t)((s_in_blank ? 128 : 0) | (position % 1364 >= 1024 ? 64 : 0) | (s_bus.last_byte[0] & 0x3e) |
                             ((s_nmitimen & 1) && s_in_blank && position < 225 * 1364 + 4224));
#endif
        return true;
    }
    case 0x4213: e->value = s_io_port; return true;
    case 0x4214: case 0x4215: case 0x4216: case 0x4217:
        if (e->owner || s_clock.dma_mask) return false;
        math_catch_up(0);
        e->value = math_read(&s_math, port);
        return true;
    case 0x4218: case 0x4219: case 0x421a: case 0x421b:
        e->value = (uint8_t)(snes_input_auto_result(&s_pad, (port - 0x4218) / 2) >> (8 * (port & 1)));
        return true;
    case 0x421c: case 0x421d: case 0x421e: case 0x421f: e->value = 0; return true;
    }
    return false;
}

// ---- A frame. ----

static uint64_t s_refresh, s_blank_edge, s_blank_line, s_compare, s_compare_line, s_scan, s_scan_line;
static uint64_t s_setup, s_setup_field, s_transfer, s_transfer_line, s_refresh_line;

static bool stop(unsigned code) {
    sr_sa1_settle(&s_clock, &s_system);
    const Sr816State *fault = s_clock.cpu + s_clock.fault_owner;
    s_stop.stop = code, s_stop.fault_owner = s_clock.fault_owner, s_stop.fault_pc = fault->pc;
    s_stop.fault_status = (uint32_t)fault->status, s_stop.fault_address = fault->last.address;
    return false;
}

#if SNESDS_SA1_PAGED_ROM
// Own the stream from entry. Hand it to the pager only after checking
// the exact image. The pager consumes it on both success and failure.
static bool start_rom(const SnesDsSA1Game *game) {
    FILE *file = game->rom_file;
    if (!file) return false;
    const uint32_t size = game->rom_bytes;
    if (game->rom || size < 0x100000 || size > 0x800000 || (size & (size - 1u)) ||
        fseek(file, 0, SEEK_END) ||
        ftell(file) != (long)size ||
        fseek(file, 0, SEEK_SET) || !VerifyRom(file, game->rom_sha256, NULL)) {
        fclose(file);
        return false;
    }
    SrRomInfo info;
    return SnesDs_RomPagedInit(file, &info);
}
#endif

bool SnesDs_SA1Start(const SnesDsSA1Game *game, const SnesDsSA1Options *options) {
#if SNESDS_SA1_PAGED_ROM
    if (!game || !start_rom(game)) return stop(108);
#endif
    if (!game || !options || !game->program[0] || !game->program[1]) return stop(100);
#if SNESDS_SA1_LANES
    // The static ARM build also requires two independently linked CPU states.
    if (options->mode & SNESDS_SA1_COMPILED) {
        const GuestApi *a = game->compiled[0], *b = game->compiled[1];
        if (!a || !b || !a->cpu || !b->cpu || !a->bus || !b->bus ||
            a->cpu == b->cpu || a->bus == b->bus) return stop(106);
    }
#endif
    s_game = game, s_options = *options;
    if (!s_options.slice) s_options.slice = 1000000;
#if SNESDS_SA1_PAGED_ROM
    if (game->bw_bytes > kBattery) return stop(100);
#else
    if (!game->rom || game->bw_bytes > kBattery) return stop(100);
#endif
    s_ppu = ppu_init();
    if (!s_ppu) return stop(101);
    ppu_reset(s_ppu);
#if SNESDS_SA1_VIDEO_HOOK
    // The platform draws each line from the registers and memory of the PPU (the scanout hook of
    // the runtime). Its renderer finds the PPU through the global of the single-processor runtime.
    g_snes = &s_pad;
    s_pad.ppu = s_ppu;
#else
    if (!PpuBeginDrawingSized(s_ppu, (uint8_t *)s_picture, sizeof s_picture[0], 224, 0)) return stop(102);
#endif
    ppu_runLine(s_ppu, 0);
    s_line_next = line_start(1);
    s_compare_line = 1, s_compare = line_start(1) + 10;
    s_scan_line = 1, s_scan = line_start(1) + 1024;
    s_setup_field = 1, s_setup = line_start(262) + 20, s_transfer_line = 0, s_transfer = 1106;
#if SNESDS_SA1_SOUND_BACKEND
    if (!g_sr_apu_backend || !g_sr_apu_backend->run_at || !g_sr_apu_backend->port_at ||
        !g_sr_apu_backend->stable_at) return stop(103);
#endif
    s_apu = apu_init();
    if (!s_apu) return stop(103);
    apu_reset(s_apu);
    if (!sr_sa1_start_bus(&s_bus, game->rom_bytes, game->bw_bytes)) return stop(104);
    snes_input_reset(&s_pad);
    snes_input_submit(&s_pad, 0, SR_INPUT_DEVICE_GAMEPAD, 0, 0, 0);
    s_math = (ConsoleMath){.dividend = 65535, .quotient = 0x101, .product = 0xfe01, .factor = 255};
    memset(s_work, 0x55, sizeof s_work);
    memset(s_battery, 0x60, sizeof s_battery);
    s_bus.access = device;
    for (unsigned n = 0; n < 2; ++n) {
        s_program[n] = *game->program[n];
        s_program[n].decode_missing_rom = !(s_options.mode & SNESDS_SA1_STRICT);
    }
    s_system = (SrSA1System){&s_bus, {s_program, s_program + 1}, NULL, observe_all};
    const CpuState initial = {.P = 0x34, .emulation = 1, .S = 0x1ff};
    if (!sr_sa1_clock_start(&s_clock, &initial, game->reset)) return stop(105);
    if (s_options.mode & SNESDS_SA1_PARK) {
        s_waits.keep = (s_options.mode & SNESDS_SA1_KEEP) != 0;
        s_bus.waits = &s_waits;
    }
    if (s_options.mode & SNESDS_SA1_WINDOW) {
        s_window_on = true;
        s_system.window = &s_window;
        // plain() backs all mapped memory. With a window the digest uses
        // only the event and clock. Device callbacks remain fallible.
        sr_sa1_window_bind(&s_window, &s_bus, observe_all);
#ifdef SNESRECOMP_HAS_SA1_STABLE_READ
        s_window.stable_read = stable_read;
#endif
#if defined(SNESRECOMP_HAS_SA1_PPU_SPAN) && defined(SNESRECOMP_PLATFORM_HOOKS)
        s_window.ppu_span = ppu_span;
#endif
    }
    if (!(s_options.mode & SNESDS_SA1_OBSERVE)) s_system.observe = s_window_on ? NULL : observe_light;
    if (s_options.mode & SNESDS_SA1_COMPILED) {
#if SNESDS_SA1_LANES
        uint8_t *const low[2] = {s_work, s_internal};
#if SNESDS_SA1_STACK_SLOTS
        FollowStacks *stacks = l_stack_owner(&s_pool);
        if (!f_stacks_init(stacks, SNESDS_SA1_STACK_SLOTS)) return stop(106);
#ifdef SNESDS_SA1_STACK_MARK
        memset(stacks->storage, SNESDS_SA1_STACK_MARK, stacks->count * (size_t)F_STACK);
#endif
#endif
        for (unsigned n = 0; n < 2; ++n) {
            if (!game->compiled[n]) return stop(106);
#if SNESDS_SA1_STACK_SLOTS
            if (!l_bind_stacks(lane + n, s_runner + n, game->compiled[n], n, &s_bus, s_clock.cpu + n,
                               low[n], peek, s_program + n, &s_pool)) return stop(106);
#else
            if (!l_bind(lane + n, s_runner + n, game->compiled[n], n, &s_bus, s_clock.cpu + n, low[n], peek, s_program + n))
                return stop(106);
#ifdef SNESDS_SA1_STACK_MARK
            for (int i = 0; i < F_LEVELS; ++i) memset(lane[n].f.levels[i].stack, SNESDS_SA1_STACK_MARK, F_STACK);
#endif
#endif
            s_system.runner[n] = s_runner + n;
        }
        s_waits.parked = l_parked, s_waits.context = lane;
        s_lanes_on = true;
#if defined(SNESRECOMP_HAS_APU_STABLE_AT) && defined(SR_SA1_WINDOW_ENTRIES) && SNESDS_SA1_SOUND_BACKEND
        static ApuPortClock sound;
        sound = (ApuPortClock){s_apu, &s_master};
        lane[0].clock.sound = &sound;
        lane[0].clock.stable = apu_waitPort;
#endif
#ifdef SR_SA1_WINDOW_ENTRIES
        // Then no call returns for a refresh, and a block of a program is not cut there.
        if (s_options.mode & SNESDS_SA1_REFRESH) s_system.refresh = &k_refresh;
#endif
#else
        return stop(106);
#endif
    }
    s_clock.now = 198; // the first opcode behind the two reads of the reset vector
    if (!sr_sa1_hdma_edge(&s_clock, true)) return stop(107);
    s_refresh = refresh_at(0), s_blank_line = 225, s_blank_edge = line_start(225);
    return true;
}

#ifdef SNESRECOMP_HAS_SA1_WAIT_GRANT
// An ordinary CPU may enable IRQ or change VTIME at any moment. Only
// offer a later bound to the scheduler if the CPUs stay in their proved
// waits. Setup, blanking, scanout and the caller's slice always win.
static uint64_t wait_limit(uint64_t first, uint64_t hard) {
    if (first >= hard || !s_waits.loop[0].parked || !s_waits.loop[1].parked)
        return first;
    if (s_transfer < hard && (s_clock.hd_active || s_clock.hd_phase || !s_clock.hd_clocked))
        hard = s_transfer;
    if (s_compare < hard && (s_nmitimen & 0x20) && s_compare_line % 262 == s_vtime)
        hard = s_compare;
    // Cross at most one occurrence of each event, even on the short
    // line. Keep the next occurrence itself as a possible hard edge.
    // A slice restarts at each return. Do not invent a sound advance
    // at a synthetic deadline that would have moved after the first.
    if (hard == s_clock.now + s_options.slice) return first;
    if (hard == first || hard - first > 1364 - 4 || s_master.master != s_clock.now ||
        !apu_canAdvanceThrough(s_apu, &s_master, hard))
        return first;
    return hard;
}
#endif

bool SnesDs_SA1Frame(void) {
    if (s_stop.stop) return false;
    for (;;) {
        uint64_t limit = s_clock.now + s_options.slice;
        if (!REFRESHED && limit > s_refresh) limit = s_refresh;
        if (limit > s_blank_edge) limit = s_blank_edge;
        if (limit > s_setup) limit = s_setup;
        if (limit > s_scan) limit = s_scan;
#ifdef SNESRECOMP_HAS_SA1_WAIT_GRANT
        const uint64_t hard = limit;
#endif
        if (limit > s_transfer) limit = s_transfer;
        if (limit > s_compare) limit = s_compare;
#ifdef SNESRECOMP_HAS_SA1_WAIT_GRANT
        const SrSA1Stop result = sr_sa1_until_wait(&s_clock, &s_system, limit, wait_limit(limit, hard));
#else
        const SrSA1Stop result = sr_sa1_until(&s_clock, &s_system, limit);
#endif
        uint32_t t;
        bool frame = false;
        // Preserve each ordered sound advance, even for an inactive
        // transfer or a comparison which cannot assert an interrupt.
        for (;;) {
            t = TICKS();
            if (!sound_advance(limit < s_clock.now ? limit : s_clock.now)) return stop(110);
            ADD_TICKS(SNESDS_SA1_T_SOUND, t);
            if (result != SR_SA1_LIMIT) return stop(1 + (unsigned)result);
            if (limit == s_setup || limit == s_transfer) {
                const bool setup = limit == s_setup;
                if (!sr_sa1_hdma_edge(&s_clock, setup)) return stop(111);
                if (setup) s_setup = line_start(++s_setup_field * 262) + 20;
                else {
                    s_transfer_line += s_transfer_line % 262 == 224 ? 38 : 1;
                    s_transfer = line_start(s_transfer_line) + 1106;
                }
            }
            if (limit == s_compare) {
                if ((s_nmitimen & 0x20) && s_compare_line % 262 == s_vtime) s_bus.console_irq = true;
                s_compare = line_start(++s_compare_line) + 10;
            }
            if (limit >= s_clock.now) break;
            limit = s_clock.now;
            if (limit > s_transfer) limit = s_transfer;
            if (limit > s_compare) limit = s_compare;
        }
        if (limit == s_scan) {
            const unsigned y = (unsigned)(s_scan_line % 262);
            t = TICKS();
            ppu_runLine(s_ppu, (int)y);
            ADD_TICKS(SNESDS_SA1_T_PICTURE, t);
            s_scan_line += y == 224 ? 39 : 1;
            s_scan = line_start(s_scan_line) + 1024;
        }
        if (limit == s_blank_edge) {
            t = TICKS();
            if (!s_in_blank) {
                frame = true;
                ++s_frame;
                s_pad.input1_currentState = (uint16_t)(s_game->pad ? s_game->pad(s_frame + 1, s_options.route) : 0);
                ppu_handleVblank(s_ppu);
            } else
                ppu_runLine(s_ppu, 0);
            ADD_TICKS(SNESDS_SA1_T_PICTURE, t);
            s_in_blank = !s_in_blank;
            s_nmi_flag = s_in_blank;
            if (s_in_blank && (s_nmitimen & 1)) snes_input_auto_read(&s_pad);
            if (s_in_blank && (s_nmitimen & 128) && !sr_sa1_host_event(&s_clock, true, 0)) return stop(112);
            s_blank_line += s_in_blank ? 37 : 225;
            s_blank_edge = line_start(s_blank_line);
        }
        if (!REFRESHED && limit == s_refresh) {
            if (!sr_sa1_host_event(&s_clock, false, 40)) return stop(113);
            s_refresh = refresh_at(++s_refresh_line);
        }
        if (frame) return true;
    }
}

unsigned SnesDs_SA1Frames(void) { return s_frame; }
#if !SNESDS_SA1_PLAY
const uint32_t *SnesDs_SA1Picture(void) { return &s_picture[0][0]; }
#endif
const uint8_t *SnesDs_SA1WorkRam(void) { return s_work; }
#if !SNESDS_SA1_PLAY

static uint64_t fold(uint64_t h, const uint8_t *p, size_t n) {
    for (size_t i = 0; i + 8 <= n; i += 8) {
        uint64_t v;
        memcpy(&v, p + i, 8);
        h = (h ^ v) * 1099511628211ull;
        h ^= h >> 29;
    }
    return h;
}

void SnesDs_SA1Digest(SnesDsSA1Digest *d) {
    sr_sa1_settle(&s_clock, &s_system);
    d->frame = s_frame;
    d->iram = fold(7, s_internal, kInternal);
    d->bwram = fold(7, s_battery, s_game->bw_bytes);
    d->wram = fold(7, s_work, kWork);
    d->clock = s_clock.now;
    for (unsigned n = 0; n < 2; ++n) {
        d->instructions[n] = s_clock.instructions[n];
        d->transferred[n] = s_clock.transferred[n];
        d->pc[n] = s_clock.cpu[n].pc;
    }
    d->conflicts = s_clock.conflicts, d->dma_bytes = s_clock.dma_bytes, d->hd_bytes = s_clock.hd_bytes;
    uint32_t lit = 0, digest = 2166136261u;
    for (unsigned y = 0; y < 224; ++y)
        for (unsigned x = 0; x < 256; ++x) {
            const uint32_t colour = s_picture[y][x] & 0xffffff;
            lit += colour != 0;
            digest = (digest ^ colour) * 16777619u;
        }
    d->picture = digest, d->lit = lit;
}
#endif

void SnesDs_SA1Count(SnesDsSA1Counters *c) {
    sr_sa1_settle(&s_clock, &s_system);
    const SnesDsSA1Counters kept = s_stop;
    memset(c, 0, sizeof *c);
    c->stop = kept.stop, c->fault_owner = kept.fault_owner, c->fault_pc = kept.fault_pc;
    c->fault_status = kept.fault_status, c->fault_address = kept.fault_address;
    c->events = s_events;
    for (unsigned n = 0; n < 2; ++n) {
        c->skipped_instructions[n] = s_waits.loop[n].instructions;
        c->skipped_bytes[n] = s_waits.loop[n].bytes;
        c->parks[n] = s_waits.loop[n].parks;
#if SNESDS_SA1_LANES
        if (s_lanes_on) {
            c->compiled[n] = lane[n].compiled, c->alone[n] = lane[n].alone;
            c->templates[n] = lane[n].built, c->starts[n] = lane[n].f.starts;
#ifdef SR_SA1_WINDOW_ENTRIES
            c->blocks[n] = lane[n].clock.blocks, c->variants[n] = lane[n].clock.built, c->refused[n] = lane[n].clock.refused;
#endif
            // Stacks are filled with a mark when they are made (SNESDS_SA1_STACK_MARK).
#ifdef SNESDS_SA1_STACK_MARK
#if SNESDS_SA1_STACK_SLOTS
            // A slot can change owners. Report one shared high-water mark,
            // including stacks with no current occupant.
            if (n) {
                c->stack_used[1] = c->stack_used[0];
                continue;
            }
            const FollowStacks *stacks = l_stack_owner(&s_pool);
            for (unsigned i = 0; i < stacks->count; ++i) {
                const uint8_t *stack = stacks->storage + i * (size_t)F_STACK;
#else
            for (int i = 0; i < F_LEVELS; ++i) {
                const uint8_t *stack = lane[n].f.levels[i].stack;
#endif
                uint32_t free_bytes = 0;
                while (free_bytes < F_STACK && stack[free_bytes] == SNESDS_SA1_STACK_MARK) ++free_bytes;
                if (F_STACK - free_bytes > c->stack_used[n]) c->stack_used[n] = F_STACK - free_bytes;
            }
#endif
        }
#endif
    }
    c->windows = s_window.windows, c->bursts = s_window.bursts, c->burst_bytes = s_window.burst_bytes;
    c->burst_instructions = s_window.burst_instructions, c->jumps = s_waits.jumps;
}
