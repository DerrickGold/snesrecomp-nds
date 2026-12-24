# SNES feature support on Nintendo DS

[Setup](README.md) · [Porting checklist](PORTING.md) · [Hardware measurements](PERFORMANCE.md)

The target is the **original Nintendo DS and DS Lite with 4 MiB of main RAM**. This matrix describes the shared platform. A port still needs generated game code, a game adapter and its own validation. DSi and 3DS builds are outside the target.

| Status | Meaning |
| --- | --- |
| Supported | An implementation is available for the case described. Some features require adapter setup. |
| Partial | The platform handles a subset or uses an approximation. Check the limits in that row. |
| Experimental | An optional path for specific workloads. Compare output, memory use and timing before adopting it. |
| Unsupported | The named path has no implementation for this feature. |

## Display and backgrounds

The [hardware renderer](arm9/video_hw.c) captures SNES scanline state and translates it to DS backgrounds, sprites and HBlank transfers. A PPU register can be present in the runtime even when its visual effect has no DS equivalent. The table applies to the default single-screen hardware path. Pass optional video defines through `SNESDS_CFLAGS` when building ARM9.

| Feature | Status | Behavior and limits |
| --- | --- | --- |
| 256 × 192 display | Supported | `crop_top` selects 192 lines of the 224-line scene. The adapter can give the world, HUD and sprites different crop origins through [`SnesDsGame`](include/snesds.h). |
| Mode 0 | Partial | Enable `-DSNESDS_VIDEO_MODE0=1`. Up to three 2 bpp layers can appear when the frame has no visible Mode 1, 2 or 3 layers. Each gets one priority. A fourth layer is dropped. |
| Mode 1 tilemaps and scrolling | Supported | BG1 and BG2 use 4 bpp, BG3 uses 2 bpp. The renderer converts dirty tiles and handles 32- and 64-tile map dimensions, flips and per-line scroll. |
| Mode 1 priority and layer changes | Partial | Spare backgrounds can split high and low priority tiles. Both 4 bpp layers can split if BG3 and competing effects leave enough space. Other combinations can merge priorities. A separate BG2-only band can change tile and map sources. |
| Mode 2 | Partial | Enable `-DSNESDS_VIDEO_MODE2=1` for two 4 bpp layers, OBJ priorities and uniform scroll overrides from the BG3 offset table. A smooth vertical tilt is shown level at its middle height, or tilted with `-DSNESDS_VIDEO_MODE2_TILT=1`. See [renderer limits](PORTING.md#opt-in-tiled-renderer-features). |
| Mode 3 | Partial | Enable `-DSNESDS_VIDEO_MODE3=1`. BG1 becomes a 256-color layer that indexes CGRAM directly, and BG2 keeps the 4 bpp path. Both handle dirty tiles, 32- and 64-tile maps, flips, scroll and the OBJ priority order. A frame with an 8 bpp BG1 shows no BG3. Direct color and 16 × 16 tiles are unsupported. See [renderer limits](PORTING.md#opt-in-tiled-renderer-features). |
| Mode 4 | Unsupported | No hardware translation for this offset-per-tile mode. |
| Modes 5 and 6 | Unsupported | No high-resolution background path. |
| Mode 7 affine BG1 | Supported | The renderer de-interleaves the tilemap and pixels, tracks per-line origins and transforms, and handles flips, wrap and transparent edges. |
| Mode 7 tile-zero fill | Experimental | `-DSNESDS_VIDEO_M7_TILE0=1` uses another affine background and window. Some overlaps with a color window cannot be represented. Check the [measured cost](PERFORMANCE.md#tile-zero-fill-and-native-thumb-overlays). |
| Mode 7 EXTBG and direct color | Unsupported | The affine path presents one indexed layer. |
| Mosaic, interlace, pseudo-hires and general 16 × 16 background tiles | Unsupported | The hardware path has no general implementation of these features. Check the source scene against the desktop PPU. |

### Sprites, effects and timing

| Feature | Status | Behavior and limits |
| --- | --- | --- |
| OBJ tiles and OAM | Partial | Up to 128 square sprites at 8, 16, 32 or 64 pixels, with flips, palettes and priority mapping. DS sprite limits and ordering can differ from the SNES. |
| Mid-frame OAM replacement | Partial | `-DSNESDS_OBJ_TABLES=2` captures a second table. A sprite crossing the boundary appears whole. `split_top` and `split_lower` can select two 96-line bands on one screen. |
| DMA, HDMA and line IRQs | Supported | The runtime runs scanout and the game's handlers. Eligible DMA transfers have bulk paths. Remaining transfers use normal bus accesses. |
| Raster effects and mixed modes | Partial | HBlank tables drive selected scroll, affine, layer and window changes. A Mode 7 area can share a frame with Mode 1. Arbitrary mid-line writes and palette changes are outside the general mapping. |
| Layer and color windows | Partial | Mode 1 handles selected single-interval masks and color windows. Modes 2 and 3 can also combine two layer windows into a shared mask. `-DSNESDS_VIDEO_M7_WINDOW=1` approximates certain fixed-color additions with brightness inside the window. `SNESDS_VIDEO_M7_SPLIT_ADD` can use per-line backdrop addition on eligible mixed Mode 1 and 7 frames. [Renderer options](PORTING.md) |
| Color math | Partial | Add, half-add, fixed-color palette adjustments and selected subtraction effects depend on the available layers and palettes. Modes 1 and 2 show a fixed color added to the backgrounds, also inside windows that change per line. Mode 3 also maps fixed-color subtraction of white to a DS brightness decrease. Multiple overlapping blend operations, sprite math and rounding can differ. |
| Brightness and forced blank | Partial | Master brightness comes from the first displayed line. Forced blank there blacks the frame. In tiled frames, lines that are blanked further down are black if an HBlank DMA channel is free, otherwise they show the backdrop color. Per-line fade levels are unavailable. A layer that starts partway down the screen is turned on up to two lines early, where the DS does not show it yet (`EnableLayersEarly`); a layer that was off for fewer than two lines can still miss its first one or two. |

Some hardware runs have shown intermittent distortion during animated Mode 7 transitions. On eligible split frames, `SNESDS_VIDEO_M7_AUTO_STEP` gives the affine unit the next row's displacement in case an origin write arrives late. It cannot correct a late scale or window change. Check a rotating or scaling scene on a physical DS even if the emulator looks stable.

To diagnose a mismatch, compare the same frame in a desktop build. Inspect `g_snesds_video_hw_stats` in [`video.h`](arm9/video.h). `mode_frames` records which modes were seen. `layer_conflicts`, `unsplit_layers` and `priority_clamps` help distinguish resource conflicts from missing source graphics.

## Game execution, storage and input

| Feature | Status | Behavior and limits |
| --- | --- | --- |
| Recompiled 65C816 game code | Supported | The port supplies reset, interrupts, dispatch and frame integration. Compact builds can execute generated instruction records. Missing game targets have no general CPU interpreter fallback. |
| LoROM and HiROM | Supported | The portable runtime supplies mapping. Use the exact revision and headerless image expected by the generated code. |
| External ROM and NitroFS | Supported | [ROM lookup](arm9/rom_open.h) checks NitroFS first. For external loading, supply the FAT path. [The generated code names the ROM](TOOLS.md#the-rom-of-a-cartridge). With a launch path, the loader first looks beside the cartridge. [ROM paging](arm9/rom_shadow.c) requires a page-aligned, unexpanded payload. |
| SRAM and saving | Partial | The portable runtime provides cartridge RAM. The adapter owns persistence, filenames, flush timing and loading on boot. Check a power cycle on a writable card. |
| Packed records and native overlays | Supported | [Go tools](TOOLS.md) prepare the assets. The port selects the memory layout and cache configuration. Validate slot sizes, nested calls and loads at transitions. |
| DSP-1 | Partial | Add [the optional sources](runtime-dsp1-sources.txt) and provide the appropriate program or firmware through the adapter. Test the commands the game uses. |
| Super FX | Experimental | [Attach a statically translated GSU program](PORTING.md#experimental-super-fx) for LoROM type `$13`. ARM9 shares the cartridge reader and the port supplies work RAM, timing and IRQ integration. No interpreter fallback or cycle-accuracy guarantee. |
| Other enhancement chips | Unsupported | The shared DS build supplies no general integration for SA-1 or other cartridge processors. |
| Standard controller and replay | Supported | DS buttons map to a single 12-button pad. The adapter can supply recorded inputs through `pad`. See [replay helpers](include/snesds_replay.h). |
| Additional controllers and peripherals | Unsupported | The shared DS input path has no built-in second player, multitap, mouse or light gun mapping. |

## Audio

| Feature | Status | Behavior and limits |
| --- | --- | --- |
| SPC700 and live ports | Supported | Set `spc_live_ports` to use the [ARM7 processor](arm7/spc7.c) for actual port replies. The [lockstep test](tools/spc7_lockstep.sh) checks instructions, cycle counts and upload boundaries. |
| Upload and poll batching | Experimental | Default `SNESDS_SPC_BATCHING=off` preserves individual accesses. `polls`, `packets`, `upload` and `upload-polls` require driver-specific validation. Start with [the audio checklist](PORTING.md#2-start-with-spc-on-arm7). |
| S-DSP playback | Partial | [ARM7 audio](arm7/dsp7.c) maps BRR samples, loops, pitch, envelopes, stereo volume, noise and echo to DS channels. Echo routing and feedback are approximate. |
| Exact S-DSP output | Unsupported | The DS channel path omits Gaussian interpolation, pitch modulation, echo FIR filtering and exact phase behavior. ENVX, OUTX and ENDX readback can differ. |

## Alternative renderers

These are build-time choices. Unsupported hardware effects do not trigger a renderer switch during play.

| Path | Status | Requirements |
| --- | --- | --- |
| [Software framebuffer](arm9/video.c) | Supported | `-DSNESDS_VIDEO_SW=1` needs the portable pixel renderer and an adapter-provided `sw_frame`. Use it for comparisons when the buffer fits. |
| GPU and raster compositors | Experimental | Expanded emulator only. The [Mode 1 experiments](PORTING.md#experimental-gpu-compositing) need VRAM D. Choose one compositor per build. |
| [Dual-screen presentation](arm9/video_dual.c) | Experimental | Expanded emulator only. `-DSNESDS_VIDEO_DUAL_SCREEN=1` uses VRAM C and can scale two 112-line views onto separate screens for compatible scenes. |

Retail audio uses VRAM C and D for its decoded sample cache, or C alone with [3D textures](PORTING.md#game-owned-3d-layer). Moving to the 32 MiB debug layout changes that allocation. Verify the final cartridge on the retail layout and [measure sustained gameplay on hardware](PERFORMANCE.md#reproduce-the-measurements).
