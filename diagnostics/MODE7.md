# Capturing an intermittent Mode 7 fault

A single frame can disappear before anyone can press a button. The original
4 MiB DS hardware renderer can keep a short ring of scanline records in
memory. Each manual marker appends the recent history to `snesds-m7.bin`.
There is no trace file traffic until a marker is requested.

## Build and record

1. Add `-DSNESDS_M7_CAPTURE=1` to `SNESDS_CFLAGS` for the shared build.
   Rebuild **both** CPUs. The standard ARM7 build script forwards the switch.
   It reserves VRAM C for the PCM cache (128 KiB) and gives D to the DS
   display capture unit. This needs stock RAM, single-screen hardware
   backgrounds and no compositor using D.
2. Check RAM before running. The default 150 records use 710,400 bytes
   plus a 1 KiB write buffer. Set `-DSNESDS_M7_HISTORY=N` to adjust the
   history. Allow space for the entire live heap and filesystem buffers.
3. Tap **L + R + Select** after a fault. If X is free, add
   `-DSNESDS_M7_CAPTURE_X=1` to reserve **X** as a separate one-button
   trigger. Release before marking another event. On a stock screen the
   status changes from Writing to Saved with the marker number. Saving
   can stall the game and audio. A failed append leaves older records in
   place. Wait for Saved before powering down.
4. Note the marker number and scene. Copy the one binary log from beside
   the cartridge, or the card root when no usable launch path was supplied.
   Each full marker adds 808,744 bytes including a 256 × 192 RGB555 image
   of the screen at the marker when available. Numbering restarts on boot.
   The decoder numbers all complete captures in file order as well.

The diagnostic runs extra work in VBlank and can affect the timing of the
problem. Use the regular build for throughput and sound comparisons.

## Checking scanline progress

At VBlank entry the previous HBlank stream should have installed row zero.
For a changing display enable, `end_control=display` compares the readable
layer and mode bits with row zero. For the compact split, OBJ windows are
disabled. Six otherwise unused bits of the OBJ window mask carry a tag in
the existing DMA 1 stream. `end_control=window` compares WINOUT with
`3f17`. The low bits describe the header. Tag 63 means row zero was
installed. Tags 1–61 give the number of missing transfers assuming a single
forward sweep. Tag 62 is saturated. A zero tag is inconclusive. This tests
a companion channel, without reading back DMA 0 or its internal cursor.

Normal and capture builds give ARM9 main RAM priority during affine
scenes. Only bit 15 of [EXMEMCNT](https://mgba-emu.github.io/gbatek/#ds-memory-control---cartridges-and-main-ram)
changes. The renderer restores the previous priority on scene exit and
while writing a marker. The first scan after a write may therefore log
the previous priority. `priority` records the actual setting at IRQ entry.

For a hardware comparison, add `-DSNESDS_M7_CAPTURE_AB=1` to the capture
build. This alternates priority every eight display interrupts. To leave
the register untouched instead, set `-DSNESDS_VIDEO_M7_KEEP_PRIORITY=1`.
These switches are mutually exclusive. Check sustained audio and input
on the regular build as well. See the [hardware results](../PERFORMANCE.md#main-ram-priority-during-mode-7).

- `fixed7` and `fixed9` count eligible display checks under each CPU's
  priority. `split7` and `split9` do the same for the window tag. Each
  `_misses` column counts failures. Compare fractions within one layout.
- `held7/9` count repeated commits. `late7/9` count affine entries outside
  lines 192–199, which are excluded from the end checks. A late publication
  can also occur after a timely entry.
- These totals accumulate across the session. Take the last row before
  power-off instead of adding overlapping marker windows. A marker during
  smooth gameplay is useful even if no flashes occur. The interpreter
  validates the tag with injected gaps. It cannot rank bus priority on DS.

## Decode

From the platform root, use a new image directory on each invocation.

```sh
sh tools/snesds m7-report --images markers snesds-m7.bin > frames.csv
sh tools/snesds m7-report --rows snesds-m7.bin > lines.csv
```

- `capture` counts complete appends. `marker` is the in-game number.
  `frames_before=0` is the last record before the marker. Look backward
  from there. At 60 Hz the default history covers about 2.5 seconds.
- Each record describes the scan just completed. `commit` identifies the
  presented game frame. Repeated commits across VBlanks indicate a held
  picture. Entry, publication and exit are DS line numbers for the following
  update. Times are in 523,656 Hz ticks. The DMA mask is sampled at IRQ
  entry. DMA, display, BG3, brightness and held keys are hexadecimal.
- `layout` is 0 for the normal path, 192 for constant windows with
  absolute origins, or the first field row for incremental DMA. Bounds
  are [first,end). The middle-row direction is atan2(PC,PA) in degrees,
  wrapping at ±180°. A single zero component is normal for an axis-aligned
  view. Look for both zero, a jump in the scale range, origins outside
  signed 28 bits, or an encoded step missing its next origin.
- `staged_errors` counts matrix words different from the prepared stream
  in bank G before rearming. Only interpret this when flag 256 is set.
  The table records are intended values. There is no readback of the
  internal per-pixel affine accumulator.
- `--rows` includes signed PA/PB/PC/PD and X/Y in units of 1/256 texel.
  The four sampled columns are **actual DS display capture** at x = 0,
  80, 160 and 240, before master brightness. They can include sprites,
  windows or blends. A narrow glitch may miss all four columns. The
  full image records the scene at the button press.

Flag bits are additive.

| Bit | Meaning |
| ---: | --- |
| 1 | Affine display |
| 2 | Incremental origin DMA |
| 4 | Bank G used |
| 8 | Update waiting at IRQ entry |
| 16 | Hardware pixels available |
| 32 | Next frame committed |
| 64 | Late IRQ or deferred update |
| 128 | Matrix history available |
| 256 | Bank G comparison completed |
| 512 | Insufficient time to sample safely |
| 1024 | Windowed header and affine field |
| 2048 | Diagnostic RAM priority comparison enabled |

A block starts with `M7DSLOG1`, then six little-endian 32-bit words for
record size, count, marker, first VBlank, trigger keys and image byte
count. Original frames use 4,672 bytes. The 4,736-byte stride adds a
64-byte probe after the rows. The decoder accepts both in one file and
leaves missing fields empty. A block ends with `M7ND` and the marker number.
The decoder skips
incomplete appends and reports skipped bytes. The layout is defined in
[the firmware header](../arm9/m7_capture.h).
