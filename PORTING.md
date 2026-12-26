# Porting a statically recompiled SNES game to Nintendo DS

Target the original Nintendo DS and DS Lite with **4 MiB** of main RAM.
Check the [hardware compatibility matrix](COMPATIBILITY.md) against the modes and effects the game uses. See the [setup guide](README.md) for dependencies, the [Go CLI guide](TOOLS.md) for build commands and the [performance guide](PERFORMANCE.md) for hardware measurements.

Use the shared recompiler, runtime, and `snesds` platform code. Keep ROM-specific
configuration, input, interrupt entry points, and optional sound-driver shortcuts
in the game adapter.

## Memory layout

**The default is retail 4 MiB.** Choose the layout
before sourcing `tools/env.sh`. Use that environment and `SNESDS_RUNTIME_DEFS`
for the game core, ARM9, ARM7 and packaging. Rebuild all of them when switching.
Older wrappers that relied on the previous expanded default need an explicit
`export SNESDS_STOCK_RAM=0` to keep using the debug layout.

| `SNESDS_STOCK_RAM` | Target | ARM9 main memory origin | ARM7 program |
| --- | --- | --- | --- |
| Unset or `1` | Retail 4 MiB | `0x02000000` | `build/arm7-stock/arm7.elf` |
| `0` | Expanded 32 MiB emulator | `0x0D000000` | `build/arm7/arm7.elf` |

Both ARM7 programs load at `0x02380000`. The retail link limits the image to
64 KiB. Check `build/game/game.map` and the matching ARM7 map before testing a
flashcart. The [timing probe](diagnostics/README.md) always builds for retail.

### Reserving space alongside the stock ROM pager

