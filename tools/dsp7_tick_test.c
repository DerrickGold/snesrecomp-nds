/* Host regression for hardware channels during a slow SPC transfer.
 * cc -std=c11 -Iinclude -Itools/host -Wno-pointer-to-int-cast -Wno-attributes \
 *    -DSNESDS_DSP_MIX_GUARD=1 tools/dsp7_tick_test.c -o build/dsp7-tick
 * Repeat with SNESDS_DSP_MIX_GUARD=0 for the saved master gain path. */
#include <assert.h>
#include <stdio.h>
#define SNESDS_STOCK_RAM 0
#define SNESDS_HW_TRACE 1
#ifndef SNESDS_DSP_MIX_GUARD
#define SNESDS_DSP_MIX_GUARD 0
#endif
#include <nds.h>
#include "../arm7/spc7.h"
#undef ARM7_COLD
#define ARM7_COLD

static union {
    SnesDsShared header;
    uint32_t words[(SNESDS_ARM7_PRIVATE_OFFSET + SNESDS_ARM7_PRIVATE_SIZE) / 4];
} shared;
#undef SNESDS_SHARED_ARM7
#define SNESDS_SHARED_ARM7 ((uintptr_t)&shared)

// Run the real IRQ code with register storage and an explicit producer clock.
static uint32_t now, channels[16], unused[16], master, REG_IME;
static uint32_t REG_SNDCAP0CNT, REG_SNDCAP1CNT, REG_SNDCAP0DAD, REG_SNDCAP1DAD;
static uint32_t REG_SNDCAP0LEN, REG_SNDCAP1LEN;
#define REG_MASTER_VOLUME master
#define SOUNDCNT_ENABLE 0x8000u
#define REG_SOUNDCNT (SOUNDCNT_ENABLE | master)
#define SCHANNEL_ENABLE (1u << 31)
#define SCHANNEL_CR(i) channels[i]
#define SCHANNEL_VOL(i) (*(uint8_t *)&channels[i])
#define SCHANNEL_PAN(i) unused[i]
#define SCHANNEL_TIMER(i) unused[i]
#define SCHANNEL_SOURCE(i) unused[i]
#define SCHANNEL_LENGTH(i) unused[i]
#define SCHANNEL_REPEAT_POINT(i) unused[i]
#define SOUNDXCNT_VOL_MUL(v) (v)
#define SOUNDXCNT_PAN(v) ((v) << 16)
#define SOUNDXCNT_FORMAT_PSG 0
#define SOUNDXCNT_FORMAT_16BIT 0
#define SOUNDXCNT_ONE_SHOT 0
#define SOUNDXCNT_REPEAT (1u << 27)
#define SNDCAPCNT_START_BUSY 1
#define SNDCAPCNT_REPEAT 2
#define SNDCAPCNT_FORMAT_16BIT 4
#include "../arm7/dsp7.c"

uint32_t Spc7_Now(void) { return now; }
uint8_t Spc7_DspReg(uint8_t reg) { return s_reg[reg]; }
const uint8_t *Spc7_Ram(void) { static uint8_t ram[65536]; return ram; }

int main(void)
{
    shared.header.magic = SNESDS_SHARED_MAGIC;
    Dsp7_Reset();
    master = 127;
    s_playing = true;
    s_play = UINT32_MAX - 500; // Advance across a wrap.
    now = s_play + LATENCY / 4u;
    s_reg[0x6c] = 0;
    s_voice[0].mode = 3;
    s_voice[0].env = 1024;
    SCHANNEL_CR(0) = SCHANNEL_ENABLE | SOUNDXCNT_REPEAT | 42;

    // A short grant can carry a key-off. It must still reach the DSP.
    Dsp7_Write(0x5c, 1, s_play + 22);
    for (unsigned i = 1; i <= 128; ++i) {
        now += 22;
        Dsp7_Tick();
        assert(s_starved && master == 0 && shared.header.dsp_underruns == 1);
        assert(s_play == now - LATENCY / 4u);
        assert(s_ev_head == 1 && s_voice[0].mode == 4);
        assert(s_voice[0].env == 1024 - 256 * (int)(i * 22 / TICK));
    }
    uint32_t paused = s_play;
    Dsp7_Tick();
    assert(s_play == paused && master == 0);
#if SNESDS_DSP_MIX_GUARD
    shared.header.volume_cut = 63;
    Dsp7_CheckMixer();
    assert(master == 0);
#endif
    now += TICK;
    Dsp7_Tick();
    assert(!s_starved && s_play == paused + TICK);
    assert(master == (SNESDS_DSP_MIX_GUARD ? 64 : 127));

    // A port that was already muted must stay muted through recovery.
#if SNESDS_DSP_MIX_GUARD
    shared.header.volume_cut = 127;
    Dsp7_CheckMixer();
#else
    master = 0;
#endif
    now += TICK - 1;
    Dsp7_Tick();
    assert(s_starved && master == 0);
    now += 2 * TICK;
    Dsp7_Tick();
    assert(!s_starved && !master && shared.header.dsp_underruns == 2);
    puts("ARM7 DSP clock and mixer checks passed");
    return 0;
}
