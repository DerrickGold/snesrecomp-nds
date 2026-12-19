# DS hardware timing probe

This standalone BlocksDS program targets the original Nintendo DS and DS Lite in 4 MiB retail mode. The ARM9 runs the tests
and the ARM7 runs controlled polling and SPC workloads. Data is synthetic. No game,
firmware dump, replay or patched RAM layout is needed.

Run this command from the snesrecomp-nds root with [Go and BlocksDS](../README.md#try-it-without-a-game) installed.
The script looks for a sibling `snesrecomp-go/runtime` checkout. Set
`SNESDS_RUNTIME` to its absolute path if you keep it elsewhere.

```sh
sh diagnostics/build.sh
```

Copy `build/nds/diagnostics/SnesDsTiming.nds` to a writable flashcart. Launch
it with the same settings as the game, including any launcher options that
change CPU speed, storage access or interrupt handling. Leave the lid open. Wait for **Saved to card root**. The bottom screen reports progress. The top screen is initially blank,
then shows a synthetic pattern during the affine checks. No game input
or photography is required.

Each run appends a block to `snesds-timing.csv` at the root. A repeats all tests.
Hold **R** while the probe starts (or with A) to run the ARM7 checks and the
[3D and 2D publication round](#3d-and-2d-publication) only.
The write test creates a free `sdprNNNN.tmp` file at the root and removes that
file on completion. A block ends with `# end`. With both NitroFS and writable
FAT available, expect **4,406 timing rows in v3.3** (3,936 in v3.2, 3,520 in
v3.1, 3,392 in v3, 1,441 in v2 and 511 in v1).
Keep flagged rows for diagnosis. The flags
include unexpected transfer contents, line-control errors and FIFO timeouts.
A missing storage path can reduce the row count without producing errors.

## Export a hardware timing table

Save an unmodified copy after each run. To summarize the last complete run
without an emulator reference, use

```sh
sh tools/snesds compare --summary /path/to/card/snesds-timing.csv > device.csv
sh tools/snesds compare --arm7 /path/to/card/snesds-timing.csv > contention.csv
```

The first table reports valid trial counts, minimum, median, maximum and
error totals per test, size and relevant detail. Times are in microseconds.
The detail column distinguishes read strides, compressed lengths and ARM7
mode IDs. Only `raster_reads` is normalized to 1,000 reads. A row with no
valid trials has empty timing cells. The second table converts grouped
ARM7 timings into per-request latency and throughput. See the
[hardware results](../PERFORMANCE.md) for how to interpret them.

## Comparing runs

Use a 4 MiB DS interpreter with JIT disabled and a writable homebrew SD
image for the emulator reference. The [melonDS patch guide](../patches/melonDS/README.md)
shows how to export `timing-stock/files/snesds-timing.csv` using the same
cartridge. To compare the most recent complete reports, run

```sh
sh tools/snesds compare \
  timing-stock/files/snesds-timing.csv /path/to/card/snesds-timing.csv
```

The reference file is an exported emulator result, separate from the build.
The helper reports medians in microseconds and the device/reference ratio.
A ratio above one means the device took longer. Invalid trials are excluded
from medians and counted in the last columns. With a single card model, repeat
at least once to expose intermittent stalls.

## Video transfers

Use the same cartridge revision for both runs. The first command works with one
capture. The second compares the emulator and device, in that order.

```sh
sh tools/snesds compare --video /path/to/card/snesds-timing.csv > device-video.csv
sh tools/snesds compare --video timing-stock/files/snesds-timing.csv \
    /path/to/card/snesds-timing.csv > comparison-video.csv
```

The probe runs 71 transfers under five loads in five rotated passes.
Engine A fetches a real affine map in bank A and tiles in bank B. Every
palette entry shows the same colour during this sweep. Sprites are disabled.
Display capture stays off until the separate pixel checks.

| Load ID | Display phase | Background activity |
|---|---|---|
| 1 blank | VBlank | ARM7 parked |
| 2 draw | Visible | ARM7 parked |
| 3 raster_draw | Visible | Three HBlank DMA channels, ARM7 parked |
| 4 audio_draw | Visible | Same DMA with the local ARM7 polling loop and 1 kHz DSP timer |
| 5 audio_blank | VBlank | Same ARM7 load, HBlank channels armed for the next scanout |

Active triggers target line 16 and blank triggers line 208. The three channels
send seven affine/window words, one scroll word and one backdrop word per
visible line. DMA 3 remains free. The audio control uses the silent probe
with an empty ring. The separate `scan_busy` case also submits SPC work.

- `video_floor` includes timer reads and a write-buffer drain. Treat it as
  a timing floor. The reported transfer times include setup, completion
  and interrupts. A single short operation is sensitive to this overhead.
- `video_store16` and `video_store32` use register values from ITCM.
  Compare the 512-byte runs with the same loops targeting DTCM. `video_fill`
  uses DMA 3's fill register, avoiding a stream of main RAM reads.
- `video_map_cpu` uses ARM block loads/stores with a scalar tail. The CPU
  and `video_map_dma` start with a flushed main RAM source. `video_warm_cpu`
  touches each source cache line first. `video_map_flush_dma` changes a word
  per cache line and includes the flush in the timing. Do not add it twice.
  The CPU and DMA paths overlap in size from 8 B through 16 KiB.
- `video_scatter_*` uses 32 spans at 128-byte intervals in both source and
  destination. Compare 32 × 8, 32 × 32 and 32 × 64 bytes with dense transfers
  of 256 B, 1 KiB and 2 KiB. The other pairs measure bank B tiles, bank E
  sprite data, the object palette and OAM.

The raw rows store bytes per span, elapsed ticks for the batch and the span
count in operations. Detail is `load × 1000000 + first_line × 1000 + last_line`.
Readback checks the destination and gaps after timing. The reports exclude
failed transfers and phase crossings. The normal summary reports microseconds
per batch. `--video` reports time per span and effective payload MiB/s. The
latency ratio is device divided by reference. Positive deltas mean a slower
device. For calibration, compare large-size slopes separately from short-call
overhead. Check register stores and DMA fills before attributing a slow
main RAM copy to VRAM. Use the scatter and display-load cases as cross-checks.

## Affine scanout

```sh
sh tools/snesds compare --scan /path/to/card/snesds-timing.csv > scanout.csv
```

The probe checks 16 frames per case, 496 captures in v3.2. It arms
[engine A capture](https://mgba-emu.github.io/gbatek/#ds-video-capture-and-main-memory-display-mode)
into LCDC bank D for the second of two refreshes. Every one of the 256 × 192
pixels is checked after scanout. The synthetic texture encodes a source row,
horizontal phase and old/new map marker. In the basic tests the affine origin
changes every row with no automatic vertical advance. A new table shifts the
origin by eight rows. Capture uses an extra bank and can change bus traffic. It observes the
composited image before the LCD. A clean synthetic run cannot exclude a
fault in a game's own tables or timing.

| Case | Expected result |
|---|---|
| `scan_fresh`, `scan_limit` | Replace the active table at line 199 or at the last allowed restart line, 258. All rows use the new origin. |
| `scan_repeat` | Skip a restart. The second copy of the original table produces the same frame. |
| `scan_publish` | Begin a 16 KiB map upload on line 199, then publish the new origin. All markers change together. |
| `scan_spill` | Start an unchanged 16 KiB DMA at 262, intentionally outside the normal upload window. Cross into active drawing with the old stream running. |
| `scan_same_dma`, `scan_same_cpu` | Rewrite the same 16 KiB during drawing. The start moves from line 16 through 136 across trials. Any visible difference is unexpected. |
| `scan_busy`, `scan_four` | Add 8,192 SPC cycles alongside the same-map DMA, or use four raster channels. Both put additional ARM9 read pressure on main RAM. |
| `scan_change` | Positive control. Swap the map during line 80. Old and new markers must both appear, with intact geometry. |
| `scan_inject` | Positive control. Repeat row 79 on rows 80–87 and stretch rows 112–119. Expect eight repeated Y rows, eight X-only rows and zero flags. |

`--scan` preserves failures. Check `first`, `last`, the first mismatch
column `x` and the expected and observed RGB555 values. A missing position
is 999. `wrong_y` checks the left edge, `repeated_y` counts the subset
matching the prior row and `x_only` counts rows with the right origin but
other pixel errors. `old`, `new` and `mixed` count rows with each marker
combination. `first_new` and `last_old` locate a map transition. These signatures help narrow down the cause. The captured pixels alone
cannot identify the delayed register.

Flags are a bitmask. Bit values 1, 2, 4, 8 and 16 indicate a missed timing
window, unfinished capture, geometry failure, map-marker failure and SPC
failure respectively. The standard seven-column `scan_*` rows time the
transfer or table operation only. Operations counts differing geometry
pixels, including the deliberate injection. Detail stores
`start_line × 1000 + end_line`. The extended `# scan` records remain in
the same block and do not count toward the timing row count.

### Repeated source rows under load

The [first device run](../PERFORMANCE.md#affine-origins-under-memory-load)
found repeated origins during main RAM traffic, sometimes 63 lines apart.
Version 3.1 adds one set of paired tests. They run automatically on the same
cartridge and append to the same file. Earlier tests retain their names.
Use the same binary when comparing timings.

All cases below run ARM9 reads of new main RAM cache lines during display.
They restart the affine table at line 199 without a bulk upload during
capture. For each pass the ARM7 mode starts at the same target line in an
earlier VBlank. The target advances each pass to vary the timer phase.

| Case | Difference to check |
|---|---|
| `scan_load` | Three raster channels, local ARM7 producer polling and the 1 kHz DSP timer. The ARM7 queue stays empty. |
| `scan_parked`, `scan_timer`, `scan_poll` | Neither polling nor DSP timer, timer only, polling only. System interrupts remain active. Compare with `scan_load`. |
| `scan_vram3`, `scan_vram4` | Source DMA 0's entire affine table from LCDC bank G. Compare with `scan_load` and `scan_four` respectively. Other streams still use main RAM. |
| `scan_step3`, `scan_step4` | Keep the table in main RAM. Program BG3PD to advance one source row automatically in addition to sending absolute origins. The expected image stays identical on this linear Y sweep. |

The `bad_lines` column lists every differing row separated by `|`.
For the bank G cases, `stage_ticks` measures staging 10,780 bytes before
the capture. Divide by 33.513982 to get microseconds. Bit value 32 in
`flags` means staged data did not match main RAM. Check that the loaded
baseline reproduced errors in the same run before interpreting a clean
alternative. Allow for staging and bank ownership in any game. The linear
vertical step is a control for late origin writes. A perspective transform
would need the actual differences between successive origins.

### Interrupts and input

Version 3.2 tests the interrupt dispatcher and the timer's cost counter
independently. Compare cases within one run. Both copies of the dispatcher
come from the same SDK and use the same local scheduler helpers. Older
probes also fetched those helpers from main RAM. The DSP timer stays on
for these comparisons.

| Case | What changes |
|---|---|
| `scan_load` | Reference with the dispatcher and per-tick counter update in shared RAM. |
| `scan_irq`, `scan_stats` | Move only the dispatcher or only the counter update to ARM7 local RAM. |
| `scan_both`, `scan_both4` | Move both. Use three or four raster channels. |
| `scan_curve`, `scan_curve_step` | Vary scale, rotation and both origins on every line. Compare absolute writes alone with automatic X/Y steps added by the renderer helper. |
| `scan_curve_local`, `scan_curve_both` | Repeat that pair with both ARM7 changes. |
| `scan_curve_late`, `scan_curve_vram`, `scan_curve_work` | Start from `scan_curve_both` and move input to line 224, stage the table in VRAM G or run 8,192 synthetic SPC cycles during drawing, respectively. |
| `scan_curve_fault` | Inject the preceding line's matrix at 80, origin at 96 and both at 112. Expect `80\|96\|112` and zero flags. |

For the curve cases, `--scan` counts rows whose pixels uniquely match the
preceding matrix (PA/PC), origin (X/Y) or both in `prior_matrix`,
`prior_origin` and `prior_row`. Partial and ambiguous failures go in
`other_curve`. A stale matrix can stretch a row even when its left edge
is correct. These signatures describe pixels. They cannot determine register write timing.

For the input trials, use `--summary` and group `irq_*` by mode (the
raw detail field). Each mode gets eight trials of two frames each.

| Mode | Dispatcher and tick update | SDK input send |
|---|---|---|
| 6 | Shared | VBlank, line 192 |
| 13 | Local | VBlank, line 192 |
| 14 | Local | VCount, line 224 |
| 15 | Local | Suppressed for the trial |

`irq_input` measures total ARM7 time across two input calls (zero in mode
15). Its operations field counts calls. The other rows encode start and
end lines as `start × 1000 + end` in operations. The `irq_read160`,
`irq_read192` and `irq_read224` loops read ARM9 main RAM in bursts of 32
from eight lines before the named edge until they cross it. Look for a
delay that moves with input from 192 to 224 and disappears in mode 15.
Compare with the line 160 control. The second frame times a 1 KiB OAM
and two 512 B palette copies (`irq_upload`) and a three-channel raster
restart (`irq_restart`) inside the ARM9 VBlank interrupt. `irq_publish`
already includes both costs. ARM7 and ARM9 can overlap, so do not add
the input time to the publication time.

## 3D and 2D publication

Version 3.3 checks that a 3D buffer swap and the 2D changes published with it
reach the screen in the same refresh. The renderer issues `glFlush` and marks
its 2D frame pending in one critical section. The geometry engine swaps at the
next VBlank. The 2D frame is written by the VBlank interrupt. Nothing in
software makes the two agree, so a swap that misses its VBlank shows new
backgrounds behind an old 3D picture.

Every trial paints one colour on the left half with 3D and writes the same
colour to the backdrop from the interrupt. Display capture reads back the
composited picture of the next six refreshes from bank D. `# swap` records
give the refresh in which each half first appeared. Equal numbers pass.

| Case | Scene |
|---|---|
| `swap_plain`, `swap_load`, `swap_heavy` | 2, 300 and 1,500 polygons with the 3D layer always on. |
| `swap_next` | 300 polygons, with 300 more sent behind the swap command. They have to wait for the swap. |
| `swap_game`, `swap_game_heavy` | 300 and 1,500 polygons under a game's load: three HBlank streams that switch the 3D layer on at line 16 and off at 176, sprite and palette uploads in the interrupt, the local ARM7 loop and timer, and ARM9 main RAM reads. |
| `swap_masked` | Control. The VBlank interrupt is held off and the swap command issued after the edge. The 2D half must appear exactly one refresh early. |

The scene starts at 72 lines of the refresh per case, with every line near the
VBlank edge, so the swap command is issued before, during and after the edge.

| Column | Meaning |
|---|---|
| `line`, `first`, `flush_line`, `irq_line` | Requested and actual first line of the scene, the line of the swap command and the line at which the interrupt published the 2D half. |
| `shown_3d`, `shown_2d` | Refreshes until each half appeared. 9 means never. |
| `flags` | 1: one half changed inside a refresh. 2: a half never appeared. 4: the control did not slip. |
| `gx_at_flush`, `gx_at_blank` | `GXSTAT` before the swap command and at interrupt entry. Bit 27 can still be set at entry by a swap on time. |
| `settle_ticks` | Ticks from entry until the engine went idle, or 65535 after two lines. With no later commands 65535 means the swap is still waiting. |
| `polygons_at_flush`, `polygons_at_blank` | Polygon list use before the swap command and after settling. The swap empties the list. |

In the seven-column rows, operations holds `shown_3d - shown_2d` and detail
`flush_line * 1000 + irq_line`. The same round times 300 triangles sent and
finished (`gx_send`, `gx_done`), 256 matrix products (`gx_matrix`), 256
position tests with their results (`gx_point`) and 256 divisions with the
hardware divider and the SDK routine (`divide_hardware`, `divide_software`).

```sh
grep '^# swap' /path/to/card/snesds-timing.csv | awk -F, '$7!=$8 || $9'
```

This lists every trial whose halves disagreed. The eight `swap_masked` rows
always appear.

On a physical DS (2026-12-18) all 432 other trials changed both halves in the
same refresh, and the engine was idle within 253 us of the VBlank interrupt.
The renderer therefore has no guard for a late swap. One was written, counted
no late swap in a game on the same DS, and was removed.

## ARM7 contention and SPC transport

The v2 and v3 cartridges retain the original seven CSV columns and v1 file marker for
existing readers. A new `# arm7-v2` line gives the mode IDs. Test durations use
bus ticks. ARM7 samples the divided clock and multiplies its deltas by 64.
The five trials rotate mode order. To summarize one capture, run

```sh
sh tools/snesds compare --arm7 /path/to/card/snesds-timing.csv
```

| ID | Mode | ARM7 activity during the ARM9 memory sweep |
|---|---|---|
| 1 | sleep | Wait for interrupts, audio off |
| 2 | spin | Local IWRAM loop with BIOS delay, no ring access |
| 3 | game_no_tick | Run the live SPC pump from main RAM, DSP timer off |
| 4 | game | Same live polling with the 1 kHz DSP timer |
| 5 | main_gate | Check only the producer index in a main RAM loop before calling the pump |
| 6 | local_gate | Identical check in ARM7 local memory |
| 7 | fifo | Wait for a FIFO notification before servicing a batch |

Modes 3 and 4 preserve the original polling loop as a control. The shared
live-port game entry used the strategy in mode 6 until 2026-12-18. Its wait function runs
from ARM7 local memory and compares the producer index with the last consumed
index. Non-live games still wait for VBlank. In hardware trace builds, enable
`-DSNESDS_HW_TRACE=1` in `SNESDS_CFLAGS` for both builds. The ARM7 script forwards
the shared switch so the ARM9 can report DSP starvation events. The trace reads
ROM load counts from the paged or shadow ROM backend. To include the guest PC,
append `-DSNESRECOMP_BLOCK_TRACE_MODE=SNESRECOMP_BLOCK_TRACE_LATEST` to
`SNESDS_RUNTIME_DEFS` for the core and ARM9. To omit it, pass
`-DSNESDS_HW_TRACE_NO_PC=1` in `SNESDS_CFLAGS`.

On a physical DS (2026-12-18) mode 6 slowed cold ARM9 instruction streams by
12 to 19% and uncached main RAM reads by 14% against the timed interpreter,
which models no contention. Modes 1, 2 and 7 stayed within 5%, and 1 KiB
of cached reads agreed in every mode. Games therefore no longer
wait as in mode 6. Their idle loop watches the IPC register and looks at main
RAM once per 1,024 rounds. The probe has no mode for that yet.

Compare 1 with 2 for an active ARM7 with no shared polling. Compare 3 with
4 for timer cost, 4 with 5 for the empty pump, and 5 with 6 for instruction
placement. Faster polling can itself increase data traffic. Check the loop
rate as well as ARM9 timings. Mode 7 measures the trade with wake latency.
All modes keep input and system interrupts. Diagnostic code uses the shared
SPC interpreter and DSP with a silent synthetic program. ARM9 maps VRAM C for ARM7
before publishing the audio header. The optional upload code placement is off
for this probe. To respect the stock
linker's stack reserve, diagnostic Thumb code uses -Os and SPC uses -O2
with small function inlining disabled. The game build flags stay unchanged.

The following rows put the mode ID in the detail column.

- `bus_*` repeats cold and warm instruction streams, main RAM and TCM reads,
  a 24 KiB copy, and VRAM DMA with the ring empty. `bus_trace` reproduces
  the sampler's Thumb loop over 1 or 8 KiB with 8,192 reads at stride 32.
  Compare the 8 KiB time with sleep and with the game sampler's `read_ticks`
  converted using its own clock. The main RAM and TCM kernels use 16,384 reads.
- `a7_empty` and `a7_work` contain ARM7 elapsed time and loop counts.
  Spin counts local iterations and FIFO counts serviced notifications.
  Other modes count polling iterations. With one outstanding batch, subtract
  `a7_pump` operations from work loops to estimate empty iterations.
  `a7_pump` measures nonempty replay time and batch count. `a7_dsp_empty`
  and `a7_dsp_work` contain DSP IRQ time and notifications received.
  The pump includes interrupts that occur inside it, so avoid adding DSP
  time a second time.
- `ipc_ack` measures 64 serial observe requests with no SPC cycle advance.
  `ipc_ack_max` records the longest request and total ARM9 checks.
  `ipc_total` measures 64 synthetic port writes with 128 cycles each, grouped
  by 1, 8 or 64 writes. Bytes is the size of one batch. `ipc_publish`,
  `ipc_wait` and `ipc_max` separate publication, waiting and the longest
  round trip. For wait rows, operations counts ARM9 checks. The probe
  validates the echo and SPC cycle counter at each batch boundary.
- `bus_spc` repeats the 16 KiB read while ARM7 runs 65,536 SPC cycles.
  `ipc_tail` gives the remaining wait. Its operations column is one when
  the batch was still pending after the read. `a7_error` reports an
  interrupted test, including missing acknowledgements and bad echoes.

The timed melonDS interpreter is useful for validating control flow,
placement and CSV output. Its cache model does not reproduce competing
ARM7 and ARM9 main RAM accesses. The physical within-run comparisons
are the evidence for contention.


## Reading the counters

Timers 0 and 1 count at 33,513,982 Hz. The CP15 fields record cache and MPU
settings without changing them. Reported times include interrupt overhead.
Each configuration has five trials except the single FAT write and close and the 16 passes per affine capture case.

| Test | Interpretation |
|---|---|
| refresh | Frame period. Detail holds blanking ticks. The comparison also prints these as blank. |
| arm, thumb, itcm | 65,536 increments with short or long straight-line bodies. Bytes count the body, excluding call and loop overhead. Compare the same size across devices. |
| main_read, dtcm_read | 16,384 volatile word reads from an ITCM loop. Bytes is the working set. Detail is the stride in bytes. Check for a cost increase above the data cache capacity. |
| memcpy, clean_range, dma_vram, cpu_vram | Transfer sizes of 512 B, 4 KiB and 24 KiB. The DMA time excludes the separately measured source flush. |
| page_publish | Copy to RAM, flush data and invalidate instructions. Excludes storage, relocation and execution. |
| fifo_ping | 256 serial ARM9 to ARM7 round trips without SPC processing. |
| raster_arm | Time to program the DMA channels and write row zero. Detail is 1000 times the entry line plus the finishing line. |
| raster_lines, raster_repeat | First refresh and one refresh with no DMA restart. Operations counts sampled lines. With four channels, errors count sampled lines where the display window or BG3 priority differs. These controls cannot validate write-only affine origins. |
| raster_reads | Fixed duration throughput during visible scanout, expressed by `snesds compare` as microseconds per 1,000 reads. Compare each DMA load against zero on the same device. |
| fat_write_close | One synthetic archive write through close. |
| nitro_raw, fat_raw, nitro_packed, fat_packed | Seek and read one uncompressed or compressed block. Bytes is the decoded length and detail is the packed length. File-system caches can affect results. |
| bios_lz10, nitro_lz_total, fat_lz_total | BIOS decode only, then the relevant packed read plus decode. All bytes are verified outside the timers. Compare totals against raw for the same pair. |

The raster setups use 0, 16, 44, 48 or 72 bytes per visible line. The last
three exercise four DMA channels for affine, scroll, background and display
registers. The 48-byte case matches the single-screen racing register footprint.
The 72-byte case adds the wider tile 0 register range. The ARM7 is parked during the raster tests. There is no game logic,
tile conversion or sprite workload.

## Technical references

- [GBATEK display timings](https://mgba-emu.github.io/gbatek/#ds-display-dimensions--timings)
  gives the 263-line refresh with 192 visible lines. The 71 remaining lines
  span about 4.51 ms. See [NDS9 DMA](https://mgba-emu.github.io/gbatek/#nds9-dma)
  for HBlank transfer timing and [memory access times](https://mgba-emu.github.io/gbatek/#memory-access-times)
  for CPU and memory costs.
- [BlocksDS optimization guide](https://blocksds.skylyrac.net/docs/guides/optimization_guide/)
  recommends hardware for profiling. [TCM and cache](https://blocksds.skylyrac.net/tutorial/intermediate/tcm_and_cache/)
  and the [libnds DMA reference](https://blocksds.skylyrac.net/libnds/dma_8h.html)
  explain placement and visibility of CPU writes to DMA.
- [melonDS CP15 timing model](https://github.com/melonDS-emu/melonDS/blob/master/src/CP15.cpp)
  uses averaged timing for cached accesses in the interpreter version used here.
  This is why both the working set sweep and the live game profiles matter.
