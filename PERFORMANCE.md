# Performance on the original Nintendo DS

[Platform setup](README.md) · [Porting checklist](PORTING.md) · [Timing probe](diagnostics/README.md) · [melonDS runners](patches/melonDS/README.md)

**Budget about 16.715 ms per guest frame at 59.826 Hz, including the work outside the game loop.** Measure the original DS or DS Lite with 4 MiB of main RAM. Leave margin for busy scenes, interrupts and shared memory traffic. DSi, 3DS and expanded emulator memory are outside the target.

These measurements come from a single-screen, Mode 7 racing port with a DSP-1 cartridge and from synthetic DS probes. Physical captures were collected on December 11, 2026. Interpreter experiments continued through December 13. Several builds are represented. Compare rows **within the indicated pair or experiment**. The later emulator results have no corresponding new hardware run.

## Where to look first

| Symptom | First check | What to try |
| --- | --- | --- |
| Almost 60 VBlanks/s but the game crawls | Count completed guest frames and time each phase. Repeat with zero page loads and zero port syncs. | Check where the idle ARM7 executes. The largest hardware win here came from moving its empty queue check into local memory. |
| A native or inlined path executes fewer instructions but takes longer | Compare instruction fills, data fills, writebacks and total time on the same input. | Share repeated addressing and flag logic. Keep a compact executor where it reduces the active code footprint. |
| Only transitions hitch | Separate file lookup, read, decode, cache maintenance, SPC upload and first draw. | Index assets once. Preload needed pages before the scene. Batch only proven uploads. |
| Rendering occasionally breaks despite good average FPS | Check VBlank entry lines, deferred handlers and repeated DMA tables. | Keep the previous complete table usable until the next one is ready. Verify pixels and affine origins separately. |
| A build barely fits | Inspect the ARM9 map, peak heap, stack guards, pinned overlays and fixed buffers. | Move cold code and records out of RAM. Spend freed space on the measured bottleneck, then remeasure the linked image. |

## Measure the right clock

- One display refresh takes 560,190 ticks at 33,513,982 Hz. Of 263 scanlines, 192 are visible. The remaining 71 lines span about **4.51 ms**. IRQ latency and work already scheduled there reduce the usable blanking time.
- The synthetic probe stores its full timer rate in the CSV header. The game traces below use **523,656 ticks/s** (bus clock divided by 64). The interpreter uses ARM9 cycles at 67,027,964 Hz. Mixing these clocks can introduce a factor of 64 or 128.
- Compute guest FPS as completed guest intervals divided by elapsed emulated or device seconds. The host's wall-clock FPS describes emulator throughput. A first physical capture showed about **10.4 guest FPS while VBlank stayed near 59.7 Hz**.
- Report elapsed time and busy time separately. In a normal frame trace, busy ticks are game + scanout + preparation + finish − idle. The paired executor probe already removed idle from scanout. ROM, audio waits and interrupt handling can be nested inside those phases. Count them once.
- Record the binary and symbol-map hashes, effective flags, inputs, timer rate and frame boundaries. Use medians and p95 alongside the sustained mean. Keep hitches in the overall result and also report scene loads separately. An isolated 0.1 ms difference deserves a repeat. We used 2% (about 0.4 ms at 20 ms/frame) to screen changes, without treating that threshold as statistical confidence.

## Physical DS measurements

### Shared RAM and ARM7 polling

The ARM7 can steal memory bandwidth even when the audio queue never fills. Two complete synthetic captures gave ten trials per mode. The 8 KiB test performs 8,192 reads with 32-byte stride on ARM9. Acknowledgement time is per serial observe request, with no SPC cycles advanced.

| ARM7 activity | Median 8 KiB sweep (ms) | Median acknowledgement (µs) |
| --- | ---: | ---: |
| Sleeping | 4.87 | — |
| Original main-RAM polling loop | 25.01 | 56.0 |
| Local queue check before entering the pump | 5.55 | 39.4 |
| FIFO wakeup | — | 170.0 |

The [ARM7 entry](arm7/main.c) keeps its live wait loop in local memory and checks the producer index before entering the main-RAM pump. [The build](tools/build_arm7.sh) checks placement. Preserve the delay, queue ordering, timer interrupts and stack guard. Verify the sound-port responses and listen to actual output after a change. A FIFO wakeup trades polling traffic for latency.

These **separate physical playthroughs** used different inputs. The last two used the same ARM9 game image with different ARM7 waiting strategies. The columns show observed magnitude, with the synthetic tests above isolating contention.

