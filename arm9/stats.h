#pragma once
#include <nds.h>
// Bottom-screen hardware metrics (stats.c). On by default; -DSNESDS_STATS=0 turns them off.
#ifndef SNESDS_STATS
#define SNESDS_STATS 1
#endif

#if SNESDS_M7_CAPTURE
void SnesDs_M7Status(const char *status, unsigned number);
#endif

#if SNESDS_STATS
// Once per SNES frame with its busy SnesDs_Clock ticks; redraws every four seconds.
void SnesDs_StatsFrame(u32 busy_ticks);
// After consoleDemoInit: splits the console into the panel and a 2-row log window.
void SnesDs_StatsInit(PrintConsole *log, const char *title);
#else
static inline void SnesDs_StatsFrame(u32 busy_ticks) { (void)busy_ticks; }
static inline void SnesDs_StatsInit(PrintConsole *log, const char *title) { (void)log; (void)title; }
#endif
