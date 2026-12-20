// ARM7 audio: the SPC700 replay (spc7.c) and the S-DSP -> DS channel layer (dsp7.c).
#ifndef SPC7_H
#define SPC7_H
#include <stdint.h>

#include "snesds_shared.h"

// Cold ARM7 code runs from main RAM (snesds/arm7/arm7.ld), keeping IWRAM for the hot loop and ARAM.
#define ARM7_COLD __attribute__((section(".ewram_text"), noinline))
// Code that loads and stores a lot during sound uploads runs from the VRAM lent to the ARM7,
// where a nonsequential word access, such as the fetch after a load, store or branch, takes
// 2 cycles instead of main RAM's 9 (melonDS timings). Without that VRAM it stays in main RAM.
// Every ARM9 that publishes the shared header must map ARM7 slot zero first (snesds/arm9/apu7_link.c).
#ifndef SNESDS_ARM7_UPLOAD_VRAM
#define SNESDS_ARM7_UPLOAD_VRAM 0
#endif
#define SPC7_UPLOAD_IN_VRAM (SNESDS_ARM7_UPLOAD_VRAM && SNESDS_ARM7_PCM_VRAM && SNESDS_CHUNK_APU_TRANSFERS)
#if SPC7_UPLOAD_IN_VRAM
#define ARM7_UPLOAD __attribute__((section(".vram7_text"), noinline))
#else
#define ARM7_UPLOAD ARM7_COLD
#endif

void Spc7_Init(void);
void Spc7_Pump(void);    // replay what the ARM9 has queued
void Spc7_Bench(void);   // test builds (SNESDS_ARM7_BENCH)
uint8_t Spc7_DspReg(uint8_t reg);
void Spc7_SetDspReg(uint8_t reg, uint8_t v);
const uint8_t *Spc7_Ram(void);
uint32_t Spc7_Now(void);  // low 32 bits of the SPC cycles replayed

void Dsp7_Reset(void);
uint8_t Dsp7_Read(uint8_t reg);
void Dsp7_Write(uint8_t reg, uint8_t v, uint64_t cycle);
void Dsp7_Tick(void);            // 1 kHz timer IRQ
#if SNESDS_DSP_MIX_GUARD
void Dsp7_CheckMixer(void);
#endif
#if SNESDS_ARM7_LOCAL_IRQ
void Dsp7_PublishTicks(void);
#endif
void Dsp7_SamplesChanged(void);  // after ARAM uploads

// 32-bit tick counter: timers 0+1 cascaded at 33.5 MHz / 64 (523656 Hz, as the ARM9's SnesDs_Clock).
static inline uint32_t Clock7(void)
{
    uint16_t hi, lo;
    do { hi = TIMER_DATA(1); lo = TIMER_DATA(0); } while (hi != TIMER_DATA(1));
    return (uint32_t)hi << 16 | lo;
}
#endif
