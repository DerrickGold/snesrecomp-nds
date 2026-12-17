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
- The external APU backend combines adjacent advances at the end of a
  frame before they reach the ARM9 queue. Port reads, writes and explicit
  transfers retain their deadlines. For comparison, add
  `-DSNESRECOMP_COALESCE_EXTERNAL_APU=0` to the runtime definitions.
  This setting is independent of `SNESDS_SPC_BATCHING`.
- For games with per-line DMA, try exporting `SNESDS_ARM7_LOCAL_IRQ=1`
  before sourcing `tools/env.sh`. Rebuild ARM7 and repack the cartridge.
  This opt-in keeps the BlocksDS interrupt dispatcher, four scheduler
  helpers and frequently used voice updates in ARM7 local RAM. The 1 kHz
  audio timer still runs. ARM7 publishes its cumulative timer cost once
  per VBlank. Input sampling stays at VBlank.
  The build uses a private copy of the SDK archive and disables GCC's
  branch probability guesses for the SPC file to fit the local code.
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
- Individual live port accesses are the default. After validating a game
  against that path, set `SNESDS_SPC_BATCHING=polls` before sourcing
  `tools/env.sh` to batch recognized port-compare waits, or set
  `SNESDS_SPC_BATCHING=packets` to also batch payloads and tokens. Rebuild
  the game core and both ARM programs together when changing modes.
  Set `SNESDS_SPC_BATCHING=off` to use individual accesses.
  Set `SNESDS_SPC_BATCHING=upload` to enable the packet transport without
  batching general port polls. This lets an adapter opt in only during a
  verified upload and use individual accesses for all other audio.
  The upload mode includes a guarded native slice for the shared SPC700
  boot ROM. Use `SNESDS_ARM7_CFLAGS=-DSNESDS_ARM7_NATIVE_IPL=0` to compare against the
  interpreter with the same packet transport. Rebuild ARM7 after changing it.
  In the steady state of that loop the ARM7 computes each handshake instead
  of interpreting it, with the same cycles, ARAM, registers and port evidence
  (`tools/spc7_transfer_test.sh`). F-Zero's startup upload took 11.7 s in the
  4 MiB interpreter runner before and 3.5 s after, Mario Kart's 12.9 s and
  3.9 s. Uploads through a game's own uploader in ARAM still poll.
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
- For a known driver, validate `SnesDsGame.spc_port_write` against the real
  driver before using it as a fast ARM9 reply policy. The actual SPC700 and
  audio output still run on ARM7. A null policy with live ports disabled
  leaves SPC execution on ARM9 for reference diagnostics.
- Track startup upload progress, SPC cycle count, real port replies, and ring
  stalls. Capture DS audio during the actual boot and game checkpoints. Verify
  the title music, effects, and at least one later sound-bank or scene
  transition. Live replies require interprocessor synchronization. Measure
  their cost before deciding whether the driver needs a faster policy.

## 3. Wire the game adapter and external ROM

For a DSP-1 cartridge, append `runtime-dsp1-sources.txt` to the base
`runtime-sources.txt` when assembling the ARM9 core source list. Use the
adapter to attach the firmware or translated program after ROM load.
Both manifests list paths relative to the snesrecomp-go runtime. Ports
with ordinary cartridges build the base manifest.

- Register reset and interrupt dispatch and implement the frame yield or
  polling seam used by the recompiled mainline. Validate NMI/IRQ transitions
  and coroutines against the host reference.
- Set `external_rom` to `fat:/<game>.sfc` and `external_rom_sha256` to
  the exact headerless ROM digest. Build with `SNESDS_ROM_PAGING=1`,
  `SNESDS_ROM_SHADOW=0`, and `SNESRECOMP_ROM_PAGING=1` in the runtime
  compilation so cartridge reads use the filesystem page cache.
- Package the default `.nds` without a ROM file in NitroFS. Inspect the
  packaged file table. Use `SnesDs_ResolveLaunchPath` on `argv[0]` and pass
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

### Opt-in tiled-renderer features

These are off unless a game's build passes them in `SNESDS_CFLAGS`, so a port that
does not need them compiles the renderer it had.

- `-DSNESDS_VIDEO_MODE0=1` shows Mode 0 bands: up to three of the mode's 2bpp
  layers on DS BG0-2, as 256-colour text layers with extended palettes. A
  racing game's horizon above a Mode 7 floor is the case it was written for.
  The layers reuse the Mode 1 tile areas, so a frame shows Mode 0 layers only
  when no line shows a Mode 1 layer, and switching between the two reconverts
  the tiles. Each layer has one DS priority (BG1/BG2 in front of BG3/BG4);
  per-tile priority is ignored. A fourth enabled layer is dropped and counted
  in `g_snesds_video_hw_stats.layer_conflicts`.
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
  absolute origins. Both layouts stage all active streams in bank G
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

## 4. Fit and validate retail memory

- Measure ARM9 text, read-only data, static data, peak heap, stacks, and
  the platform's fixed cache and audio reservations. Start with compact
  generation and streamed ROM data. Consider packed instructions or native
  overlays for cold code, based on measured hot paths.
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
  is present.
- Stock-RAM builds keep the ARM7's 256 KiB decoded-sample cache in VRAM
  banks C and D, which the ARM9 maps to the ARM7 at startup. The first 9 KiB
  hold the cache's index and the ARM7's upload code (`ARM7_UPLOAD`, region
  `vram7` in `arm7/arm7.ld`). In the interpreter runner a nonsequential word
  access there, such as the fetch after a load, store or branch, takes two
  cycles, against nine in main RAM. Moving that code there cut F-Zero's
  startup upload from 5.1 s to 3.5 s. Confirm it on hardware. The 256 KiB of
  main RAM this frees is a second run of ROM cache pages below the audio
  area, and the bottom-screen console uses bank H. The composite renderers
  need bank D, so they are limited to expanded-memory builds. Confirm audio
  on real hardware. The [bank sweep](PERFORMANCE.md#executing-and-reading-from-vram)
  kept C and D assigned to audio throughout. It measured ARM9 access to G and I.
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
- The line capture trusts `g_sr_ppu_reg_gen` and `g_sr_ppu_window_gen`: with
  neither moved, a line repeats the one before without being looked at. Port
  code that writes PPU register fields directly, mid-frame, must bump the one
  that covers the field (`platform_hooks.h`).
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
