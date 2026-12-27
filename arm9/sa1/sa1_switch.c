// The first frame of a fresh stack, as coroutine_stack.c lays it out. A copy without the
// header of the single-processor runtime, which this build does not have.
#include <stdint.h>
#include <string.h>
#include "sa1_switch.h"

void SnesDs_CoroutineEntry(void); // coroutine.S

void *SnesDs_CoroutinePrepare(void *stack, size_t size, void (*entry)(void)) {
    uintptr_t top = ((uintptr_t)stack + size) & ~(uintptr_t)7;
    void **frame = (void **)(top - 40);
    memset(frame, 0, 40);
    frame[2] = (void *)entry;                 // r5
    frame[9] = (void *)SnesDs_CoroutineEntry; // lr
    return frame;
}
