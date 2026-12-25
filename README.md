# snesrecomp-nds

**Nintendo DS platform support for statically recompiled SNES games.**

[Compatibility](COMPATIBILITY.md) · [Porting checklist](PORTING.md) · [Go tools](TOOLS.md) · [Performance on hardware](PERFORMANCE.md) · [Timing probe](diagnostics/README.md) · [melonDS patches](patches/melonDS/README.md)

`snesrecomp-nds` connects a game built with [snesrecomp-go](https://github.com/DerrickGold/snesrecomp-go) to the DS display engines, audio hardware, input and storage. Each port builds its own `.nds` cartridge from generated code and a small game adapter. The package has no ROM browser or general-purpose SNES CPU emulator.

**The target is the original Nintendo DS and DS Lite in retail mode, with 4 MiB of main RAM.** DSi and 3DS variants are outside the support target. The build defaults to retail memory. Set `SNESDS_STOCK_RAM=0` before sourcing `tools/env.sh` only for a 32 MiB emulator experiment.

## Example port

[FZeroDS](https://github.com/DerrickGold/FZeroDS) shows how to build a 4 MiB DS port with `snesrecomp-go` and `snesrecomp-nds`. Start with the [build guide](https://github.com/DerrickGold/FZeroDS/blob/main/BUILDING.md) and [game adapter](https://github.com/DerrickGold/FZeroDS/blob/main/port/game.c). The [porting notes](https://github.com/DerrickGold/FZeroDS/blob/main/PORTING.md) explain how the port handles Mode 7 scanlines, runs audio on ARM7 and loads the player's ROM from a flashcart.

## What runs where

| Component | Work it handles |
| --- | --- |
| [ARM9](arm9/) | Runs the compiled game, translates SNES video state to DS layers, sprites and scanline effects, reads input and manages storage. |
| [ARM7](arm7/) | Runs the SPC700, decodes BRR samples and schedules DS sound channels. It can return real sound-port replies to the ARM9. |
| [Memory tools](cmd/snesds/) | Lay out code in tightly coupled memory, pack compact instruction records, build native overlays and index files for NitroFS. Each port can choose the pieces it needs. |
| [Game adapter](include/snesds.h) | Supplies the game module, boot and interrupt hooks, input mapping, the ROM's path, save policy and any game-specific viewport or sound logic. |

The DS displays 256 × 192 pixels. A port can select a crop, position its HUD independently and enable specific renderer features. SNES and DS layer priorities, windows, color math and audio differ. Check the [hardware compatibility matrix](COMPATIBILITY.md) for background modes, raster effects, audio limits and optional features. Compare representative scenes and sound against a desktop reference before enabling shortcuts.

Ports can opt into [drawing between game frames](PORTING.md#drawing-the-3d-layer-at-every-refresh) or a [touch menu](PORTING.md#touch-menu) on the bottom screen. Each feature is off by default. The menu can also adjust volume when ARM7 owns the master gain.

## Try it without a game

Use a POSIX shell, Go 1.27.4 or newer, a host C compiler and [BlocksDS](https://blocksds.skylyrac.net/) installed through Wonderful. The scripts default to `/opt/wonderful`. Override `WONDERFUL_TOOLCHAIN`, `BLOCKSDS` or `BLOCKSDSEXT` before running them if needed.

Place the two repositories side by side. For an existing checkout, set `SNESDS_RUNTIME` to the absolute path of its `runtime/` directory instead. The commands below use the tested compiler and runtime revision.

```sh
git clone https://github.com/DerrickGold/snesrecomp-go.git
git -C snesrecomp-go checkout --detach d27926f65975087f121337d9ea94ca3ae449ce28
git clone https://github.com/DerrickGold/snesrecomp-nds.git
cd snesrecomp-nds

go test ./...
cc -std=c11 -O2 tools/video_updates_test.c -o /tmp/snesds-video-test
/tmp/snesds-video-test
cc -std=c11 -O2 tools/video_plane_test.c -o /tmp/snesds-plane-test
/tmp/snesds-plane-test
cc -std=c11 -O2 tools/video_blank_test.c -o /tmp/snesds-blank-test
/tmp/snesds-blank-test
cc -std=c11 -O2 -Iinclude tools/video_split_test.c -o /tmp/snesds-split-test
/tmp/snesds-split-test
cc -std=c11 -O2 tools/video_refresh_test.c -o /tmp/snesds-refresh-test
/tmp/snesds-refresh-test
cc -std=c11 -O2 -Iinclude tools/touch_menu_test.c -o /tmp/snesds-menu-test
/tmp/snesds-menu-test
sh tools/gsu_test.sh
sh tools/runtime_capability_test.sh
sh tools/rom_options_test.sh
sh tools/spc7_lockstep.sh
sh tools/spc7_ports_test.sh
sh tools/spc7_packets_test.sh
sh tools/spc7_transfer_test.sh
for guard in 0 1; do
    cc -std=c11 -O2 -Iinclude -Itools/host -Wno-pointer-to-int-cast -Wno-attributes \
        -DSNESDS_DSP_MIX_GUARD=$guard tools/dsp7_tick_test.c -o /tmp/snesds-dsp-test
    /tmp/snesds-dsp-test
done
sh diagnostics/build.sh
```

The Go tests use only the standard library. The video tests check colour plane placement, blank-line DMA, dirty masks, sparse Mode 7 writes against full plane copies, affine steps across signed limits and origin wrap, and tile-zero clipping, masks and layer activation. The Super FX test covers resident, shadowed, paged and indexed cartridge reads. The ROM test covers the page cache and which ROM a program accepts. The ARM7 test checks instruction results, timing and upload boundaries against the portable SPC700. The packet and transfer tests compare [upload optimizations](PORTING.md#arm7-upload-options) with individual SPC polls, including a mid-packet boot ROM unmap. They check clocks, acknowledgments, pending writes, memory and register state. The last command builds **`build/nds/diagnostics/SnesDsTiming.nds`** from synthetic data. Run it on a writable flashcart or use the [4 MiB interpreter runner](patches/melonDS/README.md). The [probe guide](diagnostics/README.md) explains the CSV, including storage, DMA, compression, ARM7 contention, VRAM transfer timings and pixel checks for affine scanout.

The DSP test checks that short bursts of SPC time advance envelopes
and process key-off events under mute. It checks volume recovery with
the mixer guard enabled and disabled.

The live port test runs the ARM9 queue and ARM7 interpreter together on
the host. It checks synchronized reads, [optional early echo replies](PORTING.md#optional-live-port-timing),
upload boundaries and the delay between sound commands. To trace when a
game writes a byte, when ARM7 accepts it and when the SPC700 first reads
it, use the opt-in [sound command trace](diagnostics/APU_RECEIPTS.md).

During hardware Mode 7 scanout the renderer gives ARM9 main RAM priority.
On leaving the affine scene it restores the previous priority. See the
[hardware measurements](PERFORMANCE.md#main-ram-priority-during-mode-7)
and [capture guide](diagnostics/MODE7.md) for the comparison, the
`SNESDS_VIDEO_M7_KEEP_PRIORITY=1` override and how to investigate missed
scanline transfers. The host video test covers both initial priorities,
scene changes and preservation of card ownership.

## Host tools

[`snesds`](TOOLS.md) provides the overlay, compact record, linker, cartridge and diagnostic commands. It uses the same Go version as `snesrecomp-go` and has no external Go dependencies. The build scripts use [`tools/snesds`](tools/snesds) automatically. Go runs on the build machine. The ARM7 and ARM9 programs remain C and assembly.

```sh
sh tools/snesds --help
sh tools/snesds fit --help
sh tools/snesds code-pages split --help
```

For repeated builds, [compile the CLI once](TOOLS.md#run-the-tools) and set `SNESDS_TOOL`. Ports upgrading from the individual scripts need to [update their build wrappers](TOOLS.md#updating-a-port).

### Plan fast memory and overlays with `snesds fit`

[`fit`](TOOLS.md#automatic-placement-with-fit) uses the recompiler's static
program report and a trial ARM9 link to decide which helpers and guest
routines fit in the 32 KiB instruction memory (ITCM). It uses linked sizes
and estimated work per byte. It needs no replay. The compiler produces
portable C and the DS tool handles the memory layout.

For a port that already uses an ITCM list, add `-O2 --program-report build/fit/program.json`
to its existing full regeneration command. Keep the other game and runtime
options. Before invoking the usual ARM9 driver from the game's directory, set

```sh
export SNESDS_FIT_REPORT=build/fit/program.json
# Keep the port's existing SNESDS_ITCM_LIST and other build settings.
sh "$SNESDS_ROOT/tools/build_arm9.sh"
```

The driver compiles once, plans placement, then links the final image with
the normal memory limits. Inspect `build/game/fit.json` and
`build/game/itcm.txt`. Unset `SNESDS_FIT_REPORT` for the original list.
List placement alone does not create overlays. For a paged game, use the
[page plan and budget workflow](TOOLS.md#automatic-placement-with-fit) to
move ordinary fallback bodies to overlays and limit the number of fast
bodies if the resident image still exceeds the available heap budget.

For compact builds, [automatic executor splitting](TOOLS.md#automatic-packed-executor-placement)
can retry with fewer handlers, one at a time for a near miss, while the
measured split is too large.
Source `tools/fit_arm9.sh` and pass
`snesds_fit_arm9` the port's CPU generation and core build function.
The compiler supplies handler counts. `fit` checks that regeneration
preserves the counts and measures each proposed prefix before placing
it. This also works with grouped address families on compilers that
report `auto_split` for them.

Every final stock link through `tools/build_arm9.sh` checks the
[declared startup heap](TOOLS.md#boot-heap) and writes
`build/game/fit-final.json`, even when placement planning is off.

Guest `-O2` and `-O3` enable promotion. Optional `-fdrop-unreached` is a
separate size trade-off. Check computed transfers and host entry points
before using it. Keep the placement policy constant when measuring a
compiler change.

## Add the platform to a port

Pin compatible revisions of both repositories in the game project. The platform can live under any directory name. Platform functions use `SnesDs_`, types use `SnesDs` and build options use `SNESDS_`. If you are upgrading an existing port, [update its adapter and rebuild generated code](TOOLS.md#updating-a-port). A typical game build starts in its own working directory with these settings.

```sh
export SNESDS_ROOT="$PWD/third_party/snesrecomp-nds"
export SNESDS_RUNTIME="$PWD/third_party/snesrecomp-go/runtime"
export SNESDS_ROM_PAGING=1
export SNESDS_ROM_SHADOW=0
export SNESDS_SPC_BATCHING=off
. "$SNESDS_ROOT/tools/env.sh"
```

1. Generate the game with `v2regen regen --compact-code` using the game's own ROM analysis and bank configuration. Compile the core against [runtime-sources.txt](runtime-sources.txt). Add [DSP-1](runtime-dsp1-sources.txt) or [experimental Super FX](PORTING.md#experimental-super-fx) support only when the cartridge requires it. Super FX ports can include [the optional ITCM helper list](itcm_superfx.txt) when space permits. A port that draws a coprocessor's scenes with the DS 3D engine can show them through the [game-owned 3D layer](PORTING.md#game-owned-3d-layer) (`SNESDS_3D_LAYER`, off by default). A game whose picture changes less often than every SNES frame can [present on change](PORTING.md#present-on-change) (`SNESDS_PRESENT_ON_CHANGE`, off by default), which also caps guest frames at the SNES rate. Use `SNESDS_RUNTIME_DEFS` and matching paging settings, including `SNESRECOMP_ROM_PAGING=1` for streamed ROM reads.
2. Implement [`SnesDsGame`](include/snesds.h) and call `SnesDs_Run`. Start with `spc_live_ports` enabled. Keep the original sound handshake until a driver-specific shortcut matches the reference.
3. Set `SNESDS_CORE_LIB` and `SNESDS_PORT_DIR` for the game. Build [ARM7](tools/build_arm7.sh) and [ARM9](tools/build_arm9.sh) under the same configuration. [Package the cartridge](tools/pack_cartridge.sh) with the port's NitroFS tree. Keep the [memory layout](PORTING.md#memory-layout) consistent across the core, both processors and packaging.
4. For an external ROM, supply its path in `external_rom`. The program accepts only [the ROM that its generated code names](TOOLS.md#the-rom-of-a-cartridge), without a copier header. This takes a compiler that writes `g_sr_rom_identity`, newer than the revision above. Code of an older one is packaged only with `rom.sfc` inside. Pass the launch path when available so the runtime can look beside the cartridge. Keep game data and firmware out of the shared source tree.
5. Test reset, gameplay and transitions on the same inputs. Compare WRAM, pixels and audio separately. Check the link map and peak allocations, then time a sustained scene on hardware.

The [audio checklist](PORTING.md#2-start-with-spc-on-arm7) explains how to test the optional IPL handshake and grouped packet polls. Leave transfer batching off until you have checked your driver's timing.

The [full checklist](PORTING.md) covers renderer switches, sound uploads, overlays, ROM paging and validation. The [performance guide](PERFORMANCE.md) explains why a smaller executable, fewer instructions and faster frames can lead to different choices.

## Licensing

Project-authored platform code is covered by the [MIT license](LICENSE). See [third-party notices](THIRD_PARTY_NOTICES.md) for the linker files, runtime dependencies and separately licensed melonDS patches. This repository contains no game ROMs or cartridge firmware.
