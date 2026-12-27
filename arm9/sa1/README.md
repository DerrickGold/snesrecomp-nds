# Experimental: an SA-1 cartridge on the expanded 32 MiB layout

This harness measures the two 65C816 processors on an ARM9 in a 32 MiB emulator. The ROM
is resident in the supplied build. The ARM9 simulates the sound processor by default.
Use `SA1_SOUND=arm7` for the paired ordered audio firmware. This test build does
not supply saves or stock 4 MiB gameplay. The software renderer supplies the reference picture.

Use a private working directory. The script rebuilds the objects for every image and
configuration since the assembly embeds a file and both processors must agree on layout. Set the inputs described at the top of
`tools/build_sa1.sh`. Use the runtime, native test headers and generated programs from the same
SA-1 compiler checkout. Leave `SA1_PROGRAMS` empty for scalar execution. Run
`sh "$SNESDS_ROOT/tools/build_sa1.sh"` there. Keep `build/sa1/snesds.nds` private because it
contains the supplied image.

| File | What it is |
| --- | --- |
| `sa1_console.c` | The console around the board: registers, the timing of a frame, picture, sound processor, controller, and the two programs under the scheduler of the runtime. Portable C, so the same file runs on a PC (`tools/host/sa1_host.c`) and its digests can be compared with a DS run |
| `sa1_main.c` | DS host: boot, top screen, the frame loop, and what a headless emulator run reads back |
| `sa1_switch.c`, `sa1_switch.h` | The stack switch of this layer (`coroutine.S`) for the compiled programs |
| `tools/sa1.mk`, `tools/build_sa1.sh` | The build. `runtime-sa1-sources.txt` lists the runtime units |
| `tools/sa1_options.py` | Sets mode, route and frame count in a built cartridge |

## Decisions that are made here

* **Layout.** Only `SNESDS_STOCK_RAM=0`. Program, image and all memories of the board are in the
  16 MiB at `0x0D000000`. Stacks of compiled programs, templates and the renderer are on the heap.
* **Audio.** Use `SA1_SOUND=arm9` for a silent control with local sound state and the standard
  libnds ARM7. The `arm7` setting builds both ends of the ordered interface and checks their
  capabilities before starting. Compare recorded observations and sound separately. The
  frame checks include CPU and picture state. They do not compare PCM.
* **Two compiled programs in one image.** The runtime is compiled a second time with
  `SNESRECOMP_GUEST_BUS=1`. Each program is linked with its own copy of it into one relocatable
  object (`ld -r`), and `objcopy --keep-global-symbol` leaves only its entry `guest_api_main` or
  `guest_api_sa1` visible. So the two processors share no variable, as with the two shared libraries
  of the PC tests. It doubles that runtime. A stock build needs one copy with the state behind a
  pointer instead.
* **Parked processors.** Nothing waits for the display. A frame in which both processors are
  parked costs what the scheduler needs to skip it.
* **Sizes of the driver of compiled programs** (`lane.h` of the compiler project, a test header
  written for a PC): 16,384 templates per processor instead of 65,536, 128 KiB per stack instead of
  2 MiB, 64 announced waits instead of 256. See `LANE` in `tools/sa1.mk`.

## Optional hardware video

Set `SA1_VIDEO=hw` to test the DS video hardware. Record the screen separately in this
mode. Software picture digests only apply to the software renderer.

## Paged ROM component

A separate port that supplies its own startup and link can define
`SNESDS_SA1_PAGED_ROM=1` together with DS paging, runtime paging, ROM peek and
platform hooks. Use the same flags in the port, the driver and the pager. Do not
enable the ROM shadow. The port supplies a fresh read-only stream, the expected
headerless size and SHA-256 in `SnesDsSA1Game`. Leave the resident pointer null.
The supported lengths are powers of two from 1 to 8 MiB. The console consumes
the stream at startup and requires an immutable file. The pager owns an accepted
stream until exit. A cold peek may fill the cache. It never performs a guest
transfer. An invalid offset or failed read stops through the pager diagnostic.

## Host comparison