| Racing measurement | Earlier ARM executor | Thumb executor | Thumb + local wait |
| --- | ---: | ---: | ---: |
| Unique gameplay frames | 719 | 453 | 1,039 |
| Mean busy (ms) | 105.38 | 86.99 | 35.17 |
| Game (ms) | 85.75 | 67.59 | 27.68 |
| Scanout (ms) | 11.09 | 10.90 | 4.99 |
| Preparation (ms) | 8.44 | 8.39 | 2.44 |
| Busy with no ROM reads, overlays or SPC syncs (ms) | 102.67 | 85.48 | 34.55 |
| Median in-game 8 KiB read test (ms) | 24.39 | 24.03 | 5.89 |
| Excluded load (s) | 7.65 | 7.096 | 4.427 |

The original 1 KiB read test took 1.33 ms on hardware. The original interpreter took 1.13 ms for **both** 1 and 8 KiB. The earlier ARM gameplay samples varied substantially even within one boot.

| Guest frames | Busy (ms) | Game (ms) | Samples in packed executor |
| --- | ---: | ---: | ---: |
| 1096–1137 | 98.18 | 78.60 | 39.5% |
| 1253–1294 | 98.93 | 79.51 | 41.8% |
| 1616–1651 | 113.91 | 94.65 | 39.3% |
| 1732–1766 | 117.34 | 97.26 | 36.4% |
| 1869–1902 | 119.46 | 99.24 | 39.6% |

After the local wait change, busy time had a median of 34.39 ms and p95 of 39.37 ms. ROM reads averaged 0.087 ms and SPC waits 0.031 ms per race frame, with zero overlay loads or queue-space stalls. In contrast, the 4.427 s transition included 27,989 SPC syncs taking 1.940 s. The earlier Thumb transition spent 2.240 s on 27,999 syncs. Optimize upload and steady playback separately. Use `SNESDS_SPC_BATCHING=off` as a control, then validate `upload` with the same driver and lockstep tests.

**What the emulator missed.** On the same 1,000 replay intervals the local wait reduced pump entries from 1,451,453 to 1,326 and ARM7 main-RAM instructions from 68,048,060 to 15,845,576. Timed interpreter busy time barely changed, from 30.242 to 30.237 ms. The report-only run took 16.327 ms. The command stream matched, but this comparison cannot verify mixed PCM or price bus arbitration.

### Tile-zero fill and native Thumb overlays

Two launches of the same instrumented cartridge replayed identical inputs. Each row covers 1,000 frames. Busy and phase columns are in **ms per frame**. FPS uses elapsed ticks. The final WRAM hash was `a6bca11d` in both boots. Hardware captured only the final hash, leaving intermediate pixels and audio unverified.

| Guest frames | Path | Game | Scanout | Prepare | Finish | Busy | FPS | Timed model busy |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1801–2800 | Fill off | 28.089 | 4.867 | 2.932 | 0.050 | 35.938 | 27.68 | 29.942 |
| 1801–2800 | Fill on | 28.090 | 4.863 | 3.888 | 0.051 | 36.892 | 26.97 | 30.836 |
| 3201–4200 | Packed | 29.002 | 4.842 | 2.923 | 0.052 | 36.818 | 27.02 | 30.596 |
| 3201–4200 | Native subset | 28.908 | 4.843 | 2.921 | 0.053 | 36.724 | 27.09 | 30.486 |

- **Tile zero** added 0.953 ms per frame across 112,114 filled lines, almost entirely in preparation. Both builds already used the wider DMA format. Budget the extra work before enabling `SNESDS_VIDEO_M7_TILE0` and verify the window masks.
- **Native subset** covered 335 records at 1,003 call sites. Each run made 93,445 selected calls. Three 24 KiB slots were pinned in advance, costing 21.94 ms and 21.49 ms to acquire. Neither timed window loaded a page. The native path saved 0.094 ms (0.25%) in this pair. This experiment covers a subset and provides little evidence for expanding all records.
- **Model error** was about 6.22 ms for packed code, with 5.55 ms in game execution. The device took 20.3% longer on this build. Applying that ratio to another build would be speculative. ROM and SPC time were already included at 0.008 and 0.033 ms per frame respectively.
- **Audio** recorded zero queue stalls and 1,000 DSP starvation entries in each window. Starvation means the mixer reached the end of produced SPC time. It tells us neither how many sample cache misses occurred nor whether the player heard a glitch. Verify that both CPU builds have tracing enabled before interpreting zeroes.

The paired capture and bank sweep below share CSV SHA-256 `f2e40271586c5409c504dac7414c91b714f440b2ad15e18e4075dac5c383a72c`. Game inputs, binaries and captures stay with the port.

