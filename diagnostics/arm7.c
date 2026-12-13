#include <nds.h>
#include "contention.h"
#include "spc7.h"

static volatile u32 command, bells;
static ARM7_COLD void SendKeys(void) { inputGetAndSend(); }
static ARM7_COLD void Echo(u32 value, void *context)
{
    (void)context;
    fifoSendValue32(FIFO_USER_01, value);
}
static ARM7_COLD void SetMode(u32 value, void *context) { (void)context; command = value; }
static ARM7_COLD void Ring(u32 value, void *context) { (void)context; (void)value; ++bells; }

// Retain the original live-port control with its empty pump and main RAM fetches.
// Count in a register. Spc7_Pump times only work on a nonempty ring.
static ARM7_COLD u32 Live(u32 token)
{
    u32 n = 0;
    while (command == token) {
        Spc7_Pump();
        if (AUDIO->magic == SNESDS_SHARED_MAGIC && AUDIO->spc_live_ports)
            swiDelay(16);
        ++n;
    }
    return n;
}

// Identical checks in two different memory regions. Only enter the production
// pump after a new publication. The consumer owns ring_read.
#define GATE(name, place) \
    static place __attribute__((noipa)) u32 name(u32 token) { \
        u32 read = AUDIO->ring_read, n = 0; \
        while (command == token) { \
            if (AUDIO->ring_write != read) { \
                Spc7_Pump(); \
                read = AUDIO->ring_read; \
            } \
            ++n; \
            swiDelay(16); \
        } \
        return n; \
    }
GATE(CheckMain, ARM7_COLD)
GATE(CheckLocal, )

static __attribute__((noipa)) u32 LocalSpin(u32 token)
{
    u32 n = 0;
    while (command == token) { swiDelay(16); ++n; }
    return n;
}

static u32 Run(u32 token, u32 seen)
{
    u32 n = 0;
    switch (token & 255) {
    case GameNoTick: case Game: return Live(token);
    case MainGate: return CheckMain(token);
    case LocalGate: return CheckLocal(token);
    case Spin: return LocalSpin(token);
    case Notify:
        while (command == token) {
            if (seen != bells) {
                seen = bells;
                Spc7_Pump();
                ++n;
            } else {
                // Keep a notification that arrived between the check and sleep.
                swiIntrWait(INTRWAIT_KEEP_FLAGS, IRQ_RECV_FIFO | IRQ_VBLANK);
            }
        }
        break;
    default:
        while (command == token) swiIntrWait(INTRWAIT_KEEP_FLAGS, IRQ_RECV_FIFO | IRQ_VBLANK);
    }
    return n;
}

ARM7_COLD int main(void)
{
    enableSound();
    readUserSettings();
    touchInit();
    irqInit();
    fifoInit();
    installSoundFIFO();
    installSystemFIFO();
    initClockIRQTimer(3);
    fifoSetValue32Handler(FIFO_USER_01, Echo, NULL);
    fifoSetValue32Handler(Control, SetMode, NULL);
    fifoSetValue32Handler(Doorbell, Ring, NULL);
    irqSet(IRQ_VBLANK, SendKeys);
    irqEnable(IRQ_VBLANK);
    TIMER_DATA(0) = TIMER_DATA(1) = 0;
    TIMER_CR(1) = TIMER_ENABLE | TIMER_CASCADE;
    TIMER_CR(0) = TIMER_ENABLE | TIMER_DIV_64;
    u32 last = 0;
    bool initialized = false;
    for (;;) {
        while (command == last) swiIntrWait(INTRWAIT_KEEP_FLAGS, IRQ_RECV_FIFO | IRQ_VBLANK);
        last = command;
        const u32 mode = last & 255;
        if (mode == Stop) {
            fifoSendValue32(Control, last);
            continue;
        }
        if (!initialized) { Spc7_Init(); initialized = true; }
        const u32 seen = bells, busy = AUDIO->busy_ticks, dsp = AUDIO->dsp_ticks;
        if (mode >= Game) timerStart(2, ClockDivider_64, TIMER_FREQ_64(1000), Dsp7_Tick);
        const u32 begin = Clock7();
        fifoSendValue32(Control, last);
        const u32 loops = Run(last, seen);
        const u32 elapsed = Clock7() - begin;
        if (mode >= Game) timerStop(2);
        *RESULT7 = (Arm7Result){loops,elapsed,AUDIO->busy_ticks-busy,AUDIO->dsp_ticks-dsp,
                               bells-seen,mode,(u32)CheckMain,(u32)CheckLocal};
        __asm__ volatile("" ::: "memory");
    }
}