For a paged stock build, set `SNESDS_ROM_PRIMARY_BYTES` or
`SNESDS_ROM_SECONDARY_BYTES` in the ARM9 compile definitions to limit how
much of each fixed RAM region the pager can use. Each override must fit
its region in whole pages. At least one page must remain across the two
regions. Unset values preserve the original capacity. The bases stay fixed.
The port owns any data it puts after the last usable page. [Slots of code
pages](TOOLS.md#slots-of-code-pages) there need `SNESDS_CODE_AREA`. Share the same
definitions with game code that calculates these addresses and check the
bounds at compile time. Rebuild the adapter and game together.

### Reporting boot progress

With `SNESDS_HAS_LOADING_CALLBACKS`, a port can set any of three optional
`SnesDsGame` callbacks. ARM9 calls `loading_begin()` after video and stats
initialization. During ROM verification, `loading_rom(bytes)` receives the
cumulative byte count after each block, including a short final block.
Paths that skip verification have no progress calls. Keep callbacks short
and throttle redraws in the port. The adapter calls `loading_end(1)` after
successful boot or `loading_end(0)` on handled startup errors. Keep the
error message visible when cleaning up. Run `sh tools/rom_options_test.sh`
to check cache boundaries and ROM verification with and without callbacks.

## 1. Establish the reference

- Identify the region, revision, mapper, and headerless ROM hash. Save the
  compiler revision, bank configurations, and ordered dispatch observations.
  Reuse a working native-host build and its replay inputs when available.
- Record a boot checkpoint, title or menu checkpoint, first gameplay checkpoint,
  and one transition. Save the exact SNES frame, WRAM, pixels, and sound evidence.
  Add routes that exercise known hardware features and hidden code entries.
- Pass `--compact-code` to `v2regen regen` in the NDS build script. Keep
  the same ROM, bank configuration, and dispatch inputs as the reference.
  Save the generator command and check the build log for `compact code enabled`.
  Record variant counts and diagnostics for unresolved dispatch or decode limits.
  Run the replay checkpoints against the compact output.

## 2. Start with SPC on ARM7

- Build the shared ARM7 SPC700 and audio pipeline with the first cartridge.
  For a new or unknown driver, set `SnesDsGame.spc_live_ports` to ask the
  actual ARM7 SPC to answer CPU reads. The ring sends cycle advances and port
  writes in order. It only waives the port-write dwell after the SPC ran an
  acknowledged transaction and the CPU observed its echo.
- The experimental master-clock transport requires a matching runtime
  with `port_at`, `run_at`, `stable_at` and the SPC access, poll and DSP
  envelope headers. For a live-port program using those APIs, append
  `-DSNESDS_APU_ORDERED=1` to `SNESDS_CFLAGS` and rebuild both processors.
  `tools/build_arm7.sh` forwards that switch. The ordinary shared header and
  queues remain unchanged by default. An empty port observation checks the
  ordered reply version and size during setup. A mismatched firmware leaves
  the ordered hooks unset, so `apu_advanceMaster` refuses the operation.
  Use one transport from reset. An unsupported DSP read stops the ordered
  stream. Check the result of every access and reset or replay from known
  state after a refusal. Recheck the ARM7 link and stack gap for any
  feature combination. To compare both ends on the host run
  `CFLAGS=-DSNESDS_APU_ORDERED=1 sh tools/spc7_ports_test.sh`.
- The external APU backend combines adjacent advances at the end of a
  frame before they reach the ARM9 queue. Port reads, writes and explicit
  transfers retain their deadlines. For comparison, add
  `-DSNESRECOMP_COALESCE_EXTERNAL_APU=0` to the runtime definitions.
  This setting is independent of `SNESDS_SPC_BATCHING`.
- The ARM7 driver defaults to `-fno-guess-branch-probability` for
  `spc7.c` in both RAM layouts. This reduces code duplication in the
  hot loop. The linker still requires at least 1 KiB for the user stack.
  Inspect `__sp_usr - __end__` in `arm7.map` after changing flags.
  Setting `SPC7_OPT` replaces this default, including an empty value.
- To investigate replay differences near port writes, capture a short
  [ARM7 receipt trace](diagnostics/APU_RECEIPTS.md). Leave it off for
  performance measurements.
- For games with per-line DMA, try exporting `SNESDS_ARM7_LOCAL_IRQ=1`
  before sourcing `tools/env.sh`. Rebuild ARM7 and repack the cartridge.
  This opt-in keeps the BlocksDS interrupt dispatcher, four scheduler
  helpers and frequently used voice updates in ARM7 local RAM. The 1 kHz
  audio timer still runs. ARM7 publishes its cumulative timer cost once
  per VBlank. Input sampling stays at VBlank.
  The build uses a private copy of the SDK archive.
  It checks the linked symbols and keeps the existing stack guard.
  If your SDK uses different sections, check `arm7.map` before adapting
  the placement rules. Compare [scanout and input](diagnostics/README.md#interrupts-and-input)
  on the physical device.
- To reduce shared instruction fetches when a new instrument starts, add
  `-DSNESDS_ARM7_LOCAL_BRR=1` to `SNESDS_ARM7_CFLAGS`. The build checks
  the decoder's address. One retail build used 392 more local bytes and
  left 1,204 bytes between static data and the top of the user stack.
  Preserve the 1 KiB linker guard. This covers BRR sample decoding only.
  Reset uploads use a different path.
- On ports with early VBlank uploads, try adding `-DSNESDS_ARM7_INPUT_LINE=224`
  to `SNESDS_ARM7_CFLAGS`. The default is VBlank entry at line 192.
  Lines 193–250 use a VCount interrupt for the full SDK input packet.
  Check X, Y and touch latency, since the ARM9 can sample before the new
  packet arrives. See [physical upload timings](PERFORMANCE.md#timing-the-start-of-vblank).
- The ARM7 mixer changes envelope rate at attack and decay boundaries
  within a 32-sample tick. It rounds volume after combining the voice,
  envelope and master gains. To approximate the S-DSP high-frequency
  rolloff, add `-DSNESDS_DSP_FILTER_PCM=1` to `SNESDS_ARM7_CFLAGS`.
  This applies a three-tap filter once when decoding BRR, preserving
  the unfiltered predictor history. Compare early music and effects
  separately. The DS holds samples between timer steps and this filter
  only approximates Gaussian interpolation.
- If the game gives the DSP exclusive ownership of the DS master gain,
  `-DSNESDS_DSP_MIX_GUARD=1` in `SNESDS_CFLAGS` enables startup and
  underrun recovery on ARM7 and a mixer row in the status panel.
  Rebuild both CPUs. This uses the SDK startup gain of 127, preserves
  SNES mute and per-channel volumes, and keeps the mixer silent during
  a playback stall. Leave it off for ports that set their own master gain.
  On ARM9, call `SnesDs_SetVolume(step)` before `SnesDs_Run` or during
  playback. Steps range from 0 (mute) to 10 (full gain, the default).
  With the guard disabled, the setter has no effect and
  `SnesDs_Volume()` returns 10.
- During slow synchronous transfers the 1 kHz ARM7 mixer mutes hardware
  channels when fewer than 1,024 SPC cycles are available beyond the
  playback reserve. It continues applying due DSP writes and advancing
  envelopes. A full tick restores the selected volume after processing
  queued events. This also applies when the mixer guard is disabled.
- Individual live port accesses are the default. After validating a game
  against that path, set `SNESDS_SPC_BATCHING=polls` before sourcing
  `tools/env.sh` to batch recognized port-compare waits, or set
  `SNESDS_SPC_BATCHING=packets` to also batch payloads and tokens. Rebuild
  the game core and both ARM programs together when changing modes.
  Set `SNESDS_SPC_BATCHING=off` to use individual accesses.
  Set `SNESDS_SPC_BATCHING=upload` to enable the packet transport without
  batching general port polls. This lets an adapter opt in only during a
  verified upload and use individual accesses for all other audio.
  Use `SNESDS_SPC_BATCHING=upload-polls` for both IPL byte transfers and
  bounded live polling. With a matching runtime, the compiler recognizes
  long-address accumulator comparisons against the four hardware latches.
  The first read is scalar. Each request observes up to 32 more reads,
  stopping on equality for BNE or a change for BEQ. Rebuild both processors
  together and check register traces and audio before enabling this in a port.
  The upload mode includes a guarded native slice for the shared SPC700
  boot ROM. Use `SNESDS_ARM7_CFLAGS=-DSNESDS_ARM7_NATIVE_IPL=0` to compare against the
  interpreter with the same packet transport. Rebuild ARM7 after changing it.
- A port that regenerates with the compiler pass `waits` sets
  `SNESDS_APU_WAITS=1` before sourcing `tools/env.sh`. The compiler then
  proves which loops of the main processor only wait for a sound port, and
  the runtime hands each to this layer: the ARM9 sends the ARM7 the reads
  that the loop would make, 32 to a message, and the ARM7 runs to the first
  read that returns something else. No loop is named by the port. Such a
  port appends [runtime-wait-sources.txt](runtime-wait-sources.txt) to
  `runtime-sources.txt` in its core, as a DSP-1 port appends its list: the
  base list names no unit that an older runtime lacks, so a port that does
  not use the pass builds against any runtime as before. The setting needs
  live ports and a runtime that declares `SNESRECOMP_HAS_APU_WAIT_PORTS` 2
  or more (the layer stops the build with that message otherwise), and is
  independent of `SNESDS_SPC_BATCHING`. `tools/spc7_ports_test.sh` compares
  it with single reads. Where the compiler also proves that the program does
  nothing but talk to the sound processor from one wait to the next, the
  runtime lets the program run ahead and hands the kept writes and waits
  over together; steps that have the shape of a packet go through the
  packet transport of `SNESDS_SPC_BATCHING=upload` or `packets`, up to 32 in
  one round trip, and the others one by one. `tools/spc7_exchange_test.sh`
  runs an upload through the runtime and both processors on the host and
  compares the three ways of making it. `SNESDS_APU_EXCHANGE=0` builds the
  waits without it, for a comparison. Without `SNESDS_APU_WAITS=1` nothing of
  either is compiled into a cartridge.
- The [ARM7 upload options](#arm7-upload-options) enable computed handshakes
  and placement of upload code in VRAM. Each option is off by default.
- With live ports, an idle ARM7 waits on the IPC register (`REG_IPC_SYNC`),
  not on main RAM. ARM9 changes its 4-bit output with every published
  command. A port must not use that output for anything else. The SDK uses
  it only during FIFO setup and reset.
- For byte or word packets received by a driver in sound RAM, append
  `-DSNESDS_ARM7_PACKET_BURST=1` to `SNESDS_ARM7_CFLAGS`. This opt-in
  requires packet transport. While port 0 has no matching value or pending
  echo and the boot ROM is hidden, ARM7 can execute multiple polls together.
  It still runs the SPC instructions and applies queued writes at the original
  deadlines. A port 0 write ends the run at its first observable beat.
  STOP and SLEEP get the original short slice. Held PC swaps, unsupported
  clocks and pending acknowledgments use individual polls. This option can
  coexist with the IPL handshake. It does not enable general poll batching.
  Rebuild ARM7 and run `sh tools/spc7_packets_test.sh` to compare against
  individual polls, including timeouts and nonmatching replies. Check
  playback and ARM7 stack space before enabling this in another port.
- With a matching snesrecomp-go that lists `ipl-streams` in regeneration
  help, `SNESDS_SPC_BATCHING=upload` can use a proven startup byte loop.
  Generate compact shipping code with `-fipl-streams` and rebuild with
  the corresponding runtime. Set
  `-DSNESRECOMP_BLOCK_TRACE_MODE=SNESRECOMP_BLOCK_TRACE_LATEST` for both
  the core and generated code. The default ring disables automatic IPL
  transfers. Leave `SnesDsGame.spc_packet_wait` unset for automatic handling.
  A registered callback owns the entire decision,
  including a decline. The generic path checks for reset timing, masked
  interrupts, live replies, a safe ROM source and no conflicting observers.
  It leaves unmatched loops and ordinary gameplay audio on the scalar path.
  Verify `IPL_STREAMS` in the generator's optimization report and measure
  completed packets separately. Compare the ordered ARM7 port writes and
  their visibility times against an unbatched control before enabling it.
- For eligible word uploads, use `SNESDS_SPC_BATCHING=packets` with
  `-fword-streams` and a matching compact shipping runtime. Leave
  `SnesDsGame.spc_packet_wait` unset for automatic batching. The
  `WORD_STREAMS` count reports emitted sites. Verify completed transfers
  separately. For manual batching, register a callback after checking
  the source pointer, token convention and CPU continuation against the
  original loop. A registered callback disables automatic word batching.
- When a driver in sound RAM receives its data through its own copy of the
  IPL loop, no ARM7 path computes the transfer and each byte costs a live
  round trip. A port can instead copy the data natively: keep the game's
  request and ready handshakes, write the bytes with `SnesDs_Apu7WriteAram`
  (in [`snesds.h`](include/snesds.h)), then move the waiting uploader to its
  exit with the runner's `compare_exchange_spc_pc`. Unlike an
  `SrSpcUploadContext` upload, the write keeps the ports, the port queue and
  the SPC700 registers, so the driver's own exit code still runs. Check that
  the SPC700 does not spend upload time it no longer needs to (for example
  as a pause in S-DSP writes after the transfer), and compare ARAM and the
  S-DSP write sequence against the original transfer. The boot ROM's list
  can go the same way: the boot ROM waits for the first token at
  `$FFCF-$FFD3`, with its work on the zero page done, and ends with the
  entry address in `$0000` and a jump there.
- Count the reads of every wait for the driver's reply, not only the bytes
  of the transfer. A driver looks at its ports once per timer tick, and a
  read of a port gives the SPC700 two or three cycles, so one wait can take
  10,000 to 20,000 reads, each a full round trip to the ARM7 (about 0.1 ms).
  In a wait that nothing else can end, add CPU cycles to
  `g_apu_pace_cycles_estimate` between the reads (3.5 for each cycle of the
  SPC700). The SPC700 runs as long as before, in far fewer trips.
- If a game clears and sends a whole picture of which little is used, let it
  describe the source with `g_sr_dma_rows`
  ([`platform_hooks.h`](../snesrecomp-go/runtime/include/snesrecomp/platform_hooks.h)):
  groups of bytes that are zero outside a given range. The copy then
  compares only that range and what the same transfer left before. Prove
  the description on the host at every transfer.
- For a known driver, validate `SnesDsGame.spc_port_write` against the real
  driver before using it as a fast ARM9 reply policy. The actual SPC700 and
  audio output still run on ARM7. A null policy with live ports disabled
  leaves SPC execution on ARM9 for reference diagnostics.
- Track startup upload progress, SPC cycle count, real port replies, and ring
  stalls. Capture DS audio during the actual boot and game checkpoints. Verify
  the title music, effects, and at least one later sound-bank or scene
  transition. Live replies require interprocessor synchronization. Measure
  their cost before deciding whether the driver needs a faster policy.

### Leaving the sound processor out of the ARM9

A port that sets `spc_live_ports` or `spc_port_write` never runs the SPC700 on
the ARM9, but still links it and holds the state of its S-DSP on the heap. Set
`SNESDS_SOUND_CPU=arm7` before sourcing `tools/env.sh` and build the core again
from scratch. It frees about 57 KB of heap and 10 to 30 KB of code and data.
The default, `any`, keeps the processor for reference builds with
`-DSNESDS_SPC_HLE=0`, which this setting refuses. Saved states of the runtime
fail in such a build. Battery saves are not affected.

The runtime has to declare that it can do this (`SNESRECOMP_HAS_LOCAL_APU`). A
port with an older pinned runtime keeps the full boot heap budget, and asking
for `arm7` there stops the build. A core library built with another setting
does not link: `g_sr_runtime_without_local_apu` is undefined.

### Optional live port timing

Live reads normally wait for ARM7 to replay all queued work. In one Super FX
game this cost 5.8 ms while a sound effect was pending. Keep the default for
unverified drivers. These ARM9 build flags apply only to live ports.

- `SNESDS_RELAXED_PORTS=1` lets the first single-byte read of a port in a
  SNES frame use the last published reply once ARM7 has taken the last write
  to that port from the ring. The SPC700 can still be waiting for its scheduled
  sample. Enable this only if the game tolerates delayed replies.
- `SNESDS_EARLY_ECHO_MASK` defaults to zero and requires relaxed ports when
  nonzero. Bits 0 through 3 select `$2140` through `$2143`. A nonzero mask
  restricts relaxed reads to these ports. Each port needs a fresh numbered
  write after a driver change. A mismatch may then return even before ARM7
  takes the write. If there is pending work, a match can return early only
  when ARM7 has verified that the driver copied this particular write.

ARM7 recognizes a short SPC700 load from the port into A and a store back
to the same port. It also recognizes a stable double read with a retry on
mismatch, or an intervening payload copy through X. It checks the actual
store, its cycle and the write number. Repeating a byte starts a new command.
Unrecognized sequences and unrelated equal outputs cannot prove a match.
Resets, uploads, native ARAM writes, PC swaps and packet transfers revoke
proofs, including the numbers on writes still waiting for a sample boundary.
`build_arm7.sh` forwards the mask to ARM7. With an ARM9-only mask, a match
must wait for pending work.

For a driver that checks an exact command echo on `$2143` once per frame,
add `-DSNESDS_RELAXED_PORTS=1 -DSNESDS_EARLY_ECHO_MASK=0x08` to
`SNESDS_CFLAGS`. Verify that **every** single-byte poll on that port compares
against the last byte sent and retries a mismatch without changing state.
The SPC driver must keep the echo valid until the next command. An echo
confirms a latch copy. Playback may start later. Test repeated effects,
including any intervening zero that tells the driver to accept the same
command again. Exclude ports that use ready codes, resend on mismatch or
answer on another port. A driver that writes `$FF` and waits for `$BBAA`
could otherwise accept an earlier ready signal.

Word reads, same-frame repeat reads, batched polls and packet transfers always
synchronize. The first read of each port also synchronizes after reset, upload,
native ARAM writes and SPC program-counter swaps. A read that skips queued
work cannot acknowledge a later echo. Without confirmation the runtime keeps
its ordinary write spacing (128 samples). Run `sh tools/spc7_ports_test.sh`
to check these boundaries with a synthetic SPC driver.

## 3. Wire the game adapter and external ROM

For a DSP-1 cartridge, append `runtime-dsp1-sources.txt` to the base
`runtime-sources.txt` when assembling the ARM9 core source list. Use the
adapter to attach the firmware or translated program after ROM load.
Both manifests list paths relative to the snesrecomp-go runtime. Ports
with ordinary cartridges build the base manifest.

- Compile the [cold units](#runtime-units-compiled-for-size) for size.
- Register reset and interrupt dispatch and implement the frame yield or
  polling seam used by the recompiled mainline. Validate NMI/IRQ transitions
  and coroutines against the host reference.
- Set `external_rom` to `fat:/<game>.sfc`. The program compares that file
  with the ROM that its generated code names. `external_rom_sha256` is for
  code of a compiler that did not name one yet, and has to agree. Build with `SNESDS_ROM_PAGING=1`,
  `SNESDS_ROM_SHADOW=0`, and `SNESRECOMP_ROM_PAGING=1` in the runtime
  compilation so cartridge reads use the filesystem page cache.
- The default replacement policy is least recently used (LRU). Ports
  using `SNESDS_SPLIT_ROM_HITS=1` and a positive `SNESDS_DTCM_ROM_INDEX`
  can opt into re-reference interval prediction with `SNESDS_ROM_RRIP=1`.
  The DTCM index stores one priority byte per slot. A fill starts at one
  and a hit in the page index raises it to two. On eviction the first
  lowest-priority slot loses its page. Subtract the minimum priority
  from all slots when it is positive. The last-page shortcut still
  bypasses the index, and speculative peeks never affect replacement.
  Compare full input replays before selecting this policy for a port.
  The page size and number of slots stay the same.
- Package the default `.nds` without a ROM file in NitroFS. Inspect the
  packaged file table. Packaging checks the save RAM of [the ROM that the code
  names](TOOLS.md#the-rom-of-a-cartridge).
  Use `SnesDs_ResolveLaunchPath` on `argv[0]` and pass
  the result in `launch_path` when available. Test the ROM beside the `.nds`
  and at the configured fallback path on the DLDI card. Check that missing
  and mismatched ROM files fail startup clearly.
- Start with the shared PPU translator. Use a reference image at each
  checkpoint to catch unsupported modes, windowing, color math, and
  scanline effects. Keep any fixes that apply to other games in the shared
  platform code and add a replay that exercises the behavior.
- The shared DMA fast paths are on by default. They include mode 0
  `$2139` VRAM readback to contiguous WRAM, including full-bank transfers.
  Register observers, WRAM write hooks, and unsupported transfers use the
  per-byte path. For a DMA comparison build, pass `-DSNESDS_DMA_FAST=0` in
  `SNESDS_CFLAGS`.

### Experimental Super FX

For LoROM type `$13`, use matching compiler and runtime sources that
provide `v2regen gsu` and `snesrecomp/gsu.h`. The older revision in the
README's basic smoke test predates this feature. Leave ordinary and DSP-1
ports on their existing build settings. Pass `--superfx` to `v2regen regen`
for the 65C816 program. For code copied at boot, declare the original
bytes and the address where the CPU runs them with repeatable
`--relocate BB:AAAA,BB:AAAA,0xSIZE` arguments. The port still supplies the
guest entry points, interrupt and GSU scheduling, and display policy.

1. Generate a separate C file for the GSU from the same headerless image
   as the CPU code. Review launch candidates with `--report`. An explicit
   `--entry` list replaces automatic discovery. For example, from
   a game directory with `v2regen` on the path, set `ROM` and `GSU_ENTRY`
   to the image path and a `bank:address` entry and run

   ```sh
   mkdir -p build
   v2regen gsu --rom "$ROM" --entry "$GSU_ENTRY" --out build/gsu_program.c
   . "$SNESDS_ROOT/tools/env.sh"
   export SNESDS_RUNTIME_DEFS="$SNESDS_RUNTIME_DEFS -DSNESRECOMP_SUPERFX=1"
   ```

2. Append [runtime-superfx-sources.txt](runtime-superfx-sources.txt) to
   [runtime-sources.txt](runtime-sources.txt) in the ARM9 core. Compile
   `build/gsu_program.c` into that core as well. Use the same definitions for
   the runtime, generated C, ARM9 and adapter. Keep the usual ROM paging
   settings. No DSP-1 library or external firmware is needed.

   For a stock DS, try ARM code with `-Os -ffunction-sections` for
   `program.o` and `-O2 -ffunction-sections` for `gsu.o`. Append
   [itcm_superfx.txt](itcm_superfx.txt) to the comma-separated
   `SNESDS_ITCM_LIST` when there is space. The optional entries cover
   dispatch, RAM, arithmetic and pixel helpers. If using the compiler's
   optional `--clock-hints`, check the location of `cpu_trace_block_clocked`
   as well as `cpu_trace_block`. The latter can be a small wrapper. Both
   are optional entries in the list. Include any port-owned hot scheduler
   callbacks in the trial link so fit can count their space. Check the final map
   for 32 KiB ITCM capacity and leave room in the 4 MiB main memory
   budget for stacks, ROM pages and working buffers. Align work RAM
   for the fast DMA paths. Other object names need matching list entries.
   For a compact core, try [automatic packed executor placement](TOOLS.md#automatic-packed-executor-placement)
   before choosing handler counts or moving the scanout driver by hand.
   Keep the same Super FX objects across CPU generation passes.
3. Give `SnesDsGame.gsu` a pointer to a [SnesDsGsu](include/snesds.h)
   descriptor. The port owns the descriptor, state and work RAM for the
   whole run. Size the work RAM from the board layout, independently of
   the save RAM size. For a board with 32 KiB of work RAM, declare

   ```c
   static SrGsu gsu;
   _Alignas(32) static uint8_t work_ram[32768];
   static const SnesDsGsu board = {
       .state = &gsu, .program = &g_sr_gsu_program,
       .ram = work_ram, .ram_size = sizeof work_ram,
   };
   // In the SnesDsGame initializer, set .gsu = &board.
   ```

   With a matching compiler and runtime, add
   `-DSNESRECOMP_GSU_ALIGNED_RAM=1` when compiling the generated GSU
   program to exploit the alignment shown above. The board checks it at
   startup. This allows single ARM halfword transfers for proven even
   addresses. Leave it unset for ports that borrow arbitrary byte buffers.
   The compiler decides which instruction sequences qualify. There is
   no per-game list of guest addresses for fit.

   [The loader](arm9/rom_open.h) checks the generated SHA-256 for both NitroFS
   and external images. The GSU program has to be made from the same ROM as the
   other generated code.
   [Attachment](arm9/gsu_adapter.h) runs before `boot`. GSU data fetches
   use the CPU's physical ROM reader, including pager patches and shadow
   checks. With paging and no shadow or resident image, attachment also
   binds the compiler runtime's 388-byte Super FX bank map automatically.
   The descriptors hold immutable offsets and masks. Both processors use
   one physical pager. No pointer to an evictable slot survives a read.
   CPU access grants still apply to CPU and DMA reads.
4. Connect `gsu.irq` and `gsu.irq_context` in `boot` as needed. Schedule
   `sr_gsu_step(&gsu, budget)` on the ARM9 main thread between observable
   guest events. The budget counts GSU instructions. A launch can overlap
   CPU work. Preserve CPU polling, transfer boundaries and interrupt order.
   Check `gsu.fault` and `gsu.fault_pc` after a step and stop on a fault.
   Missing code has no interpreter fallback. The adapter supplies no
   cycle-accurate scheduler. Compare completed pictures and guest ticks
   separately before drawing conclusions about frame rate.

5. For an optional renderer, mark each verified GSU routine entry with
   `v2regen gsu --hook BB:AAAA` in addition to the ordinary generation
   flags. Register `sr_gsu_set_region_hook(&gsu, callback, context)` in
   `boot`. The callback receives the context, live `SrGsu *` and remaining
   instruction budget. Return zero before changing anything to use the
   compiled routine. A replacement must account for executed instructions,
   registers, pending pixels, memory and IRQ effects within that budget.
   A GSU program can draw spans, read pixels and reuse its framebuffer as
   data. A DS 3D command alone cannot satisfy those reads. Keep the compiled
   path until the renderer can prove the region safe and make the results
   visible before any guest reads, DMA or interrupt. Unmarked entries
   have no hook checks.

Run `sh tools/gsu_test.sh` from this repository to generate a synthetic
board, test the shared Q15 math and ROM paths on the host and link a 4 MiB ARM9 test
ELF with BlocksDS. The test uses no game assets. It checks the build and
memory contracts, leaving execution on a DS and game timing to the port.

### Opt-in tiled-renderer features

These are off unless a game's build passes them in `SNESDS_CFLAGS`, so a port that
does not need them compiles the renderer it had.

- `-DSNESDS_VIDEO_MODE0=1` shows Mode 0 bands: up to three of the mode's 2bpp
  layers on DS BG0-2, as 256-colour text layers with extended palettes. A
  racing game's horizon above a Mode 7 floor is the case it was written for.
  The layers reuse the Mode 1 tile areas, so a frame shows Mode 0 layers only
  when no line shows a Mode 1, 2 or 3 layer, and switching modes reconverts
  the tiles. Each layer has one DS priority (BG1/BG2 in front of BG3/BG4);
  per-tile priority is ignored. A fourth enabled layer is dropped and counted
  in `g_snesds_video_hw_stats.layer_conflicts`.
- `-DSNESDS_VIDEO_MODE2=1` maps the two 4 bpp layers to DS text backgrounds.
  It uses spare layers for tile priorities and treats BG3 as a scroll table.
  For 8 × 8 tiles, each axis with a uniform override across the eligible
  columns uses that override for the whole line. The SNES leaves its
  first tile fetch unchanged, so check the left edge. A vertical tilt
  (every column enabled, neighbours at most 8 lines apart) is shown level
  at the middle column's offset, because a DS text background has one
  vertical scroll per line. The sides can be off by half the tilt, unless
  [`SNESDS_VIDEO_MODE2_TILT`](#mode-2-tilt) is on too. Any
  other axis with varying offsets keeps its ordinary scroll. Two SNES windows can mask
  layers together when they share a rule, the masked region fits in
  two intervals per line, and the layer masks stay fixed across partial
  lines. The first visible Mode 2 layer sets brightness for the frame.
  A fixed colour added to every visible background and the backdrop, over the
  whole screen or inside the colour window, is drawn as a constant plane on a
  text background that the frame leaves free. It also covers an addend from
  an empty subscreen, which is the fixed colour on the SNES. The plane needs a
  DS priority of its own, so the backgrounds are packed into priorities 2 and
  3 while it shows. A sprite between two backgrounds that then share a
  priority moves in front of both, and sprites behind the plane take the
  colour too. If the window moves and the colour changes within one frame,
  the first colour is used for all of it. A frame without a free background,
  or whose backgrounds cannot be packed, keeps its original priorities.
  Main-layer masks take precedence over this effect. Mixed Mode 1 and 2
  frames retain the Mode 1 colour path. The renderer also declines the
  Mode 2 plane if sprite math changes between affected lines or a 3D
  replacement has no BG1 tile priorities to follow.
- `-DSNESDS_VIDEO_MODE3=1` maps Mode 3. BG1's 8 bpp tiles convert into the
  existing 64 KiB BG3 staging buffer and show as a 256-colour text background
  at DS char base 7. BG2 keeps the 4 bpp path. A frame with an 8 bpp BG1
  turns off DS extended palettes, so its pixels index CGRAM directly. That
  frame shows no BG3 or Mode 0 layer, and a Mode 1 line's BG3 is dropped and
  counted in `layer_conflicts`. A line whose BG1 depth differs from the
  converted source hides the layer. When BG1 alternates between two tile
  bases, each referenced tile is converted again and compared with the staged
  copy, and only changed words are uploaded. Priorities, windows, subscreen
  blending and brightness follow Mode 2. Two-window masks also need
  `SNESDS_VIDEO_MODE2`. Fixed-colour subtraction of white
  becomes a full DS brightness decrease on the BG and backdrop targets. It
  requires no halving, no subscreen operand, the same math on every line, and
  clip or prevent regions that do not depend on an enabled colour window. The
  capture omits the colour window enables, so the registers at the end of the
  frame decide this, as they do for mosaic. Subtracting zero is left as the
  identity. OBJ colour math, other subtracted colours, direct colour,
  16 × 16 tiles and mosaic are not mapped. Measured in one Super FX port
  with `SNESDS_VIDEO_SPARSE_UPDATES`, the option added 2,152 bytes of ARM9
  code, 4 bytes of ITCM code and no buffers. A Mode 3 scene with a
  double-buffered BG1 took 2.5% longer per game frame than the same scene
  with its layers missing. A Mode 2 scene kept its pictures and executed
  0.07% more cycles. The added code also moves later functions in the
  cache, so time a change like this with a
  [held layout](TOOLS.md#holding-a-layout-for-measurements).
- `-DSNESDS_OBJ_TABLES=2` handles a game that rewrites OAM part-way down the
  screen, as a split-screen game does for its lower view. Sprites of the first
  table show above the line where the rewrite took effect and sprites of the
  second below it, each with the OBSEL in force. When the second table's name
  base differs it gets the lower half of the DS OBJ grid, which costs 16 KiB of
  staging RAM. A sprite the boundary cuts through shows whole. The runtime
  counts OAM data writes in `g_sr_ppu_oam_gen` for this.
- With `SNESDS_OBJ_TABLES=2`, `SnesDsGame.split_top` and `split_lower` replace the
  single 192-line crop with two 96-line bands while the game is rewriting OAM
  mid-screen: SNES lines `split_top..` on the upper half of the DS screen and
  `split_lower..` on the lower. Pick the bands from a reference frame so that
  each half keeps its HUD. The frame after the split screen starts or ends
  still uses the other crop.
- `-DSNESDS_VIDEO_M7_WINDOW=1` shows a fixed colour added to the Mode 7 floor
  inside the colour window, the technique behind a shape drawn by moving the
  window every line. The DS brightens BG3 inside WIN0/WIN1; the window edges
  ride the per-line Mode 7 table as a fifth word, since `WIN0H`/`WIN1H` follow
  BG3's affine registers. The DS scales towards white where the SNES adds, so
  the tint is close and not equal. Colour math on sprites is not reproduced.
- `-DSNESDS_VIDEO_M7_SPLIT_ADD=1` handles a tiled Mode 1 header above a
  Mode 7 field on a black backdrop. It keeps all four DS backgrounds active
  and uses the window masks to switch at the exact scanline. An extra
  transfer supplies the fixed colour on each line. This path needs
  `SNESDS_VIDEO_M7_WINDOW`, `SNESDS_RASTER_ROW_INDEX` and
  `SNESDS_SPARSE_AFFINE` enabled, with `SNESDS_VIDEO_M7_TILE0` disabled.
  It requires fixed layer controls and at most BG0 scrolling in the header.
  Unsupported frames retain the existing brightness approximation.
  Subtractive windows and some overlaps between partially transparent layers
  still lack exact colour math.
- `-DSNESDS_VIDEO_M7_AUTO_STEP=1` requires `SNESDS_VIDEO_M7_SPLIT_ADD=1`.
  For each pair of consecutive visible affine rows, the first row sets
  BG3PB and BG3PD to the difference between their origins. This works
  with or without the additive blend.
  This lets the DS advance the origin if HBlank DMA arrives late. Both
  absolute coordinates are still written on every line. Each axis falls
  back to a zero step if its difference cannot fit signed 8.8 fixed point.
  No step crosses the header or frame boundary. The number of DMA words
  stays the same. Check preparation time and [hardware scanout](PERFORMANCE.md#affine-stepping)
  before enabling it in another port.
- `-DSNESDS_VIDEO_M7_VRAM_G=1` dedicates LCDC bank G to affine HBlank
  DMA. The full table, including the extra copy for a late frame, must
  fit in 16 KiB. The GPU compositor needs the same bank for its palette.
  The renderer stops the previous stream before copying, reuses the
  staged table on repeats and falls back to main RAM after line 232.
  Budget about 0.29 ms for a 10,780-byte copy on the measured device.
- `-DSNESDS_VIDEO_M7_STEP_DMA=1` requires both automatic stepping and bank G.
  With a windowed header and one contiguous field, BG3 holds the first
  angle and scale under the mask. It uses one origin per frame when
  every signed step fits. A single out-of-range step restores absolute
  origins for the whole field. A separate channel supplies the windows.
  All four DMA channels can be busy, so the following bulk upload may
  run on ARM9. Fixed-window layouts with varying display control retain
  absolute origins. Constant scroll and display controls need only one
  write at restart. Both layouts stage all active streams in bank G
  when early enough. See [transfer costs and checks](PERFORMANCE.md#compact-affine-transfers).
  For intermittent corruption use the [rolling hardware log](diagnostics/MODE7.md).
- The hardware renderer gives ARM9 main RAM priority while an affine
  Mode 7 frame is on screen. It restores the previous priority when a
  non-affine frame replaces it. Repeated frames keep the current setting.
  To leave priority under platform control, set
  `-DSNESDS_VIDEO_M7_KEEP_PRIORITY=1` in `SNESDS_CFLAGS`. Check sustained
  audio and input on hardware before choosing the override. See the
  [scanline measurements](PERFORMANCE.md#main-ram-priority-during-mode-7).
- The hardware renderer compares final colours, staged tiles, maps and
  sprite attributes in RAM before VBlank. Dense changes use bounded
  transfers, including full palette copies during fades. Raster effects
  can borrow palette entries, so the renderer restores those on exit.
  With bank G enabled, each repeated Mode 7 stream and its guard row must
  stay valid even when a display frame is held. A source change or late
  RAM fallback invalidates reuse. Compare both scenes and transitions.
- `-DSNESDS_VIDEO_SPARSE_UPDATES=1` tracks Mode 7 map and character bytes
  independently. It coalesces nearby changes and caps each plane at 128
  ranges. On overflow the last range grows to cover the remaining changes.
  For Mode 1 it tracks tile IDs referenced by each tilemap and shares one
  conversion for matching 4bpp sources. New references always initialize,
  even when earlier dirty bits were cleared. A mode or tile source change
  can still require a full upload. `SNESDS_FULL_SYNC` disables this optimization.
  When spare VRAM is available, Mode 1 and 2 can stage changed 4bpp tiles
  on an inactive page and publish its character base in VBlank. Either
  of the first two backgrounds can borrow the page when its character
  base changes. BG1 wins simultaneous requests. A shared character
  source uses BG1. Release the page before changing its owner.
  With `SNESDS_TILED_RASTER_VRAM`, BG1 retains exclusive access
  because it can need the spare even without a character base change.
  When the source alternates, each page retains a tile mask. Writes to
  the inactive source invalidate the matching tiles before the frame's
  dirty bits clear. A reset, rebound PPU or unknown page owner forces
  a refresh. A custom state loader that replaces VRAM directly must
  mark the affected tiles dirty or reinitialize video.
  Mode 7, fixed-color and raster composite users can occupy that space.
  Test transitions into and out of those modes as well as repeat frames.
  Count RGB changes across actual scanouts to catch partially updated tiles.

Check each against a reference frame from the desktop build, and run another
port's replay after changing the shared renderer.

### Experimental GPU compositing

These experiments require the expanded debug layout (`SNESDS_STOCK_RAM=0`).
The retail build uses VRAM D for audio.

For the Mode 1 case with BG2, low-priority BG3, and OBJ on the main
screen and BG1 on the subscreen, pass `-DSNESDS_GPU_COMPOSITE=1` in
`SNESDS_CFLAGS` for the ARM9 build. The GPU draws BG1 and the per-line
fixed-color fallback into BG0. The 2D engine adds the main BG3 or
backdrop to that plane. This experiment requires stable layer roles and
CGRAM over the visible lines and an indexed BG1 texture that fits in
VRAM D. Other frames use the standard tiled renderer.

Build a separate `-DSNESDS_RASTER_COMPOSITE=1` cartridge for the software
reference because both experimental paths use VRAM D. Compare 256×192
RGB555 pixels from the same captured scanout and measure emulated frame
time in interpreter mode. Keep SPC on ARM7 in both builds so the
fixture measures rendering work. `g_snesds_gpu_frames` counts presented
GPU frames in the experimental build.

### Mode 2 tilt

`-DSNESDS_VIDEO_MODE2_TILT=1` turns a Mode 2 background by a few degrees,
for example a horizon that follows a banking ship. It is off by default and
needs `SNESDS_VIDEO_MODE2`. Builds without it compile to the same code.

SNES games turn a background with two shears. The BG3 table steps the
vertical offset of every 8 pixel column, and HDMA steps the horizontal
scroll down the screen. The library fits a straight line to each and shows
BG2 on DS BG3 as an extended affine background in DS mode 3. The affine
matrix holds both slopes, so the layer needs no HBlank DMA.

| Part | Where | Size |
| --- | --- | --- |
| Map | DS BG3's text map area (VRAM 40 KiB) and its staging buffer | 8 KiB |
| Tiles, 8 bpp with the palette in each pixel | BG3's tile area (VRAM 112 KiB) and its staging buffer | 64 bytes per used tile |

Both areas are idle in a Mode 2 frame, so the option takes no extra VRAM
and no new buffers. Modes 2 and 3 then keep BG1's low half on DS BG2
instead of DS BG3. The map and tiles are converted on the first tilted
frame and again only if the game changes them. After the first tilt the
affine layer also shows the background level, with the same pixels as the
text layer, so the change of layer cannot be seen.

A frame falls back to the level text background unless all of these hold:

- Every line is in Mode 2, and BG2 is on from the first DS line down to a
  last line without a gap.
- The column offsets are all enabled, at most 8 lines apart, and within 2
  lines of a straight line. The horizontal scroll stays within 2 pixels of
  a straight line and moves at most 60 pixels.
- BG2 has 8 × 8 tiles, no visible high-priority tiles, and draws each tile
  in one palette (`tilt_rejects` in `g_snesds_video_hw_stats` counts this).
  With `-DSNESDS_VIDEO_TILT_COPIES=1`, the default with `SNESDS_3D_REFRESH`,
  each additional palette gets a copy in a free tile slot. The renderer
  tracks up to 255 copies using 2 KiB of working memory.
- BG1 and BG2 need no second priority split.

The slopes have steps of 1/256 pixel, up to half a line at the screen
edges. The SNES moves whole 8 pixel columns and leaves the leftmost one at
its ordinary scroll. The DS layer slopes smoothly and has no such column.

### Game-owned 3D layer

A game that draws its own scenes with the DS 3D engine (in place of a
coprocessor's bitmap, for example) passes `-DSNESDS_3D_LAYER=1` in
`SNESDS_CFLAGS`. It is off by default; builds without it are unchanged.
The game owns the 3D engine: power, matrices, geometry. The library only
places its output:

- `SnesDs_VideoHwSet3dLayer(half)` shows the 3D output on DS BG0 in place
  of SNES BG1 in modes 1 and 2, on lines where BG1 is on the main screen.
  `half` 0 gives the 3D layer its own slot in the SNES order just behind
  BG1's low half. That half moves to DS BG3 (or BG2 when BG2 also splits),
  so what the game draws into BG1 besides the scene stays in front and
  BG2 stays behind. When BG2 has both halves and the frame allows only one
  split, the 3D layer takes BG1's low-half level instead, in front of
  that half. `half` 1 uses BG1's high-half level; -1 turns it off.
  BG0's scroll is zeroed: shift the geometry yourself for BG1's scroll.
  The low half on its own DS background keeps BG1's scroll.
  Mode 7 frames and `SNESDS_GPU_COMPOSITE` frames do not show it.
- `SnesDs_VideoHwQueue3dSwap(flush_mode)` queues a `glFlush(flush_mode)`
  for the next published frame. `SnesDs_VideoHwPrepare` issues it in the
  critical section that publishes the frame, so the 3D swap and that
  frame's other layers reach the screen at the same VBlank. A frame that
  is not published keeps it queued. Call `SnesDs_VideoHwIssue3dSwap()`
  before sending the next scene's geometry if a swap may still wait.
- The dual-screen renderer has no 3D layer: Set3dLayer is a no-op and
  Queue flushes at once.

Stock-RAM builds lend VRAM C and D to the ARM7 sample cache (see
section 4), and the other banks hold BG, OBJ, palette and console data.
For textures, add `-DSNESDS_3D_TEXTURES=1` to `SNESDS_CFLAGS` as well
(off by default; builds without it are unchanged). It takes bank D back
from the sample cache, which keeps bank C (128 KiB, see section 4), and
uses bank G, idle in the tiled renderer:

| Bank | Size | 3D use | Write with |
| --- | --- | --- | --- |
| D | 128 KiB | texture slot 0: `TEXIMAGE_PARAM` offsets 0-0x3FFF (8-byte units) | target `SNESDS_3D_TEXTURE_MEMORY` (0) |
| G | 16 KiB | texture palette slot 0: `PLTT_BASE` 0-0x3FF (16-byte units; 8 for 4-colour textures) | target `SNESDS_3D_PALETTE_MEMORY` (1) |

Both start zeroed. The 3D engine reads them while it draws, from line
215 to the end of the next frame, so the CPU may write them only before
the layer is first shown or early in VBlank:

- `SnesDs_VideoHwWrite3dMemory(target, offset, src, bytes)` writes at once.
  It works only until the first `SnesDs_VideoHwSet3dLayer` with a half of
  0 or 1, for example to decode a game's textures at boot.
- Afterwards, `SnesDs_VideoHwStage3dUpload(target, offset, bytes)` returns
  staging to fill (`SNESDS_3D_UPLOAD_BYTES` in all, default 512, and 16
  writes) and `SnesDs_VideoHwCommit3dUploads()` hands every staged write to
  the next VBlank. The VBlank handler copies them first, before any other
  work, if it starts by line 208; a later one keeps them for the next
  VBlank (`g_snesds_3d_upload_stats.late`). Write a slot that no scene on
  screen or queued for a swap still uses: the swap may come one VBlank
  after the copy.
- Offsets and sizes are bytes, multiples of 4. Calls outside the bank, or
  a full staging area, return false or NULL.

The option requires `SNESDS_3D_LAYER` and the single-screen hardware
renderer, and rejects `SNESDS_GPU_COMPOSITE`, `SNESDS_RASTER_COMPOSITE`,
`SNESDS_M7_CAPTURE` and `SNESDS_VIDEO_M7_VRAM_G`, which use the same banks.
`tools/build_arm7.sh` forwards it to the ARM7, which then ends its sample
cache at 128 KiB.

Measured cost of the smaller cache (emulator, `-DSNESDS_ARM7_PCM_STATS=1`,
one game's 17,000-frame route with 3D, the same inputs at both
sizes, though the larger cache's build draws without textures and so
runs slightly differently; the cache start keeps 1 KiB of index and
8 KiB of upload code):

| Sample area | Decodes | BRR blocks | Space flushes | Peak use | Decode time | Longest decode | Starved entries | Gain repairs |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 247 KiB (C and D) | 54 | 12,094 | 1 | 214 KiB | 578 ms | 86.6 ms | 8,646 | 0 |
| 119 KiB (C) | 79 | 14,500 | 4 | 118 KiB | 694 ms | 86.6 ms | 8,635 | 0 |

The smaller cache decodes 25 more samples (+46%), 115 ms more ARM7
time over 4.7 minutes, each inside the 1 kHz S-DSP tick at a key-on.
Starvation (the mixer muted while the SPC timeline is behind) and mixer
repairs did not change; the longest decode is a first decode at either
size. Whether the extra decodes are audible must be checked on hardware.
If they are, the cheapest remedies are, in order: on a full cache,
reuse space from the start as a ring and drop only the overwritten
entries, instead of flushing everything (no memory); then extend the
cache into main RAM at the expense of ROM cache pages.

The geometry engine's time counts against the ARM9 frame; measure a
flight with it (`Measuring optimizations`).

### Drawing the 3D layer at every refresh

To draw intermediate pictures between game updates, add
`-DSNESDS_3D_REFRESH=1` to `SNESDS_CFLAGS`. This requires the single-screen
hardware renderer, one OAM table, `SNESDS_3D_LAYER=1` and
`SNESDS_VIDEO_MODE2_TILT=1`. The option defaults to off.

1. Register a hook with `SnesDs_VideoHwSet3dRefresh(hook)`. Only the hook
   may draw to the geometry engine while registered. Without a hook,
   `SnesDs_VideoHwQueue3dSwap` keeps its normal swap behavior.
2. Prepare the scene before queueing a swap. With a hook installed, the
   queue marks the frame as carrying a new scene. The hook receives
   `scene = true` when VBlank publishes that frame. Keep scene data stable
   until the hook takes the next scene.
3. The hook runs at the end of each VBlank. Draw and call `glFlush` to
   display the result at the next VBlank. To match the background and
   up to 16 moving sprites to that picture, call `SnesDs_VideoHwGlide(part)`
   in the hook. Use 0 for the previous scene and 4096 for the new one.
   Only sprites moving at most 32 pixels with otherwise unchanged attributes
   qualify. Omit the call to return to the game's own positions.
4. Detach with `SnesDs_VideoHwSet3dRefresh(NULL)` between scenes when no
   swap is pending.

The hook runs with interrupts disabled on the libnds 2 KiB interrupt stack.
Keep large buffers static and avoid the hardware divider shared with the
main program. Budget for the hook on every refresh. Even a level background
can use the affine layer while the hook is active. The first 3D picture of
a scene appears one refresh after publication. The host tests in
`tools/video_refresh_test.c` and `tools/video_updates_test.c` cover swap
timing, sprite tracking and scroll wrap.

### Touch menu

Add `-DSNESDS_TOUCH_MENU=1` to `SNESDS_CFLAGS` and set `SnesDsGame.menu`
to a [menu descriptor](include/touch_menu.h). The default is the text
console. The menu needs exclusive use of the bottom screen and cannot
run with the dual-screen renderer.

Supply up to four rows of switches, adjustable values or screen controls.
A value without a unit appears as ten bars. Hold minus or plus to repeat.
The screen controls show the console or turn off the bottom screen and
backlight. A new tap returns to the menu without activating a control.
The game supplies the initial settings and handles any persistence.

The menu uses 24 KiB of tiles and a map in VRAM banks H and I. It uses
the console font unless the game supplies a glyph callback. Leave
`SnesDsMenu.background` unset for a plain background. To decorate it,
supply a callback that calls `SnesDs_MenuPixel` with the game's
`accent_rgb15` colour or the menu text highlight. The callback runs
once on open, before the title and controls. The canvas is valid only
during that call.

Call `SnesDs_MenuClose()` before printing messages. On `exit` or `abort`, the
runtime restores the screen and the full status panel. Run
`tools/touch_menu_test.c` on the host to check drawing and input.

### Present on change

A game that updates its picture less often than every SNES frame (a
15-20 fps 3D game, for example) can pass `-DSNESDS_PRESENT_ON_CHANGE=1`
in `SNESDS_CFLAGS`. It needs the single-screen tiled renderer
(`video_hw.c`, not the GPU or raster compositors). It is off by default;
builds without it preprocess to the same code.

Every SNES frame still runs its scanout capture. `SnesDs_VideoHwPrepare`
then compares what the DS would show with the frame already on screen. If
nothing differs it converts nothing and publishes nothing, so the next
frame's `SnesDs_VideoHwBeginScanout` does not wait for a VBlank upload. A
frame is published when any of these changed:

- the per-line capture of the shown lines: registers, scroll, Mode 7 rows,
  which lines repeat, and the viewport (crop, HUD rows, split point);
- CGRAM content (rewrites of the same colours do not count);
- the OAM snapshot, or OBJ tiles the snapshot converted (a snapshot taken
  with no OAM write since a matching one is not compared again);
- VRAM that a shown line can reach: a dirty map block of a shown layer, or
  a dirty tile the last conversion found referenced from that map (without
  `SNESDS_VIDEO_SPARSE_UPDATES`, any dirty block in the layer's tile range);
  Mode 7, Mode 0 and other modes count any VRAM write;
- the 3D layer: a queued swap or `SnesDs_VideoHwSet3dLayer`;
- OBJ raster bands or a raster BG2 projection: every frame publishes;
- `SnesDs_VideoHwRequestPresent()`: the game's own reason, for example the
  3D scene it draws itself.

VRAM dirty bits are cleared only by a conversion, so writes in a skipped
frame are converted by the next published one; nothing needs replaying.
When the 3D layer covers all of BG1 (neither half shown on another DS BG,
no subscreen), BG1-only VRAM writes do not publish; they are converted
when something else publishes, and the 3D layer turning off always
publishes. A game that keeps BG1's low half in front of its scene never
takes this path.

Without the wait for every frame's upload, a light scene could run guest
frames faster than the SNES. The same option turns on `SNESDS_PACE`: the
main loop starts guest frame n no earlier than n SNES frames (357,366
master clocks, 60.0988 Hz) after the first, waiting on ARM9 timer 2. A late
frame keeps the schedule so uneven frames average out, but by at most
`SNESDS_PACE_SLACK` frames (default 4); further behind, the schedule
restarts from that frame, so the game never runs faster to catch up.
Waits count toward `g_snesds_idle_ticks`.

`g_snesds_present_stats` counts published (`presented`) and kept
(`skipped`) frames and, per published frame, the first reason found.
`g_snesds_pace` counts frames, waits, ticks waited (523,656 Hz) and
schedule restarts. Both are readable with the headless runner's `--dump`.

Measured on a Super FX port with the 3D layer (225 updates of 4 SNES
frames, timed 4 MiB interpreter): 229 of 898 frames published, the
225 pictures unchanged, the window 2.86 s shorter (19.67 to 16.81 s).
The check cost 0.23 s of that window, 0.13 s after comparing halfwords
and skipping unchanged OAM; the option uses about 2.9 KB of heap (4.3 KB
with the cheaper check, because GCC then inlines more into
`SnesDs_VideoHwPrepare`). Every frame still runs its scanout, which the
game's raster interrupts and HDMA need.

`SNESDS_PRESENT_SKIP_LATE` (on with present on change) removes the wait that
is left. A frame that starts while the last picture still waits for its
VBlank, when the game is behind the SNES schedule, runs its scanout without
capturing it: HDMA, the beam and raster interrupts run as always, nothing is
converted, and the change stays marked for the next frame that is captured.
So the picture appears at the same VBlank or one later, and the game goes on.
A game on schedule still waits, which costs nothing. `late` in
`g_snesds_present_stats` counts these frames.

`SNESDS_PRESENT_DEFER_VRAM=N` (default 0) is for games with a 3D layer that
update a meter or text in VRAM a frame or two after the 3D picture. Such a
frame, when nothing but VRAM changed, waits up to N frames for another
reason to publish, which saves a conversion. `deferred` counts them.

## 4. Fit and validate retail memory

- Measure ARM9 text, read-only data, static data, peak heap, stacks, and
  the platform's fixed cache and audio reservations. Start with compact
  generation and streamed ROM data. Consider packed instructions or native
  overlays for cold code, based on measured hot paths.
- Declare the heap the port's `boot()` allocates with `SNESDS_BOOT_HEAP`
  under `#if SNESDS_STOCK_RAM`. Every final 4 MiB link checks the
  [declared allocations](TOOLS.md#boot-heap). Name what
  streams, saves and other later allocations need with `SNESDS_HEAP_RESERVE`,
  and size sections from [`boot-heap --json`](TOOLS.md#heap-accounting).
- Check every packed page against the real slot capacity after linking.
  Measure peak pinned slots, loads, and evictions during gameplay and
  transitions. Include indirectly entered and resumable code in the plan.
  Use [scene keys and ranges](TOOLS.md#scene-routing) to select optional
  scene copies in the adapter. Set [`SNESDS_CODE_PAGES_DIR`](TOOLS.md#packaging-assets)
  for `make_nds.sh` to pack the linked images into the indexed `nitro:/pages.bin`,
  which the loader keeps open. Opening each image by name walks the NitroFS
  directory: with 1,728 images (288 pages for 6 slots) that lookup averaged
  6.4 ms of a 9.2 ms cold load, versus 0.2 ms for the archive index in the
  interpreter. The loader still reads loose `pXXXX-sN.bin` files when no archive
  is present, but packaging refuses them for a 4 MiB build. It compares the
  images of the archive with [the slots of the program](TOOLS.md#slots-of-code-pages).
- Stock-RAM builds keep the ARM7's 256 KiB decoded-sample cache in VRAM
  banks C and D, which the ARM9 maps to the ARM7 at startup. The index
  occupies 1 KiB. [Upload code placement](#arm7-upload-options) can
  reserve another 8 KiB at the start of bank C. The 256 KiB of
  main RAM this frees is a second run of ROM cache pages below the audio
  area, and the bottom-screen console uses bank H. The composite renderers
  need bank D, so they are limited to expanded-memory builds.
  [3D textures](#game-owned-3d-layer) and the Mode 7 capture take bank D
  back: the cache then holds 128 KiB (bank C). It decodes each BRR sample
  once and keeps it until the index (64 samples) or the space is full or a
  sound upload arrives, then starts over. A smaller cache only adds
  space-full flushes. Measure them with `-DSNESDS_ARM7_PCM_STATS=1` in
  `SNESDS_CFLAGS` (ARM9 and, through `build_arm7.sh`, ARM7; measurement
  only): the shared header (`SnesDsShared`) then ends with cache misses,
  decoded blocks, flushes by cause (upload, index, space), failed
  samples, peak and capacity bytes, decode time and peak, the longest
  S-DSP tick, starvation entries and the peak ARM7 load per second, in
  ARM7 timer ticks (33.5 MHz / 64). Confirm audio on real hardware. The [bank sweep](PERFORMANCE.md#executing-and-reading-from-vram)
  kept C and D assigned to audio throughout. It measured ARM9 access to G and I.
- On a single-screen stock build without packed IR or native code overlays,
  add `-DSNESDS_STOCK_RASTER_RESERVE=1` to `SNESDS_CFLAGS` to move both
  HBlank raster buffers out of ARM9 BSS. Apply it to all ARM9 files and
  rebuild the pager, renderer and memory panel together. The two buffers
  currently free 96.5 KiB of BSS. Their 104 KiB reservation occupies
  `0x023c6000` through `0x023dffff`, leaving 152 KiB of primary ROM cache
  (19 instead of 32 pages at 8 KiB). Use a page size that divides 152 KiB.
  The secondary cache, game stack, audio and rendering features are unchanged.
  Compare ROM page loads and frame times on the same route before keeping
  this trade. The default keeps the buffers in BSS.
- A game whose SPC upload callbacks write ARAM directly should record those
  writes through the upload helpers and declare
  `RTL_GAME_AUDIO_CAP_SPC_UPLOAD_TRACKED_WRITES`. Otherwise each upload needs
  a 64 KiB before-image from the heap, and the runtime prints a warning and
  cannot forward the callbacks' changes to the ARM7 when that allocation
  fails. A callback that needs ROM bytes must read through the pager
  (`RtlReadRom`): paged builds have no resident ROM pointer.
- A game whose ROM is small enough can keep it whole in RAM: build the core
  without `SNESRECOMP_ROM_PAGING` and the ARM9 with `SNESDS_ROM_PAGING=0`. Reads
  above `$8000` then index the image directly. Paged or not, the CPU bus takes
  those reads straight to the ROM offset without classifying the address first.
- Two generator and runtime options cut both time and size and are worth
  trying before any paging work: the compact shipping profile
  (`compact-code.json`, with `SNESRECOMP_COMPACT_SHIPPING=1` for the runtime, the
  generated code and the ARM9 build alike) and `SNESRECOMP_FAST_BUS`
  (snesrecomp-go `docs/PROJECT_INTEGRATION.md`, "Bus specialisation"). Check a
  shipping build's WRAM and pixels against the bring-up build on the desktop
  first: it has no trace to debug with.
- **ITCM placement for promoted routines.** When `SNESDS_ITCM_LIST` is exactly
  `$SNESDS_ROOT/itcm_runtime.txt,$SNESDS_ROOT/itcm_compact.txt`, the ARM9
  build adds [itcm_promoted.txt](itcm_promoted.txt) to the seed. This group
  used 4,724 bytes before linker veneers in a stock ARM build. A custom
  list, an empty selection or disabled placement stays under port control.
  Include the file explicitly in a custom seed if there is room. With
  [execution profiles](TOOLS.md#itcm-from-execution-profiles) the build adds it
  to custom lists too, and `fit` moves out what does not pay. Check the
  final map and the boot heap after every change.
- **ITCM.** `itcm_runtime.txt` lists the runtime functions every game's frame
  runs through: the scanline loop, plain returns, dispatch, the bus (about
  13 KB of the 32 KB). `itcm_compact.txt` adds the entry points only compact
  generated code calls (about 2 KB); a game generated without
  `--compact-code` lists `sr_call_enter` and `sr_call_leave` in its own list
  instead. Give the lists to the link, the port's own last, comma-separated,
  in `SNESDS_ITCM_LIST`. A `?` before a name marks a function only some
  configurations have. On one game the lists were 7% more frames in the same
  time; on another, whose list was already full, the rebuilt list and the
  runtime changes together were 9.5%. `-DSNESDS_SCANOUT_ITCM=1` adds the DS
  layer's per-line capture (about 0.7 KB). The linker fails when ITCM
  overflows: check the fit in `build/game/game.map`.
- **Shared bus layout.** A port that opts into all four of
  `SNESDS_ITCM_EXECUTOR`, `SNESDS_ITCM_TRANSFERS`, `SNESDS_LTO_ITCM`
  and `SNESDS_FAST_RESIDENT` requests the shared layout. Regenerate with
  a matching runtime. Bus level 2, compact shipping, a split executor with
  secondary calls and repeated eligible memory accesses are needed for the
  packed executor savings. The transfer section also holds routed script
  returns and, where linked, DSP-1 projection math and state. Other video
  dispatch functions can move back to main RAM.
  `SNESRECOMP_HAS_SHARED_BUS` signals runtime support only. Stale output
  or different handler selections may save no space. Check the final ITCM
  map against 32 KiB on every build, including release. To keep the older
  layout set `SNESRECOMP_SHARED_BUS=0` across the build. Compare identical
  generated sources and record both code and data placement when timing.
- `-DSNESDS_VIDEO_M7_TILE0=1` enables the experimental Mode 7 tile-zero
  backdrop. It uses the second affine background and an HBlank window to
  show tile zero outside a non-wrapping Mode 7 map when M7SEL requests it.
  The indexed path supports this option alongside sparse uploads and
  `SNESDS_VIDEO_M7_VRAM_G`. Ordinary lines keep their original BG3 origins.
  When the second background is needed, the renderer enables it two rows
  early where the layer is free, with transparent samples until the split.
  The tile-zero map shares slot 3 with text and uploads in VBlank.
  - When both window masks are constant, two copies of the nine-word
    stream plus a restart row use 13,860 bytes in bank G.
  - With changing masks and fixed scroll, DMA 1 supplies the masks from
    RAM. DMA 0 still reads the nine-word affine stream from bank G.
  - With moving scroll as well, the complete eleven-word stream stays in
    RAM. Its 16,940 bytes exceed bank G. A late VBlank can also fall back
    to RAM. All paths keep the repeat frames and restart row.
  - A scanline that needs conflicting tint and track windows keeps the
    existing tint and skips fill. Test the split, overlays, both edges and
    frame timing with the port's own inputs before enabling this option.

- `SNESRECOMP_FAST_BUS` defaults to 1 here (bank-zero bus entry points; see
  snesrecomp-go `docs/PROJECT_INTEGRATION.md`). A port's `core.mk` raises it to
  2 for its runtime objects and shared compact code. Note that `SNESDS_CFLAGS`
  reaches the DS layer's files only: a define for the runtime or the generated
  code goes through the port's `core.mk`.
- Line capture tracks `g_sr_ppu_reg_gen` and `g_sr_ppu_window_gen`. Mid-frame
  port writes to PPU fields must bump the appropriate counter in
  `platform_hooks.h`. With `SNESRECOMP_HDMA_REPEAT_FAST`, runtimes providing
  `sr_ppu_line_generation()` can reuse a line after identical HDMA window
  bounds or unobserved BG2 horizontal scroll pairs. A window-only change
  still checks the derived visibility and bounds, even alongside repeated
  scroll writes. Both raw counters still count writes and the scroll
  latches advance. Mode 7 matrices and OAM keep their independent checks.
- `snesds_runtime_config.h` keeps a 64-entry ring of the guest blocks last
  run, which every block writes and which is only ever read out of a RAM dump.
  A port that does not use it can define
  `SNESRECOMP_BLOCK_TRACE_MODE=SNESRECOMP_BLOCK_TRACE_LATEST` for the core and
  the generated code: one store of the current block. On one game that was 2%
  more frames and 72 KiB less code.
- Run the ROM-free cartridge in melonDS interpreter mode with the retail
  memory map and verify the log reports 4 MiB and JIT off. Expanded-memory
  runs can isolate correctness problems during bring-up.
- Replay the reference routes and compare exact frame, WRAM, and top-screen
  pixels. Record sound checks, load counts, and gameplay FPS over sustained
  windows. Record transition delays separately. Check a DLDI-enabled
  flashcart on hardware before claiming hardware support.

### Runtime units compiled for size

[runtime-cold-sources.txt](runtime-cold-sources.txt) lists the units of the
portable runtime whose code this platform rarely enters: the video hardware
draws the picture, the ARM7 plays the sound, and nothing asks for saved states
or digests during play. A port builds them as Thumb `-Os` with two lines in its
core makefile, after its own per-file settings:

```make
include $(SNESDS_ROOT)/tools/cold_runtime.mk
$(eval $(call snesds_cold_runtime,$(OUT)/rt/,CFLAGS CXXFLAGS))
```

The first argument is what the makefile puts before `src/snes/ppu.o`, the second
the variables its compile commands use. The options are appended, so they win
over what the port set before.

**The same C runs, compiled differently.** The setting may change size and
speed and never a result. Functions of these units that a frame does run, such
as register writes and DMA beside the software renderer, carry
`SNESRECOMP_HOT_OPTIMIZE` in the runtime. In a cold unit the configuration
header keeps them in ARM `-O2`, so no port has to name them.

- A port that runs a unit of the list during play keeps it as a third argument,
  for example `src/snes/ppu.c` when it draws lines in software
  (`SNESDS_VIDEO_SW`, `SNESDS_VIDEO_DUAL_SCREEN`, `SNESDS_RASTER_COMPOSITE`). A
  name that is not on the list stops the build.
- `SNESDS_COLD_RUNTIME=0` in the environment turns it off for a comparison.
  Start from an empty core folder.
- `build_arm9.sh` writes `build/game/runtime-units.txt`, with the bytes of every
  unit as ARM and Thumb, taken from the link. The last line is printed. A cold
  unit that is mostly ARM is marked `compiled for speed`: the makefile does not
  use the list yet.
- A unit joins the list for a static reason: the platform does its job elsewhere,
  or only boot, saved states or diagnostics call it. Execution profiles
  (`--arm9-profile`) of every port then check that reason. A function with a
  real share of a frame needs the attribute, or its unit stays off the list.
- If the hardware draws every line, also define `SNESRECOMP_PPU_HARDWARE_ONLY=1`
  in `SNESDS_RUNTIME_DEFS`. It removes the line renderer and its workspace.

## Measuring optimizations

When using `code-layout`, regenerate the region inventory with the same
compiler as the game. Recent reports supply `from_block`, `target_m` and
`target_x`. These let the tool weight a call by its actual loop and the
widths reaching the target, including calls after a mode change. Older
inventories use the instruction PC and caller entry widths. Treat the
weights as layout hints. Check linked sizes and cache misses alongside
modeled work on the same replay before drawing a performance conclusion.

Start with the [hardware measurements](PERFORMANCE.md), the
[synthetic probe](diagnostics/README.md) and the optional
[melonDS runners](patches/melonDS/README.md).

Use `docs/OPTIMIZATION_HANDOVER.md` in the same snesrecomp-go revision
that generated the port. The guide covers the memory budget, execution
strategies and performance checks. For scanline and HDMA work, see
`docs/PROJECT_INTEGRATION.md` in that checkout.

## ARM7 upload options

Set `SNESDS_SPC_BATCHING=upload` for packet transport during verified
uploads. Normal port accesses stay in lockstep. Append these options to
`SNESDS_ARM7_CFLAGS` as needed and rebuild ARM7.

| Option | Behavior |
| --- | --- |
| `-DSNESDS_ARM7_IPL_HANDSHAKE=0` | Default. Keep the guarded native IPL slice without computing whole byte handshakes. |
| `-DSNESDS_ARM7_IPL_HANDSHAKE=1` | Compute one byte and its first observable echo for a verified steady-state transfer. |
| `-DSNESDS_ARM7_IPL_HANDSHAKE=2` | Compute successive safe bytes in one call. Preserve timers, token rollover, echo timing, pending writes and port evidence. Resume ordinary polling at the first unsupported byte. |
| `-DSNESDS_ARM7_PACKET_BURST=1` | Group unobservable polls in a sound RAM driver until a port write or stop. This is independent of IPL acceleration. |
| `-DSNESDS_ARM7_UPLOAD_VRAM=1` | In a stock PCM-in-VRAM build with packet transport, place upload routines in the 8 KiB after the 1 KiB index. This reduces decoded sample capacity by 8 KiB. Other builds keep the usual cache size. |

Both handshake modes require native IPL support and the mapped boot loop.
A write to CONTROL can unmap the ROM partway through a packet. Recheck
visibility on every entry. The computed run excludes I/O stores so it cannot
change the mapping internally. For a scalar control set
`-DSNESDS_ARM7_NATIVE_IPL=0` and leave burst polling off.

With VRAM placement, map bank C to ARM7 before publishing the shared
header. `Spc7_Pump` copies the linker section `.vram7_text` once, before
signalling readiness. Check its size in `build/arm7-stock/arm7.map`.
The linker enforces the 8 KiB limit. Leave placement off on a port that
reclaims bank C, has insufficient space or depends on the full PCM cache.

Run `sh tools/spc7_packets_test.sh` and `sh tools/spc7_transfer_test.sh`
from the platform checkout. The first checks both modes, including
`unmap_during_packet`, against individual beats. The second compares
randomized multibyte transfers and continued execution with the interpreter.
Check audio playback, stack space and upload time on hardware before relying
on a timing gain. Earlier 4 MiB interpreter trials on the development branch
reduced a boot ROM upload from 11.7 to 3.5 seconds in one port and from 12.9
to 3.9 in another. A driver in sound RAM can see different results.

## Split hardware scanout

`SNESDS_ARM7_PCM_BANK_D=1` maps D at ARM7 slot zero before publishing
the shared header. The 128 KiB window keeps the PCM index and optional
upload code at their existing addresses. C backs sub backgrounds and
I backs two interleaved 8 KiB sprite name tables. The console uses map block 22 and tile base 3.
Measure peak usage with `SNESDS_ARM7_PCM_STATS=1` before adopting this
layout. It excludes texture bank D, Mode 7 capture and the separate
`SNESDS_TOUCH_MENU` implementation, which uses banks H and I.

`SNESDS_VIDEO_SPLIT_LCD=1` additionally lets the port implement
`SnesDs_SplitViews` from `include/snesds_split.h`. Supply two ordered,
non-overlapping 256-wide viewports within 224 rows, each at least 96
rows tall, or return false for ordinary scanout. This path targets
indexed, sparse, absolute Mode 7 capture with tile-zero fill, colour
windows, two OBJ snapshots and optional Mode 0 text bands. Use
`SNESDS_STATS=0`. Call `SnesDs_VideoHalt` before a port-specific fatal
report. The platform also calls it on exit and abort.

By default a view scales its rows to the LCD. To keep native proportions,
supply an `extend` callback. It receives the captured affine rows and
space for `192 - top - rows` new rows. Keep the first four words in
the same PA, PC, X, Y format as the capture. The renderer uses the
last source row's layer controls for the extension. The colour window
stays within its source interval, shifted by `window_y`. Set
`lead` for additional text scenery above the first source row.
`overlay` pins selected text layers at the LCD offset `overlay_y`. `hide` masks
unwanted text layers for this view. Both masks use source BG bits.
A port may also supply `object_y` to position native-size sprites
independently of background scaling. To admit selected objects into
the top margin, set `above_count` to the number of eligible leading
OAM slots and provide an `above` filter. The filter receives the slot,
raw position, size and tile/attribute word. Matching objects may have
negative source origins, including when their Y coordinate wraps.

The descriptor is cleared before each call. Set `bands` when returning
false to use the preconfigured single-screen crops immediately. A port
can supply a first-field `object_x` function and a Mode 0 `text_index`
function on either layout. Both object placement functions receive
source coordinates. Remap text cells only within each 32-cell row.
The permutation must be stable for a given function pointer. Changing
the pointer invalidates the converted maps, including unchanged cells.

A native paired view may set `effect` and `effect_key` for text runs
with three shared 64×64 Mode 0 maps. Use a static `SnesDsTextEffect`.
On the preparation thread, derive any supplemental data from the
read-only staged map and 8bpp characters. Check source and destination
ranges with `SnesDs_TextMapChanged` and `SnesDs_TextTilesChanged`.
Return zero to skip uploads, or flags for the VBlank callback. Refresh
all resources on reset. Keep the prepared data stable until publication.
The VBlank callback receives separate main and sub targets. The sub
target aliases the two maps. Only write unused paired cells, characters,
extended palette entries and the free part of screen block 20 (bytes
256–2047). The run callback can shorten a text span, change the low
half of its BG2/BG3 control word, update scrolls and mask layers.
The scanout caches the resulting spans and writes both DMA repeats.
Ordinary screen layouts and entirely affine views skip run processing.

A port can replace the sub display on either layout with a static
`panel`. The renderer calls it at publication during VBlank on entry
and on changes of `panel_key`. Keep the drawing routine short and use
only its captured key. It gets a 32×24 map at block 21, tile base 3
and the standard sub BG palette. Preserve tiles 0–127 for the console.
During paired output, graphics updates continue behind the panel.
Returning to the sub view restores its palette and scanline streams.

Set `system_panel` to `kSnesDsSubDebug` to expose the system console or
`kSnesDsSubOff` to blank the bottom screen and turn off its backlight.
Both override the port's panel and leave the main viewport active. Return
to `kSnesDsSubNormal` on a new touch. Leave statistics enabled for the live
debug display. On halt the platform restores the console and backlight.
Call `SnesDs_VideoHalt()` before writing a custom fatal report to preserve
that report through a subsequent abort.

Ports using a paged cartridge can call `SnesDs_TryPrefetchRom(offset)`
once from `SnesDs_SplitViews` to hint a normalized cartridge byte offset.
The call uses the existing page cache. It skips the read if the page is
resident, the previous picture has already committed, or there are fewer
than 40 visible scanlines left. A cold read is synchronous, so measure
storage latency and check both total misses and missed refreshes.
Keep prediction, offsets and rate limiting in the port.

Poll touch input in the port after the regular host scan. Keep camera,
input and object policy in the port. No callback may modify guest state.

The two engines share converted maps and tiles. Each has a separate
palette, OBJ list, window state and affine origins. Mode 0 layers must
share a character base and map for the sub engine. Sub BG uses KiB 0–16
for affine characters, 16–24 for a text map, 24–40 for the affine map,
40–41 for the fill map and 64–128 for text characters. Bank H holds
extended palettes. The two DMA tables share the raster palette buffer
with unsplit frames. Each published table includes a repeat and a guard
row. Verify both screens and audio under load on retail hardware.

### Optional RAM sharing and raster timing

Use these ARM9 definitions in SNESDS_CFLAGS after profiling a port. They are independent of the compiler and off by default.

* `SNESDS_RASTER_ROM_BYTES` adds whole ROM page slots in unused palette raster scratch. The paged reader borrows memory only while the displayed frame permits it. The renderer invalidates borrowed mappings synchronously before preparing palette DMA or clearing scratch. Split LCD, separate stock raster reservations and Mode 7 fill or step DMA are incompatible. Check the final link and count the extra slot metadata in RAM.
* `SNESDS_REPEAT_TILED_RASTER=1` duplicates tiled line tables so a delayed VBlank can defer an upload and repeat the displayed tables. This needs two raster copies and a single tiled output. Subtractive palette DMA has a single source and is excluded. An upload already in flight can still overrun. Consider sparse tile updates for scenes with frequent small changes.
* With both options enabled, the stats panel reports the interval percentage spent on ROM page I/O, late IRQ count and late upload count. These counters exclude unrelated file reads.
* `SNESDS_APU_STAGE_WORDS` sets ARM9 message staging capacity in 32-bit words. The default is 8192. Values down to 4098 must still fit every enabled message. Smaller buffers can trigger earlier publication. Repeat the ARM7 port tests with the chosen flags.

### Tiled scanline tables in main background VRAM

`SNESDS_TILED_RASTER_VRAM=1` is an opt-in ARM9 setting for a single tiled output. It requires `SNESDS_REPEAT_TILED_RASTER=1` with two raster copies. Reserve the last 16 KiB of the 256 KiB main BG space exclusively for this feature. Mode 0, Mode 2 tilt and 3D layers must be disabled. The normal BG2 band ends just below the reservation. No sprite bank or ARM7 space is required.

Each line table owns one 8 KiB page. Simple scenes with changing scroll or layer visibility use DMA1 for scroll and DMA2 for display control. Do not borrow those channels during visible lines. The renderer stages a complete page including a repeated scan and the final row-zero guard before publishing. Windows, affine transforms, changing BG control words, per-line brightness and palette subtraction retain the general path. With sparse updates enabled the primary tiled layer also changes character pages on same-base edits when the spare is available.

With the ROM loan stats panel enabled, Lost counts VBlanks where the raster channel expected for a local page was disabled. The count is cumulative modulo 1000. It does not detect a late transfer on an enabled channel. `tools/video_tiled_test.c` exercises page separation, row order and DMA assignment.

### Grouping live SPC polls

Ports that already batch APU polls can enable `-DSNESDS_ARM7_LIVE_BURST=1` in SNESDS_ARM7_CFLAGS. This leaves the wire format and 32-beat limit unchanged. The first read handles any outstanding echo. If it misses, the interpreter can run across unobservable beats until an output write or STOP/SLEEP. It then finishes the precise scalar beat and checks the remaining reads individually. A pending PC swap or stopped CPU retains the ordinary path. This is separate from packet burst mode. Run the scalar comparisons in `tools/spc7_packets_test.sh` and the live ring suite with the flag enabled before adopting it.