### Executing and reading from VRAM

All 108 trials passed read-back, checksum and execution checks. Values are **median game timer ticks** across six trials per case. Multiply by 1,000 / 523,656 to convert to ms. Each execution case uses an add/return stream. Reads are 8,192 halfword accesses with 32-byte stride over the indicated pattern. G and I were mapped individually in LCD mode after the race.

| Pattern | Bytes | Execute main | Execute G | Execute I | Read main | Read G | Read I |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| ARM | 256 | 625.5 | 5,698 | 5,692 | 769 | 1,195 | 1,192 |
| ARM | 2,048 | 532 | 5,449 | 5,443.5 | 771.5 | 1,196.5 | 1,196.5 |
| ARM | 16,384 | 3,192 | 5,422.5 | 5,351.5 | 3,690 | 1,200.5 | 1,196 |
| Thumb | 256 | 569 | 2,729 | 2,711 | 769 | 1,269 | 1,201.5 |
| Thumb | 2,048 | 523.5 | 2,657.5 | 2,637 | 769.5 | 1,262.5 | 1,201 |
| Thumb | 16,384 | 1,598 | 2,643.5 | 2,711 | 3,704.5 | 1,206 | 1,192 |

Keep hot executable code in ITCM or cached main RAM. A large table with little reuse can be a good candidate for an otherwise idle G or I bank. Confirm the stride, access width and rendering ownership first. G may hold texture palettes. The 256 KiB ARM7 sample cache retained C and D throughout this experiment, so moving audio elsewhere remains untested here.

### Affine origins under memory load