Build `tools/host/sa1_host.c` with the same port tables, console, runtime,
native test headers and `SNESDS_SA1_LANES=1`. The two timed guest libraries
must have separate processor state. Use the same mode, route, slice and
frame count. Compare the full lengths and contents of the frame, picture
and WRAM records separately. A JIT screenshot cannot establish cycle cost.

## Placement experiment

Instruction cache refills are about half of the modeled cycles of this build: the hot part of the
scheduler and of the driver of compiled programs is several times the 8 KiB cache. `SA1_ITCM`
names a list of function sections that the build moves into the 32 KiB of ITCM.
`itcm_windows.txt` is such a list: the functions of the scheduler, the driver and the console
with the most refill cycles a byte in one profile of the mode with windows (20 frames of a
title sequence). Measure the result before selecting placement for another build.
`itcm_blocks.txt` is the same ranking for a runtime with the clock per block (compiler c14c721,
kept waits, the same 20 frames): the hot functions are others there.

## Modes

`SNESDS_SA1_*` in `include/snesds_sa1.h`: the scalar stepper, parked waits, compiled programs with
a clock of their own, windows (only what the other processor can observe is ordered), and waits
kept over the return of the scheduler. All of them are fields that the runtime offers. Nothing
here knows a game.

## Emulator-side observation

Set `SA1_PLAY=1 SA1_VIDEO=hw` in the build environment to let an emulator collect measurements.
The normal smoke build remains available for full verification. Play builds reject nonzero
`digest` and the per-access observer. They omit the software picture, per-event timer reads,
frame timing and digest buffers, progress printing and the profiling marker. Set `run.frames`
to the desired limit. The smoke harness's 9,216-frame limit belongs to its buffers.

Observe `g_snesds_debug.frames` after the DS has sampled input and prepared the picture.
It starts at zero. Each guest completion publishes one increment. Reading it at display
boundaries assumes no more than one completion between observations. Reject skipped counts.
Scanout can still be presenting the preceding picture. Use the existing final result block
only after `done` has been published. Short play sessions can end before that point.

The build exports `build/sa1/layout.bin` from the ARM object for use alongside `game.nm`.
These eight little-endian 32-bit values are specific to the current program. Check the linked
symbol sizes before reading any fields. The metadata is discarded at link time.

| Words (zero-based) | Base | Meaning |
| --- | --- | --- |
| 0–1 | `s_pad` | Byte size and offset of the first controller's 16-bit state |
| 2–4 | `lane` | Size of one of two lanes, offsets of the 64-bit block and reply counts |
| 5–7 | `s_waits` | Byte size, offsets of the two 64-bit skipped-instruction counts |

Lane zero is the console CPU. Lane one is the cartridge CPU. These are existing runtime
counters sampled by the observer. A display boundary is approximate for a guest event.
Use the instruction-boundary profiler for cycle attribution and the reference harness for
guest-visible equivalence. Keep wall time, model time, and hardware measurements separate.

### Paired waits and device events

With a runtime that defines `SNESRECOMP_HAS_SA1_WAIT_GRANT`, the console can
offer a later deadline while both processors are in verified read-only loops.
It retains each sound advance and device post at its original time. Only an
inactive horizontal transfer or a comparison that cannot assert the IRQ may
be crossed. Setup, scanout, blanking and a new slice still stop the grant.
The clock checks pending work and possible interrupts before accepting.
Older runtimes keep the ordinary schedule.

Run the console deadline test from this repository with `SNESDS_RUNTIME`
pointing at the matching compiler's `runtime` directory. The host linker
discards unrelated parts of the console, so the test needs no game image.

```sh
rt="${SNESDS_RUNTIME:?}"
link=-Wl,--gc-sections
if [ "$(uname)" = Darwin ]; then link=-Wl,-dead_strip; fi
mkdir -p build
cc -std=gnu11 -O2 -ffunction-sections -fdata-sections -Iinclude \
  -I"$rt/include" -I"$rt/src" -I"$rt/src/core" -I"$rt/src/runner" \
  -I"$rt/src/snes" -I"$rt/src/support" -DSNESRECOMP_TRACE=0 \
  -DSNESRECOMP_ENABLE_SIMD=1 tools/sa1_wait_test.c "$link" -o build/sa1_wait_test
build/sa1_wait_test
```
