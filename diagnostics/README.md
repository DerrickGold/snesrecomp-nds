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
change CPU speed, storage access or interrupt handling. Leave the lid open. Wait for **Saved to card root**. The top screen
stays blank during the synthetic raster tests. The console is on the bottom.

Each run appends a block to `snesds-timing.csv` at the root. A repeats all tests.
The write test creates a free `sdprNNNN.tmp` file at the root and removes that
file on completion. A block ends with `# end`. With both NitroFS and writable
FAT available, expect 1,441 rows in v2 (511 in v1). Keep flagged rows for diagnosis. The flags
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

## ARM7 contention and SPC transport

The v2 cartridge retains the original seven CSV columns and v1 file marker for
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
live-port game entry now uses the strategy in mode 6. Its wait function runs
from ARM7 local memory and compares the producer index with the last consumed
index. Non-live games still wait for VBlank. In hardware trace builds, enable
`-DSNESDS_HW_TRACE=1` in `SNESDS_CFLAGS` for both builds. The ARM7 script forwards
the shared switch so the ARM9 can report DSP starvation events. The trace reads
ROM load counts from the paged or shadow ROM backend. To include the guest PC,
append `-DSNESRECOMP_BLOCK_TRACE_MODE=SNESRECOMP_BLOCK_TRACE_LATEST` to
`SNESDS_RUNTIME_DEFS` for the core and ARM9. To omit it, pass
`-DSNESDS_HW_TRACE_NO_PC=1` in `SNESDS_CFLAGS`.

Compare 1 with 2 for an active ARM7 with no shared polling. Compare 3 with
4 for timer cost, 4 with 5 for the empty pump, and 5 with 6 for instruction
placement. Faster polling can itself increase data traffic. Check the loop
rate as well as ARM9 timings. Mode 7 measures the trade with wake latency.
All modes keep input and system interrupts. Diagnostic code uses the shared
SPC interpreter and DSP with a silent synthetic program. To respect the stock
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
Five trials cover each configuration except the single FAT write and close.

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