One physical v3 [probe](diagnostics/README.md#affine-scanout) run and the
two timed interpreters used the same stock cartridge (SHA-256
`c30dc492a134384c52a5b11060749318e9e68dac50741ce70a274b2e54dd538c`).
The two interpreter files were byte-identical. All 1,775 transfer trials
passed readback and display-phase checks on the device. Each timing below
is a median of five runs, in microseconds per 16 KiB operation.

| Operation | Display and ARM7 load | Timed interpreter | Device |
|---|---|---:|---:|
| DMA fill register to map | VBlank, parked | 368.026 | 368.175 |
| DMA fill register to map | Raster, polling | 375.187 | 375.843 |
| Clean RAM to map, DMA | VBlank, parked | 388.614 | 389.121 |
| Clean RAM to map, DMA | Raster, parked | 395.208 | 393.149 |
| Clean RAM to map, DMA | VBlank, polling | 388.047 | 444.352 |
| Clean RAM to map, DMA | Raster, polling | 395.208 | 461.031 |
| Clean RAM to map, CPU | VBlank, parked | 679.269 | 676.434 |
| Clean RAM to map, CPU | Raster, polling | 691.115 | 780.242 |

The direct fill and quiet DMA medians were within 1%. The largest DMA
gap here was 16.7% when the source was main RAM and both CPUs were
active. For the 512-byte scalar word loop in VBlank, subtracting the same
loop in DTCM gave 17.19 µs on the DS and 17.22 µs in the interpreter.
A global VRAM wait-state increase would distort the controls. Keep source
reads, CPU loop cost and display contention separate when fitting a model.

The pixel checks found **34 repeated source rows across 20 of 176
captures** on hardware. The timed interpreters had no unexpected rows.
Both positive controls passed 16/16 on each system. In the deliberate
map swap, 15 of 16 hardware frames contained a row with both marker
generations. The other cases with unexpected errors had no changed map
markers.

| Case | Device frames flagged / 16 | Incorrect rows |
|---|---:|---:|
| Four raster channels plus ARM9 main RAM reads, no bulk copy | 10 | 20 |
| Three channels, SPC batch, same-map DMA and ARM9 reads | 9 | 13 |
| Three channels and same-map CPU copy | 1 | 1 |
| Normal restart, late restart, one repeat, normal upload, DMA spill and same-map DMA | 0 in each case | 0 |

All 20 first mismatches were in column zero with the previous Y code.
The eight two-row failures spanned 63 lines. Each of the three three-row
failures spanned 126 lines. Only the first and last bad positions were
recorded in v3. In eight of nine failing SPC trials the first bad row
came after the measured transfer ended. This implicates scanline timing
under load. The capture does not tell us which bus master or register
write was delayed. A completely different game-side issue could produce
a similar visual symptom.

### Affine stepping

The v3.1 probe varied the phase of the ARM7 timer while the
ARM9 streamed main RAM. The table counts repeated source Y rows across
16 synthetic captures per case on one physical DS. The timed 4 MiB
interpreter showed none. The phase sweep is designed to find failures
and cannot predict their frequency in a game.

| ARM7 and affine setup | Three channels | Four channels |
|---|---:|---:|
| Parked or polling without a timer | 0 in each case | Untested |
| Timer only | 21 | Untested |
| Polling and timer | 36 | 30 |
| Polling and timer, affine table in VRAM G | 2 | 0 |
| Polling and timer, automatic Y step | 0 | 0 |

Of 48 gaps between bad rows in the same capture, 46 were 63 lines and
two were 126 lines. Four periods of the 1 kHz timer span 62.98 lines.
This implicates the timer interrupt path under contention. Its dispatcher
fetches from main RAM and the callback updates a shared counter. These
controls cannot separate those effects. Keep the audio clock running.

The step test still had four incorrect pixels on one line in one
three-channel capture. The probe uses a constant Y step. The optional
[split renderer](PORTING.md) derives X and Y steps from successive
origins, since perspective can change both on every line. It reuses
the high halves of two existing DMA words. Staging the affine table in
VRAM G instead took an additional 274–305 µs per frame in the probe.

To test this on a port, keep automatic stepping enabled and compare with
and without [local ARM7 interrupt handling](PORTING.md#2-start-with-spc-on-arm7).
The [v3.2 scanout controls](diagnostics/README.md#interrupts-and-input)
separate the dispatcher from the per-tick update and check for a stale
matrix even when the origin is correct. The timed interpreter passed
all 496 captures, including all 16 injections of each known curve fault.
The matching physical DS capture also passed all 496 checks. Both
controls caught their deliberate faults. Even the loaded reference
showed zero unexpected rows. This run cannot rank the alternatives
for flicker. Its dispatcher variants both used local thread helpers.
The median cost of copying all 10,780 affine bytes into bank G in
`scan_curve_vram` was 290.49 µs on the DS.

### Compact affine transfers

The [step DMA option](PORTING.md) keeps a three-layer header above
one affine field. It moves the two matrix words on DMA 0, three window
words on DMA 1, one palette word on DMA 2 and an optional scroll word
on DMA 3. This reduces nine HBlank words to seven in the scrolling case.
The older path rewrites both absolute origins every row. The new path
sets them once in VBlank and advances by exactly representable steps.
It trades a source of late writes for sensitivity to any missed step.
Preserve the absolute path for discontinuities.

With fixed windows, retain four affine words per row. Only stage scroll
or display controls that change across lines. Constant controls are set
once from row zero. The active streams are contiguous in bank G and keep
both the repeated frame and the row-zero guard. With the standard 385
rows the transfer takes 6,160 bytes for affine alone, 7,700 with display,
12,320 with scroll or 13,860 with both. This reduces transfer traffic.
The maximum allocation stays the same and shares the palette workspace.

On one 4 MiB interpreter drive, all 359,200 visible field rows agreed
with their prepared matrices and origins in both paths. `Step` counts incremental
frames, `Z` counts split fields containing a zero horizontal vector,
`RAM` counts publications using a RAM source after missing the bank G
window, and `Late` counts deferred or overrun updates. The panel shows
the low decimal digits. Use the [rolling capture](diagnostics/MODE7.md)
for timing, staging errors, per-line values and actual display samples.

The new transfer path needs the split renderer. For two fields, tile-zero
fill or different window rules, start with a trace and test each option
separately. Local ARM7 dispatch, input timing and BRR filtering can be
tested independently of the affine layout.

### Missed scanline updates on hardware

Eleven markers on one device covered 1,560 distinct display interrupts.
The 1,551 usable tables contained no collapsed horizontal vectors,
unrepresentable origins or inconsistent steps. All 1,555 comparisons of
the matrix stream in bank G passed. However, six still-screen refreshes
ended with the field layer enabled where HBlank 191 should have restored
the header. The sampled picture moved down one line partway through the
field. In another scene, two consecutive refreshes with the same commit
and matrix differed at every sampled field pixel.

In a disposable interpreter, omitting a single HBlank DMA trigger at
line 50 reproduced one of the still-screen faults at all 640 sample points.
Omitting 24 triggers starting at line 27 matched 635 of 640 points from
another marked refresh, up from 102. These are fitted reproductions.
They show that missed transfers explain both patterns. The first log
cannot identify the bus master responsible, or establish the same cause
for every marker. Check the [end-of-scan controls](diagnostics/MODE7.md#checking-scanline-progress)
before assigning a frame-wide error to the affine arithmetic.

### Main RAM priority during Mode 7

On the same device, ten markers across two launches captured a comparison
alternating main RAM priority every eight display refreshes. These are
the sums of the final counters from each launch. A check tests the
control left by the end of a scan. It can miss a fault on a different
DMA channel.

| End-of-scan check | Misses with ARM7 priority | Misses with ARM9 priority |
|---|---:|---:|
| Display control | 9 / 649 | 0 / 660 |
| Window tag | 20 / 6,057 | 0 / 6,038 |
| Total | 29 / 6,706 | 0 / 6,698 |

Both settings had zero late affine interrupt entries. The saved windows
covered 243,796 active rows with no collapsed vectors, origin overflows
or inconsistent steps. Three window tags showed delays of one to three
lines. This implicates shared memory contention. It cannot identify a
particular ARM7 routine or establish that every channel finished on time.

The hardware renderer now gives ARM9 priority while displaying a Mode 7
frame. Other scenes retain their prior setting. Test an uninterrupted
race or equivalent long scene with the normal mixer and input active.
The alternating test covers short bursts. Use the
[capture comparison](diagnostics/MODE7.md#checking-scanline-progress)
to investigate regressions and `SNESDS_VIDEO_M7_KEEP_PRIORITY=1` to
retain the platform setting.

### Timing the start of VBlank

In v3.1 all 20 nonempty `raster_arm` trials entered at line 192 and
finished at 197 on the DS. In melonDS they finished at 192. Median
elapsed times ranged from 315–322 µs on the DS and 4–11 µs in the
interpreter. Even one of five empty controls took 262 µs on hardware.
The timer covers the interval after waking from a VBlank wait, including
any interruption. ARM7 input handling also runs at VBlank.

With the v3.2 probe, delaying the ARM7 SDK input send until line 224
removed almost all of the measured delay at VBlank entry on the device.
These are medians in µs across eight trials per mode. Publication includes
two KiB of DMA uploads plus the raster restart in the ARM9 VBlank handler.

| Dispatcher and counter | Input | DS upload | DS restart | DS publication | Interpreter publication |
|---|---|---:|---:|---:|---:|
| Shared | 192 | 308.60 | 7.83 | 316.82 | 49.98 |
| Local | 192 | 303.40 | 7.49 | 311.01 | 50.55 |
| Local | 224 | 45.79 | 7.83 | 53.46 | 50.55 |
| Local | Off | 46.29 | 7.25 | 53.58 | 49.98 |

The ARM7 still spent about 251 µs per send at line 224. The ARM9
read test ending at line 192 dropped from 814.50 to 520.59 µs. At
224 the median went from 511.31 to 513.25 µs, with a maximum of
604.91 µs in the delayed case. This measures overlap with specific
workloads. The later send can compete with other work. Do not count
the differences in the read and publication tests as separate gains
or infer a fixed speedup for an entire frame.

The separate three-channel stop and restart at line 199 (`scan_fresh`)
took 9.88 µs on hardware and 8.56 µs in the interpreter. At line 258
the medians were 9.85 and 8.00 µs. The workloads and interrupt contexts
differ. Measure the game's actual entry, upload and restart boundaries
before charging an extra 0.31 ms per frame. The display period itself
agreed within 1 µs at 16.715 ms. With ARM7 polling in VBlank, a 1 KiB
OAM DMA took 18.95 versus 17.40 µs and a 512-byte palette DMA took
14.59 versus 13.46 µs. Price each transfer at its own size and load.

## Interpreter calibration and limits

The [optional patches](patches/melonDS/README.md) add an interpreter timing model. Each cache line is 32 bytes, with four ways per set. The 8 KiB instruction cache has 64 sets and the 4 KiB data cache has 32. That gives 256 instruction lines and 128 data lines. The model tracks CP15 cacheability, maintenance, replacement and dirty line halves. See the [technical references](diagnostics/README.md#technical-references) for the hardware background.

### Calibration data

All entries are **microseconds per synthetic test**. The first three numeric columns are the archived calibration comparison. The last column repeats the timed measurement with the extracted patch and v2 cartridge, rounded to whole microseconds. The cases used to fit a model cannot independently validate it.

| Work | Physical DS | Original interpreter | Timed during calibration | Timed v2 retest |
| --- | ---: | ---: | ---: | ---: |
| ARM, 256 B body | 1,168 | 1,513 | 1,122 | 1,123 |
| ARM, 16 KiB body | 4,914 | 1,227 | 4,972 | 4,896 |
| Thumb, 16 KiB body | 2,542 | 613 | 2,539 | 2,543 |
| 1 KiB reads, 32 B stride | 1,956 | 2,201 | 1,956 | 1,964 |
| 16 KiB reads, 32 B stride | 11,155 | 2,201 | 11,187 | 11,230 |
| 24 KiB copy | 996 | 288 | 988 | 966 |
| 24 KiB cache clean | 127 | 81 | 127 | 127 |
| 24 KiB page publish | 1,321 | 449 | 1,262 | 1,241 |

A publish test measures copying and making code visible. Do not add the individual copy and clean times to the total. Storage reads and decompression are separate. The original timing CSV is unavailable for the other device rows. [Reproduce them](#reproduce-the-measurements) for the specific flashcart and toolchain being evaluated.

The default model adds effective refill charges of 38 ARM9 cycles for ARM instructions, 30 for Thumb and 38 for cached data reads. A dirty writeback costs 20 cycles for one dirty half or 32 for both. These coefficients include overlap with existing interpreter charges. They are fitted approximations. The model holds tags without cache contents. It cannot detect stale DMA data, prove that newly loaded code is visible or faithfully model competing ARM7, ARM9, DMA and display requests. Verify synchronization and hardware output independently.

### How much do misses matter?

The same 4 MiB image and inputs ran for 5,808 guest intervals, boundaries 1500–7308. We varied only the incremental charges in `--arm9-costs I:D:WB`. All cases retained tag updates, maintenance, instruction issue costs and the actual guest work.

| Percent retained | Mean elapsed (ms) | Charged CPU (ms) | VBlank wait (ms) | Guest FPS |
| --- | ---: | ---: | ---: | ---: |
| `100:100:100` | 20.332 | 19.979 | 0.136 | 49.18 |
| `100:100:0` | 20.129 | 19.770 | 0.146 | 49.67 |
| `50:100:100` | 18.572 | 18.124 | 0.247 | 53.84 |
| `100:50:50` | 18.997 | 18.557 | 0.240 | 52.64 |
| `50:50:50` | 17.153 | 16.703 | 0.276 | 58.29 |
| `0:100:100` | 16.873 | 16.285 | 0.441 | 59.26 |
| `100:0:0` | 17.564 | 17.138 | 0.236 | 56.93 |
| `0:0:0` | 16.715 | 13.685 | 2.961 | 59.83 |

Wait time can overlap charged CPU time. As execution speeds up, more time goes into pacing. These runs measure **sensitivity**. They do not establish how many real misses a different compiler or layout could avoid.

In a separate LRU simulation of one fixed 1,000-frame access stream, allowing a line to occupy any slot at the same capacity reduced instruction misses from 7,063 to 6,048 per frame and data read misses from 4,285 to 3,646. Roughly 85% remained. Try shrinking the code and data touched between reuses before spending days tuning alignment. A large function does not enter cache all at once. Execution fetches the lines it reaches, including branch targets.

## Code generation and placement

### Shrink the active code and data together

The first physical sampler found 2,012 of 5,120 interrupted PCs in an 89,432-byte packed executor. Those hits spanned 608 distinct lines. The busiest contiguous 8 KiB held only 853 hits. These samples estimate where execution spent time. They cannot count exact hardware misses.

- **Compare ARM and Thumb per component.** In a timed 1,000-frame window, switching the executor from ARM `-O2` to Thumb `-Os` reduced its size to 45,776 bytes and freed 43,520 linked main-RAM bytes. Instruction misses fell from 21,684 to 15,662 per frame. Data read misses rose from 7,063 to 7,290. Busy time still improved from 32.208 to 29.795 ms.
- **Price the code displaced from ITCM.** The [32 KiB ITCM and 16 KiB DTCM](arm9/ds_arm9_4mb.mem) are shared budgets. In one experiment, sharing status updates across 282 sites saved 9,056 main-RAM bytes for 264 ITCM bytes. The run moved from 29.793 to 29.177 ms. Moving 94 handlers into ITCM and scanout out reduced instruction misses again, from 14,549 to 13,235, but took 30.088 ms. Measure every displaced path.
- **Check whole-frame gains.** Shared addressing shrank the code covering 90% of profiled steps by 4 KiB. Modeled instruction misses fell 10.7% while ARM9 steps rose 0.76%. The race went from 20.332 to 20.032 ms. Constructing more literals added 25,184 linked bytes and moved the mean to 20.092 ms. A later change recovered 37,504 bytes with little timing improvement. Memory can be useful even when FPS is flat.
- **Look past dispatch counts.** In one 1,000-frame model profile, CPU state transfers took 1.395 ms/frame, arithmetic feeding status stores 0.718 ms, packed index reads 0.530 ms, dispatch lookup and indirect transfer 0.697 ms, WRAM address setup 0.259 ms and the remaining shared address helper 0.139 ms. These are costs in that generated image. Removing an operation can change register allocation, spills and locality elsewhere.

### Choose ITCM from profiles

[`fit --train`](TOOLS.md#itcm-from-execution-profiles) fills ITCM by measured fill
cycles for each byte. A prototype of the same model gave these changes in modeled ARM9
cycles per guest frame. All of them come from the emulator's cache model. None is
confirmed on hardware.

| Port | Estimate | Linked | Linked, layout held |
| --- | --- | --- | --- |
| List port, training route | -6.4% | -7.4% | -8.0% |
| The same, two other windows | -6.3% to -6.4% | -7.1% to -7.2% | -7.6% to -7.9% |
| Second list port, training route | -6.8% | -7.1% | -8.0% |
| The same, route not trained on | -6.0% | -7.3% | -8.1% |
| Third list port, trained on rotation images | | -7.3% to -8.6% | |
| Port with source attributes | -1.6% | -2.0% to -3.0% | |

`fit` is more careful than the prototype: it takes the smallest saving of all images,
and its estimates for the first two ports are 6.0% and 6.3%, with room for linker stubs. Its sets have not been
measured yet. They overlap the prototype's by more than 90%.

- **Validate on a route that was not trained on.** A set can fit one scene. Compare
  guest state and pixels as well as time.
- **Expect the estimate to be off.** It leaves out conflicts between the code that stays.
  A small predicted gain can disappear in the new layout.
- **Train again after a compiler or runtime change.** The list names promoted bodies, and
  one that changed size or name has no measured saving.

### Compare packed execution with native code at the same memory size

Compact records store operands and select shared handlers for translated operations. Native routines can eliminate some dispatch and operand loads by embedding work directly. A larger active set of instruction lines can erase the benefit. Native overlays, compact records and ROM pages are three separate memory decisions. Count their loads separately.

These timed interpreter results cover the same single-screen race, including hitches, with JIT, frame skip, tile-zero fill and guest tracing disabled. Each strategy matched the recorded WRAM and ordered screen checks through the tested finish. The 32 MiB controls changed addresses, branch reach and ITCM placement relative to stock. Compare the expanded rows **with one another**.

| RAM | Code | ROM | Mean (ms) | p95 (ms) | Guest FPS | I misses/frame in profile |
| --- | --- | --- | ---: | ---: | ---: | ---: |
| 4 MiB | Retained mixed build | Streamed | 20.067 | 21.621 | 49.83 | 6,832 |
| 32 MiB | Mixed | Streamed | 21.555 | 23.028 | 46.39 | 8,262 |
| 32 MiB | Mixed | Resident | 21.609 | 23.034 | 46.28 | 8,231 |
| 32 MiB | Native | Streamed | 23.379 | 25.140 | 42.77 | 14,584 |
| 32 MiB | Native | Resident | 23.363 | 25.027 | 42.80 | 14,474 |

Across the 1,000 profiled guest frames, native streaming cut ARM9 steps from 568,496 to 538,408 (5.3%). Instruction refill charges rose from 4.235 to 7.264 ms per frame. The full race took 1.824 ms longer per frame. Making the ROM resident changed the mean by at most 0.054 ms in these controls. The stock build loaded zero code pages during the race. The device cost of a physical flashcart read still needs a device measurement.

The retained stock run still needed about **3.35 ms at the mean and 4.91 ms at p95** to match the display period before adding any hardware margin. This figure describes a measured build and route. It is not a performance guarantee for a new port.

## Storage, raster timing and correctness

1. **Use the linker's actual limits.** The stock layout reserves memory for ARM7, audio, tile staging, the game stack, boot data and caches. The full 4 MiB is never available for code. Keep generated dispatch targets reachable across page changes. Check pinned depth, the largest linked image and the highest observed stack and heap use. One configuration fit a 24,352-byte image into a 24,576-byte slot with just 224 bytes to spare.
2. **Measure every step of a miss.** The [indexed page archive](PORTING.md#4-fit-and-validate-retail-memory) cut lookup from 6.4 ms to 0.2 ms in an interpreter experiment with 1,728 images. This concerns lookup only. For BIOS LZ10, compare the total compressed read plus decode against the raw read at equal decoded size. Include any staging copy, cache maintenance and destination restrictions. Benchmark FAT and NitroFS separately.
3. **Protect scanout under stalls.** The probe varies HBlank data from 0 to 72 bytes per line. The 48-byte case corresponds to the racing setup and 72 bytes to the wider fill path. Check the repeat frame and register samples. In one physical run all 2,546 valid layer-control samples matched, yet two handler gaps lasted 28.18 and 41.15 ms. Later, three of 2,129 VBlanks were deferred and one of 2,649 valid samples disagreed on display control during a late entry at line 77. None of those three deferrals coincided with a ROM or code load. The captures lack the DMA source cursor and affine origins. They identify a place to instrument, without proving the cause of a visual glitch.
4. **Validate before ranking.** Use static IR facts to choose candidate regions. Reserve replays for verification and measurement. Compare WRAM at guest boundaries, ordered screen states, visible transitions and audio independently. Check indirect dispatch and rare transitions outside the benchmark. Keep tracing and experimental flags identical across comparisons.

## Reproduce the measurements

### Synthetic timings on any port

Build the [ROM-free timing probe](diagnostics/README.md) once and use that same file for both systems. Save the original card CSV before another run. A full v3.1 capture contains 3,520 timing rows when FAT and NitroFS are available. The helper selects the last complete block, reports errors and excludes flagged timings. Archive each run separately to combine trials across boots.

From the platform root, set `card` to the mounted flashcart and `reference` to the capture exported with the [patched stock interpreter](patches/melonDS/README.md#2-capture-a-reference).

```sh
card=/path/to/mounted/card
reference=/path/to/timing-stock/files/snesds-timing.csv
sh tools/snesds compare --summary "$card/snesds-timing.csv" > device.csv
sh tools/snesds compare --arm7 "$card/snesds-timing.csv" > contention.csv
sh tools/snesds compare "$reference" "$card/snesds-timing.csv" > comparison.csv
sh tools/snesds compare --video "$reference" "$card/snesds-timing.csv" > transfers.csv
sh tools/snesds compare --scan "$card/snesds-timing.csv" > scanout.csv
```

| Question | Rows to compare |
| --- | --- |
| Is the device sensitive to the instruction or data footprint? | `arm`, `thumb`, `itcm`, `main_read` and `dtcm_read` at equal sizes, counts and strides. |
| Where does page loading spend time? | `fat_raw` and `nitro_raw` against the matching `*_packed`, `bios_lz10` and `*_lz_total`. Also inspect `fat_write_close` and `page_publish`. |
| Should the CPU or DMA write VRAM? | Compare `video_map_cpu`, `video_map_dma` and `video_map_flush_dma` under the same [display load](diagnostics/README.md#video-transfers). Include cache maintenance once. Compare `video_scatter_*` with a contiguous upload of equal total bytes. |
| Are map changes or missed affine origins visible? | [Pixel captures](diagnostics/README.md#affine-scanout) separate the old/new map boundary from repeated Y and horizontal errors. Check both positive controls. |
| Does per-line DMA interfere with scanout? | `refresh`, `blank`, `raster_arm`, `raster_lines`, `raster_repeat` and `raster_reads`. The last is µs per 1,000 reads. |
| Is audio waiting on the bus or a reply? | `bus_trace` and `bus_spc` across modes, then `ipc_ack`, `ipc_total`, `ipc_publish`, `ipc_wait`, `ipc_tail` and `a7_pump`. See the [mode IDs](diagnostics/README.md#arm7-contention-and-spc-transport). |

### A game-specific comparison

The race figures and G/I execution sweep used a separate instrumented game build. The synthetic probe does not contain a game or replay. For a new port, use the paged or shadow ROM backend and add `-DSNESDS_HW_TRACE=1` to `SNESDS_CFLAGS`. Follow the [trace configuration guide](diagnostics/README.md#arm7-contention-and-spc-transport) to enable the latest guest PC in `SNESDS_RUNTIME_DEFS` or omit it with `-DSNESDS_HW_TRACE_NO_PC=1` in `SNESDS_CFLAGS`. Rebuild the core and both processors.

Press **L + R + Select** to append a report to `snesds-hw-trace.csv` beside the cartridge when possible, otherwise at the card root. Export several steady windows. Discard duplicate frame records and separate the intervals spent writing reports.

To repeat a placement experiment, keep the executable and input fixed, switch one behavior between boots, preload the same pages in both runs and count loads during the window. For a bank sweep, release the test pages first, confirm bank ownership and permissions, then verify write-back, checksums and execution results before accepting any timing. Use the [guest boundary profiler](patches/melonDS/README.md#profile-a-game) for rapid iteration and rerun significant changes on a physical 4 MiB DS.
