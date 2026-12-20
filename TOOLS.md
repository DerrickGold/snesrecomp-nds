# Go tools for DS builds

[`cmd/snesds`](cmd/snesds/) is the host CLI for preparing recompiled code, building cartridge assets and inspecting performance. It uses the Go standard library. The host tests run without the DS SDK, a ROM or an emulator. Commands that inspect object files or link code use the ARM tools from [Wonderful and BlocksDS](README.md#try-it-without-a-game).

## Run the tools

From the platform checkout, use Go 1.27.4 or newer, matching `snesrecomp-go`.

```sh
go test ./...
sh tools/snesds --help
sh tools/snesds code-pages link --help
```

The [launcher](tools/snesds) uses `go run` in the platform's own module with `GOWORK=off`. Input and output paths stay relative to the caller's working directory. This also works when a port symlinks the platform into a build directory.

For a build that invokes the tool many times, compile it once. Run these commands from the platform root before starting the game build.

```sh
mkdir -p build
GOWORK=off go build -o build/snesds ./cmd/snesds
export SNESDS_TOOL="$PWD/build/snesds"
```

The launcher uses this executable directly until you unset `SNESDS_TOOL`. Use an absolute path. Rebuild it after updating the platform. A game build can also call the executable directly.

## Updating a port

### Platform names

Ports moving from a bundled copy need to update the adapter and build scripts together. The standalone platform exports one set of names. Keep game-specific aliases in the adapter.

| Interface | Names to use |
| --- | --- |
| C and assembly | Include [`snesds.h`](include/snesds.h) for `SnesDs_CoroutinePrepare`, `SnesDs_CoroutineSwitch` and `SnesDs_Apu7WriteAram`. The ARM7 and ARM9 memory layout is in [`snesds_shared.h`](include/snesds_shared.h) with type `SnesDsShared`. |
| Build settings | Use `SNESDS_STOCK_RAM`, `SNESDS_ROM_PAGING`, `SNESDS_CFLAGS`, `SNESDS_ARM7_CFLAGS` and `SNESDS_LDFLAGS`. Platform defines use `SNESDS_`, including `SNESDS_ARM7_` for ARM7 options. The portable runtime keeps its `SNESRECOMP_` defines. |
| Native overlays | Implement `SnesDs_CodeInvoke` and, for native-first pages, `SnesDs_CodeInvokeFallback`. Scene headers expect `SnesDsScene`. Exclude `snesds_code_page_*.c` from resident compilation and use the manifest for `SnesDs_CodeBody_*` entries. |
| Packed records | A retail packed build uses `-DSNESDS_STOCK_PACKED_IR=1` on both CPUs and `-Wl,--defsym=snesds_stock_packed_ir=1` for the ARM9 link. |
| Startup and reports | `tools/make_nds.sh` writes `build/game/snesds.nds`. Look up `g_snesds_debug` and `g_snesds_trace_*` in the matching ELF. Hardware reports start with `# snesds-hw-v1`. |

Rebuild any cached `SNESDS_TOOL` executable. Start from fresh generated banks, rerun the split or packing step, then rebuild the core, both processors and the cartridge. Old generated stubs and link manifests refer to the earlier symbols.

### Go commands

The ARM9, packaging and timing scripts already invoke the Go tool. Update any direct script calls in your own adapter when you change the platform pin. Replace the interpreter and script path with `sh "$SNESDS_ROOT/tools/snesds"` followed by the command below. The former underscore-separated script names now use hyphens. Arguments may follow or precede flags. From the game build directory, for example, a split step looks like this.

```sh
sh "$SNESDS_ROOT/tools/snesds" code-pages split \
  --full full --resident resident --output gen \
  --partition partition.json --manifest pages.json
```

Use the following interfaces in place of importing build scripts.

| Operation | Interface |
| --- | --- |
| Find generated functions | `code-pages index --full DIR [--output FILE]` returns a JSON array in bank and source order. Each entry has `name`, `file` and byte offsets `start` (inclusive) and `end` (exclusive) in that bank. |
| Read the linked ARM image | `arm-elf ELF [--no-relocs]` emits JSON with `symbols` and `relocations`. A Go caller can use [`armelf.Read(path, withRelocs)`](armelf/elf.go) directly. Link with `-Wl,--emit-relocs` to retain relocations. |
| Group related functions | `code-layout install --elf ELF --shared COPY --blocksds SDK --report REGIONS --groups FILE` writes the group list and a linker script. It prints layout statistics as JSON. |
| Check a relink | `code-layout measure --elf ELF --groups FILE` reports neighbor distances using the new addresses. Both layout commands accept `--symbols FILE` for saved `arm-none-eabi-nm -S` output. |

Use a **private build copy** for `code-layout install`. It replaces the stock linker reference in `COPY/arm9/ds_arm9_4mb.specs` and creates `COPY/arm9/clustered.ld`. Pass the recompiler's region report with its `routines` array. Use `--exclude NAME` repeatedly or `--exclude-file FILE` for overlays. `--affinity` groups small callees observed next to each other in the linked code.

## Build commands

Always start a split or record rewrite with a fresh working copy of the generated sources. The working files are changed in place.

| Command | Inputs and output |
| --- | --- |
| `code-pages plan` | Use `--full DIR --reference-elf ELF --capacity BYTES --target-bytes BYTES --output FILE` to estimate a partition from the unsplit image. `--seed FILE` preserves groups and `--keep SYMBOL` retains a resident entry. |
| `code-pages split` | Start with `--output` containing a copy of `--resident`. Use `--full` for the complete source. The partition is a JSON array of arrays of symbol names. The command writes resident entry points, overlay C files and a link manifest. Use `--native-first FILE` for resident native guards and `--scenes FILE --scene-routes HEADER` for [scene copies](#scene-routing). |
| `code-pages link` | After compiling the generated C, pass `--manifest FILE --objects DIR --resident-elf ELF --output DIR --capacity BYTES` and one `--origin ADDRESS` per cache slot. The linker checks actual size, writable state and entry offsets. See `--help` for wider slots, support objects and parallel shards. |
| `apu-receipts FILE` | Decode a [sound command trace](diagnostics/APU_RECEIPTS.md) into CSV. The input is one 4 KiB page. |
| `fit` | Use the [program report and trial link](#automatic-placement-with-fit) to plan ITCM, pages and a budget for fast code. |
| `pack-pages DIR OUTPUT` | Collect `pXXXX-sN.bin` images into an indexed `pages.bin` for NitroFS. Use a clean image directory so old slots cannot enter the archive. |
| `pack-ir SOURCE ASSETS` | Rewrite compact runs and put the matching `ir-*.bin` in the asset directory. The default is paged. `--hot-records FILE` takes one 24-digit hexadecimal hash per line. Add `--direct-hot` for direct access to the preloaded prefix. Use `--resident-image` alone for the entire pool. `--manifest FILE` records byte offset, length and symbol as TSV. |
| `itcm-objects LIST[,LIST...] LIB OUTDIR` | Copy selected objects with function sections renamed for ITCM. Lists accept `symbol`, `symbol@member.o`, a leading `?` for optional symbols and `#` comments. Object paths go to standard output. |
| `check-separation ROOT PLATFORM_OBJS GAME_OBJS RUNTIME_OBJS NAME_REGEX` | Check platform sources and object dependencies. The game-name scan skips Markdown so documentation can link to example ports. Supply colon-separated game object directories, the permitted runtime directory and a Go regular expression for game names. The checker uses `arm-none-eabi-gcc-nm` for LTO objects when available. |
| `fix-arm7 CARTRIDGE` | Update the expanded-memory build's ARM7 addresses and header CRC in place. The retail build skips this step. |

### Automatic placement with fit

Generate code and the report together. Pass `--program-report build/fit/program.json`
to the same recompiler invocation that builds the banks. Enable promoted bodies
with `-O2`, `-O3` or `-fpromote-state`. The report describes loops, interrupts,
calls, ordinary entries and fast bodies. The planner uses static estimates and
linked sizes. It needs no replay.

**Ports with ITCM lists** can use the shared ARM9 script directly. Run this
from the game's build directory after configuring its environment and compiling
the core archive with function sections. Keep the report outside `build/game`,
which the script recreates. Include any extra lists from the port in
`SNESDS_ITCM_LIST`.

```sh
export SNESDS_ITCM_LIST="$SNESDS_ROOT/itcm_runtime.txt,$SNESDS_ROOT/itcm_compact.txt"
export SNESDS_FIT_REPORT=build/fit/program.json
sh "$SNESDS_ROOT/tools/build_arm9.sh"
```

The script compiles the adapter once. It links a temporary program with the
seed lists, uses `fit` to move helpers and fill remaining ITCM, then links
`build/game/game.elf` with the new list. Inspect `build/game/itcm.txt` for
the list, `build/game/fit.json` for the estimates and `build/game/game.map`
for the final layout. This driver applies only the ITCM plan. Unset
`SNESDS_FIT_REPORT` to keep the seed lists or before disabling ITCM.

### Automatic packed executor placement

A compact build can ask `fit` to divide the CPU executor between a primary
switch in ITCM and separate handlers in main memory. Use a recompiler
that emits `packed_executor` in the program report. No profile, game
addresses or manual cutoff are inputs. Older reports keep their ordinary
layout. This works independently of state promotion. Packed flow,
narrow operands, literals and grouped address families can participate
when the compiler reports `auto_split: true`. Keep all generation flags
constant across retries. Explicit placement and manual cutoffs remain
under the caller's control.

Source the wrapper after configuring the environment and building ARM7.
Supply a command or shell function that **regenerates the CPU code and
report together** and recompiles the dependent core objects. For example,
a port with an existing generation script and core Makefile can use

```sh
export SNESDS_FIT_REPORT=build/fit/program.json
mkdir -p build/fit
build_core() {
    sh tools/regen.sh build/gen --program-report "$SNESDS_FIT_REPORT" "$@" || return $?
    make -f tools/core.mk
}
. "$SNESDS_ROOT/tools/fit_arm9.sh"
snesds_fit_arm9 build_core
```

Use the port's normal flags including `--compact-code -fpacked-runs`,
the existing ITCM lists and function sections. The example assumes that
the generation script forwards all arguments after the output directory.
Keep any fixed compiler layout flags when they are intentional. They
disable automatic splitting. The wrapper calls the ARM9 driver itself.
With no `SNESDS_FIT_REPORT` it builds and links the core once.

1. The first trial link measures the resident `sr_compact_run` and checks
   for calls from active generated code. Estimate a split using the larger
   of unused space after the ITCM reserve and the qualified
   `run_ppu_scanout@runner_ppu_services.o` slot. Never add the two.
   If the initial list overflows, the slot must cover the excess too.
   The reported budget subtracts this excess. A successful swap keeps
   every other helper, including line callbacks, in its original place.
2. Divide the estimated space by the mean bytes per handler rounded up. At most
   253 handlers can use direct IDs. Try a split only when this prefix
   covers more than half of static uses and the unsplit executor exceeds
   the budget. If the aligned whole executor fits the measured budget,
   place it directly without regeneration. Static frequency estimates
   do not predict frame time.
3. The wrapper forwards `--experimental-packed-fast-count=N` and
   `--experimental-packed-secondary-calls` to the build function. A new
   trial link checks the layout and primary size. The driver passes
   `--packed-reference` with the saved initial plan on every retry.
   Any change to the ranked `handler_uses` counts rejects the split
   and returns to ordinary generation.
4. When only the measured size exceeds the budget, suggest a smaller
   prefix. A miss of no more than the mean aligned bytes per handler
   drops one handler. A larger miss scales the count by the budget
   divided by the aligned primary size, rounds down and subtracts one
   handler for fixed dispatch costs. The suggestion must still cover
   more than half the static uses. The wrapper regenerates and checks
   each suggestion with fresh inputs, and every check can suggest a
   smaller count again, so it stops at the first measured fit or when
   no count qualifies. Each check is a full generation and link.
   If no split qualifies, the wrapper rebuilds the ordinary layout once.
   Compiler and linker errors propagate. The final link enforces the
   usual memory limits.

For list-based placement, `fit` also considers `sr_call_row` for
remaining space when active generated calls target a unique copy in
main RAM. It never displaces another selected helper to insert it.

The initial decision survives a retry in `$SNESDS_FIT_REPORT.fit.json`.
A rejected first split leaves `$SNESDS_FIT_REPORT.check.json`. The last
rejected smaller split is in `$SNESDS_FIT_REPORT.retry.json`.
`build/game/fit.json` describes the winning plan. Its `free_heap` comes
from the trial map and can change during placement. For actual usage,
read `build/game/fit-final.json` after the final stock link or run
`sh "$SNESDS_ROOT/tools/snesds" fit --final-map build/game/game.map --elf build/game/game.elf`.
With the ELF, the check also fails a stock-RAM image that cannot start
(see [Boot heap](#boot-heap)).
Compare progress and timing on the same workload before adopting a layout.

### Boot heap

In the 4 MiB layout the heap runs from `__end__` past the linker's
`ewram` region to `SNESDS_STOCK_HEAP_END`. A smaller ROM cache moves that
end up, so `final_free_heap` understates the heap. With
`SNESDS_STOCK_ROM_CACHE2_SIZE` at 16 KiB the heap is 245,760 bytes larger.
An image can link and still stop at boot when `snes_init` cannot allocate
the emulated machine. Nothing appears on the top screen.

`arm9/boot_heap.c` publishes the heap end and the need as absolute
symbols. They take no memory:

- `runtime`: what `snes_init` allocates (`Snes`, `Cpu`, `Apu`, `Spc`,
  `Dsp`, `DspShadow`, `Dma`, `Ppu` and `Cart`). `sizeof` with the build's
  own runtime settings gives the sizes.
- `dsp_accuracy`: the S-DSP accuracy core, private to its C++ file.
- `platform`: the C library and NitroFS for the open ROM file.
- `malloc`: alignment and the space malloc keeps above its top chunk.

Each request counts as one malloc chunk: four bytes more, rounded up to
eight. `fit --final-map MAP --elf ELF` adds the parts and fails when
`__end__` leaves less, naming every part and the shortfall.
`fit-final.json` reports `boot_heap` with `free`, `need` and `parts`. In
the planning step, `--elf` also supplies the need as the default for
`--heap`. The 32 MB layout publishes nothing, because its heap does not
follow the link.

`tools/build_arm9.sh` automatically checks every final 4 MiB link,
including fixed lists, builds without ITCM, rejected splits and held
layouts. The driver passes `--require-boot-heap` to catch missing stock
declarations. Diagnostic `--allow-unresolved` and intermediate sizing
links are exempt. Scope `SNESDS_ARM9_PROVISIONAL=1` to a single invocation of
`build_arm9.sh` when a port measures its own provisional layout. Before
packaging, run the normal link with the variable unset or check
the final files with `snesds fit --final-map MAP --elf ELF --require-boot-heap`.

A port that allocates in `boot()` declares that storage at file scope under
`#if SNESDS_STOCK_RAM` with
`SNESDS_BOOT_HEAP(tag, SNESDS_HEAP_CHUNK(bytes));` from `snesds.h`.
The need is a floor. Allocations after boot need their own margin.

The two measured parts come from a heap walk. Dump malloc's state `_gm_`
(476 bytes) and the range from `__end__` to the heap end with the runner's
`--dump` after boot. Walk the chunks from `least_addr` (offset 16) to `top`
(offset 24). Each chunk's size is the word at offset 4 with the low three
bits cleared, and bit 1 marks it in use. The chunks after `Dsp` are the
accuracy core and then `DspShadow`. The chunks before `Snes` are the
platform's. On a Super FX port in December 2026 every chunk matched one
part, and their 256,688 bytes were exactly the walk's total in use.

Custom list drivers can use `fit --packed-plan FILE` with the ordinary
trial inputs below. Save the first JSON result as `initial.json`.
A positive decimal count requests regeneration. An empty file on the
first pass means the original executor stays intact. Check
`packed_executor.placed` to see if the whole executor moved to ITCM.
Pass the new report, ELF and map with
`--packed-plan FILE --packed-check N --packed-reference initial.json`
to verify the split and the original handler counts. An empty file on
this check rejects that split. Optionally supply
`--packed-retry OTHER_FILE` with the check to receive a smaller trial
count or an empty file. A retry always needs a fresh generation and
verification, and its check can suggest another smaller count. Drivers
can stop at any point and use the unsplit core. These
options require list placement and cannot move source attributes.

### Holding a layout for measurements

The ARM946E-S caches select a line by address modulo the way size: 2 KiB
for instructions, 1 KiB for data. A small change moves everything linked
after it, and the moved layout can cost more time than the change saves.
To measure the change alone, keep the rest where an earlier link had it:

```sh
SNESDS_LAYOUT_REFERENCE=build/measure/control.map make ...
```

`build_arm9.sh` links as usual, then runs `snesds hold-layout` on the map
of that link and relinks with
`-Wl,--section-ordering-file=build/game/hold.ld`. The ordering file puts
every input section of `.text`, `.rodata`, `.data` and `.bss` that has the
same file and name in both maps first, in the reference's order. Before
each one, fill moves the location to its reference address modulo the way.
A section that changed size keeps its start. Fill takes up what shrank or
was removed, and a section that grew pushes the next one into the next
way. New sections follow in the linker's order. Sections that appear twice
in one map, linker stubs and merged strings and constants are not held.
`build/game/hold.json` counts held sections and bytes, and the changed,
removed, new and ambiguous sections. `build/game/game.plain.map` keeps the
ordinary layout.

The fill costs heap, and `fit --final-map` checks the held image like any
other. The reference must be a final map of the same port with the same
linker scripts and ITCM objects. The mode keeps a layout. It does not
look for a better one.

### Custom links and overlays

**Ports managing their own links or overlays** can call the planner directly.
Use `-Wl,--emit-relocs,--noinhibit-exec` for the trial link so that the
planner can read relocations even when ITCM overflows. Apply the same exception
to any intermediate link used only to collect symbols. Leave these options
off the final cartridge link, which must fit.

```sh
sh "$SNESDS_ROOT/tools/snesds" fit \
  --report build/fit/program.json --map build/fit/trial.map \
  --lib build/fit/trial.elf --elf build/fit/trial.elf \
  --itcm-lists "$SNESDS_ITCM_LIST" --itcm-output build/fit/itcm.txt \
  --output build/fit/pages.json >build/fit/plan.json
```

- For list placement, link with `--itcm-output`'s list in place of the
  original lists. For placement by source attributes, use `--cold-header FILE`
  instead of the two list options. Define `SNESDS_FIT_HEADER` as an empty
  header for the trial build and as the generated header for the final build.
- For paging, supply `--partition PLAN` to seed the groups and `--capacity BYTES`
  for each slot. Repeat `--lib` as needed for archives, objects or object
  directories containing bodies absent from the linked program. Pass the
  resulting page plan to `code-pages split`. The planner moves ordinary
  fallbacks to pages and estimates their sizes. Check the final linked pages
  against slot capacity.
- Set `--heap BYTES` to reserve room for the heap, in the same terms as
  `free_heap`. Without it, an `--elf` that publishes a
  [boot heap](#boot-heap) supplies the need. If `promote_budget` in
  the plan is non-null, regenerate with `--promote-budget` set to that
  value, refresh the report and check the new layout.

### Scene routing

The adapter supplies a 16-bit key to the generated `SceneForKey` function.
Pass a JSON array to `--scenes` and a header path to `--scene-routes`.
Each scene lists functions from the partition and at least one selector.

```json
[
  {"name": "shared", "key_ranges": [[100, 199], [300, 399]], "entries": ["update"]},
  {"name": "exception", "keys": [125, 250], "entries": ["update", "draw"]}
]
```

Exact `keys` take precedence over inclusive `key_ranges`, so key 125 selects
the second scene. Unmatched keys return `NULL`. A scene may use both selectors.
Use integers from 0 through 65535. Duplicate exact keys, overlapping ranges
and unknown fields are errors. The optional `name` labels the manifest only.

When migrating a port, replace any game-specific fallback flag with explicit
ranges. For a key composed of a group byte and an index byte, groups
`first` through `last` span `first * 256` through `last * 256 + 255`.

### Packaging assets

Run [`tools/make_nds.sh`](tools/make_nds.sh) from the port's build directory.
Its four optional arguments supply `rom.sfc`, `save.srm`, `replay.rec` and
`post.rec` in NitroFS. Pass `""` to skip a position. The adapter controls
when to use the second recording. The script rebuilds `build/game/nitrofs`
and writes `build/game/snesds.nds`.

- Set `SNESDS_CODE_PAGES_DIR` to the directory of linked page images to pack
  them into `nitro:/pages.bin`.
- Set `SNESDS_PACKED_IR_ASSET` to the `ir-*.bin` file produced by `pack-ir`.
  The script preserves the filename referenced by the generated header.

## Diagnostics and reports

| Command | Purpose |
| --- | --- |
| `m7-report [--rows] [--images NEW_DIR] FILE` | Decode all complete [Mode 7 markers](diagnostics/MODE7.md) to CSV. Select line data or frame summaries and optionally save the marker screenshots. |
| `fixtures` | Generate the deterministic LZ10 workload in a clean working directory. [`diagnostics/build.sh`](diagnostics/build.sh) runs this automatically. |
| `compare --summary FILE`, `compare --arm7 FILE`, `compare REFERENCE DEVICE` | Summarize the last complete timing capture, report ARM7 contention or compare two runs. See the [timing guide](diagnostics/README.md). |
| `compare --video FILE [DEVICE]`, `compare --scan FILE` | Summarize or compare [video transfers](diagnostics/README.md#video-transfers) by load and span size, or export [captured affine rows](diagnostics/README.md#affine-scanout) with error locations and map changes. |
| `coverage-report [--core-lib ARCHIVE]... ELF MAP GEN_DIR NAME=FILE.cov...` | Attribute [main RAM coverage](#measure-code-coverage) to linked functions, by object and replay. |
| `hold-layout --reference MAP --map MAP --output ORDER [--code-way BYTES] [--data-way BYTES]` | Write a section ordering file that [holds a reference layout](#holding-a-layout-for-measurements). |
| `profile-report ELF DUMP [N]` | Resolve sampled ARM9 PCs and optional destination addresses. The default is the top 30. |
| `rom-census-report DIR [NAME...]` | Read `NAME.rw` ROM watch traces, measure working sets and estimate page loads for a 1 MiB ROM. Omitting names selects all traces in the directory. |

## Measure code coverage

Run the [patched interpreter](patches/melonDS/README.md) with `--no-jit --coverage FILE`.
Use the unstripped ARM9 ELF, linker map and generated C from the **same build** as the
cartridge. From the game's working directory, compare two runs with

```sh
sh "$SNESDS_ROOT/tools/snesds" coverage-report \
  build/game/game.elf build/game/game.map gen \
  intro=intro.cov level=level.cov
```

The runner stores one bit per halfword. The CLI uses the file size to select
the address window. A retail capture is 256 KiB starting at `0x02000000`.
A 32 MiB capture is 2 MiB starting at `0x0C000000`, including code linked at
`0x0D000000`. The runner's 8 and 16 MiB diagnostic captures use the retail
base. Keep each report to one memory layout. The bitmap carries no build ID.

An entry anywhere in a function counts its full linked size as reached.
Use a timing profile to measure execution cost. ITCM is outside the captured
window. For a wider census, disable ITCM placement in the comparison build
and check its map. Overlays reusing a slot cannot be distinguished by these address bits alone.

The report identifies core archives by their generated bank, dispatch or compact
objects. It also accepts `SNESDS_CORE_LIB` from the build environment. For a
separate native archive, pass `--core-lib libgame.a`. Repeat the option for
multiple libraries. Explicit names replace the environment value and supplement
automatic discovery. Archive matching uses the filename from the map. Generated
code retains its own category inside a core archive. Object attribution depends
on the linker retaining that information, which LTO can change.

The optional [melonDS patches](patches/melonDS/README.md) carry a separate Go module for emulator-specific reports (`nds-report guest`, `cache` and `execution`) and the expanded-memory test cartridge. Build those tools in the patched emulator checkout.
