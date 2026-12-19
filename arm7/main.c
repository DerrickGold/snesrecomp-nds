// ARM7 program: the BlocksDS default ARM7's duties (input, touch, RTC, power, sound FIFO)
// plus the SPC700 replay and S-DSP -> DS channel audio (spc7.c, dsp7.c).
#include <nds.h>

#include "spc7.h"
#include "snesds_shared.h"

static volatile bool s_exit;

static void PowerButton(void) { s_exit = true; }
// Keep the SDK's complete input packet. A port may put it later in
// VBlank to avoid competing with ARM9 OAM, palette and raster uploads.
#ifndef SNESDS_ARM7_INPUT_LINE
#define SNESDS_ARM7_INPUT_LINE 192
#endif
#if SNESDS_ARM7_INPUT_LINE < 192 || SNESDS_ARM7_INPUT_LINE > 250
#error Schedule ARM7 input in VBlank with room for the SDK input transfer
#endif
static void SendInput(void)
{
#if SNESDS_ARM7_LOCAL_IRQ
    Dsp7_PublishTicks();
#endif
#if SNESDS_DSP_MIX_GUARD
    Dsp7_CheckMixer();
#endif
    inputGetAndSend();
}

#ifdef SNESDS_ARM7_PROFILE  // test builds: sample the interrupted ARM7 PC at 8 kHz
static void Sample(void)
{
    // The BIOS IRQ entry pushes r0-r3, r12, lr_irq at the top of the IRQ stack (0x0380FFC0).
    const uint32_t pc = *(volatile uint32_t *)0x0380FFBCu - 4u;
    volatile uint32_t *h = (volatile uint32_t *)(SNESDS_SHARED_ARM7 + SNESDS_PROF7_OFFSET);
    const uint32_t b = (pc - SNESDS_PROF7_BASE) >> 2;
    if (b < SNESDS_PROF7_BUCKETS) h[b]++; else h[SNESDS_PROF7_BUCKETS]++;  // last slot: elsewhere
}
#endif

// The live-port mode is fixed at init. While the queue is empty stay off the
// main RAM bus shared with ARM9: this loop runs from local memory and watches
// the nibble ARM9 changes in the IPC register with every published command.
// Only ARM7 advances ring_read. The nibble is read before the queue, so a
// command published between the two reads still ends the wait. Sixteen commands
// during one long interrupt would leave it unchanged, so look at the queue
// itself again after every 1,024 rounds.
static __attribute__((section(".iwram_poll"), noipa)) void WaitForAudio(void)
{
    const SnesDsShared *sh = (const SnesDsShared *)SNESDS_SHARED_ARM7;
    const uint32_t consumed = sh->ring_read;
    while (!s_exit) {
        const unsigned bell = REG_IPC_SYNC & 15u;
        if (sh->ring_write != consumed) return;
        for (unsigned n = 1024; n && (REG_IPC_SYNC & 15u) == bell; --n) {}
    }
}

int main(void)
{
    enableSound();
    readUserSettings();
    ledBlink(0);
    touchInit();
    irqInit();
    fifoInit();
    installSoundFIFO();
    installSystemFIFO();
    setPowerButtonCB(PowerButton);
#ifndef SNESDS_ARM7_PROFILE  // profile builds lend the RTC's timer 3 to the PC sampler
    initClockIRQTimer(3);
#endif
#if SNESDS_ARM7_INPUT_LINE == 192
    irqSet(IRQ_VBLANK, SendInput);
#else
    SetYtrigger(SNESDS_ARM7_INPUT_LINE);
    irqSet(IRQ_VCOUNT, SendInput);
    irqEnable(IRQ_VCOUNT);
#endif
    // Non-live audio still wakes on VBlank.
    irqEnable(IRQ_VBLANK);

    TIMER_DATA(0) = 0; TIMER_DATA(1) = 0;  // Clock7: 523656 Hz, 32 bits
    TIMER_CR(1) = TIMER_ENABLE | TIMER_CASCADE;
    TIMER_CR(0) = TIMER_ENABLE | TIMER_DIV_64;

#ifdef SNESDS_ARM7_PROFILE
    for (uint32_t i = 0; i <= SNESDS_PROF7_BUCKETS; ++i) ((volatile uint32_t *)(SNESDS_SHARED_ARM7 + SNESDS_PROF7_OFFSET))[i] = 0;
    for (uint32_t i = 0; i < 0x10000u; ++i) ((volatile uint32_t *)(SNESDS_SHARED_ARM7 + SNESDS_DSPLOG_OFFSET))[i] = 0;
    timerStart(3, ClockDivider_1, TIMER_FREQ(8000), Sample);
#endif
    Spc7_Init();
#ifdef SNESDS_ARM7_BENCH
    Spc7_Bench();
#endif
    timerStart(2, ClockDivider_64, TIMER_FREQ_64(1000), Dsp7_Tick);  // S-DSP -> DS channels
    while (!s_exit) {
        Spc7_Pump();
        const SnesDsShared *sh = (const SnesDsShared *)SNESDS_SHARED_ARM7;
        if (sh->magic == SNESDS_SHARED_MAGIC && sh->spc_live_ports)
            WaitForAudio();
        else
            swiWaitForVBlank();
    }
    return 0;
}
