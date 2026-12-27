// The stack switch of this layer for the driver of compiled programs (follow.h of the compiler
// project takes it as FOLLOW_SWITCH and FOLLOW_FRESH).
#ifndef SNESDS_SA1_SWITCH_H
#define SNESDS_SA1_SWITCH_H
#include <stddef.h>
void SnesDs_CoroutineSwitch(void **save_sp, void *load_sp);                   // coroutine.S
void *SnesDs_CoroutinePrepare(void *stack, size_t size, void (*entry)(void)); // sa1_switch.c
#endif
