# Tracing sound commands across ARM9 and ARM7

Use this trace when two replays with the same game inputs first differ near a sound command. It follows scalar CPU writes to ports 0–3 ($2140–$2143) through the ARM7 queue, the input latch, the first SPC700 read and a matching output. It works with synchronous, relaxed and early replies. It leaves the selected transport and audio timing rules in place.

## Capture a short window

1. Append these defines after the game's build script sets `SNESDS_CFLAGS`, then rebuild both CPUs. The shared ARM7 build forwards the enable switch. A custom ARM7 build must also set `-DSNESDS_APU_RECEIPTS=1`.

   ```sh
   export SNESDS_CFLAGS="${SNESDS_CFLAGS:-} -DSNESDS_APU_RECEIPTS=1 -DSNESDS_APU_RECEIPTS_FROM=2108 -DSNESDS_APU_RECEIPTS_TO=2124 -DSNESDS_APU_RECEIPTS_MASK=8"
   ```

   The example records port 3 in guest frames 2108 through 2124 inclusive. The default window starts at frame zero and includes all four ports. Set bit `p` in the mask for port `p`. Frames use the zero-based index going into the game update. Frame zero includes boot traffic before the first update.

2. Use the same replay, save and inputs on each build. Run beyond the window so the SPC can consume pending writes. With the headless runner, add `--dump 0x0235f000:4096:receipts.bin` for a stock 4 MiB build. For the expanded 32 MiB layout the ARM9 address is `0x0c29f000` (ARM7 alias `0x0229f000`). The trace makes no filesystem writes in the cartridge.

3. Decode the stopped machine's RAM dump from the library directory.

   ```sh
   tools/snesds apu-receipts receipts.bin > receipts.csv
   ```

   The decoder checks both processors' signatures, ring positions and bytes. Counts go to stderr. There are 63 slots. Overflow keeps the first 63 entries, prints the dropped count and exits nonzero. Narrow the frame range or port mask before comparing. Writes outside the filter still reach the sound driver and can replace pending values.

## Interpret a row

Every selected scalar write gets its own ticket, including repeated bytes. Tickets correlate rows **within one run**. Compare the ordered sequence of frames, ports and values between runs before comparing receipt times. A changed number of polling messages can move the ring position without changing the command.

| Column or status | Meaning |
|---|---|
| `ring_end` | 32-bit ring position just after the three words of this message. Wrap is valid. |
| `write_tick9`, `target_sample` | ARM9 staged the command at this timer tick and requested this 64-bit sample deadline. |
| `pending` | No ARM7 queue receipt yet. The message may still be staged on ARM9. |
| `queued_tick7` | ARM7 took the command from the ring. The SPC may still see the old byte. |
| `applied_spc` | SPC cycle when the command became visible on the input latch. `forced` marks an early application because the ARM7 queue filled. |
| `read_tick7`, `read_spc` | ARM7 timer and SPC opcode cycle of the first driver read of this write. Subsequent polls leave these fields alone. |
| `match_spc` | First same-port output equal to the input after that read. `proven` means the existing early-echo proof also recognized the copy. A match alone may be a coincidence. |
| `replaced`, `cleared` | A newer value, reset, upload or latch clear ended tracking before a match. An empty read field means the driver did not read that write before the change. |
| `computed` | The accelerated multi-byte IPL upload took over. Per-byte timing is unavailable for this row. |

Empty times denote missing observations. Zero is a valid timer value. ARM9 and ARM7 timers each run at about 523,656 ticks per second with independent start times. Compare differences on the **same CPU**, such as `read_tick7 - queued_tick7`, modulo 2³². The ARM9 timer can be stopped during boot. SPC cycle columns use the low 32 bits and restart on an APU reset. One sample spans 32 SPC cycles.

A first read confirms the driver saw a byte. It does not prove that a sound played, that an echo was observed on ARM9, or that two PCM streams match. Packet uploads are counted separately as `packet_requests` because they generate their individual writes on ARM7. Use the packet tests for upload timing. Tracing itself costs time and can shift scheduling. Use regular builds for performance measurements.

## Implementation and tests

The diagnostic uses the last 4 KiB before the shared ARM7 private region. In the two stock ring layouts the page starts at the same address. A custom memory layout must leave that page unused. The ARM9 initializes the page before publishing the shared header. Each CPU subsequently owns separate cache lines. Bits 10–15 of the existing PORT word carry the ticket, independently of the echo proof number. No extra ring messages, synchronous waits or persistent saves are added. To preserve the ARM7 stack reserve, trace builds move the occasional SPC program-counter swap check into main RAM alongside the logging code. The default build keeps the original placement and omits this instrumentation.

```sh
sh tools/spc7_ports_test.sh
CFLAGS=-DSNESDS_APU_RECEIPTS=1 sh tools/spc7_packets_test.sh
go test ./cmd/snesds -run '^TestAPUReceipts$'
```
