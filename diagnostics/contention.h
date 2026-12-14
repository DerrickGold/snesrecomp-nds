#pragma once
#include "snesds_shared.h"

// The stock shared header and the ring use separate cache lines. Keep the
// measurement block outside both, including the optional packet mailboxes.
enum ProbeMode {
    Stop, Sleep, Spin, GameNoTick, Game, MainGate, LocalGate, Notify, ModeCount,
    // Outside the original contention matrix. Used for the scanout controls only.
    LocalNoTick, SleepTick, LocalIrq, LocalStats, LocalBoth, LateInput, QuietInput
};
enum { InputLine = 224 };
enum { Control = FIFO_USER_02, Doorbell = FIFO_USER_03, StatsOffset = 0x800 };
typedef struct {
    u32 loops, elapsed, active, dsp, notifications, mode, main_pc, local_pc;
} Arm7Result;
_Static_assert(sizeof(Arm7Result) == 32 && StatsOffset + 32 <= SNESDS_RING_OFFSET,
               "ARM7 results need their own cache line");
#define AUDIO ((SnesDsShared *)SNESDS_SHARED_ARM7)
#define RESULT7 ((volatile Arm7Result *)(SNESDS_SHARED_ARM7 + StatsOffset))
typedef struct {
    u32 mode, vector, calls, ticks, first, last, shared_ticks, reserved;
} InputResult;
_Static_assert(sizeof(InputResult)==32 && StatsOffset+64<=SNESDS_RING_OFFSET,
               "input result needs a separate cache line");
#define INPUT7 ((volatile InputResult *)(SNESDS_SHARED_ARM7 + StatsOffset + 32))
