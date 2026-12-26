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
| Native overlays | [Implement `SnesDs_CodeInvoke`](#code-pages-in-a-port) and, for native-first pages, `SnesDs_CodeInvokeFallback`. Scene headers expect `SnesDsScene`. Exclude `snesds_code_page_*.c` from resident compilation and use the manifest for `SnesDs_CodeBody_*` entries. |
| Packed records | A retail packed build uses `-DSNESDS_STOCK_PACKED_IR=1` on both CPUs and `-Wl,--defsym=snesds_stock_packed_ir=1` for the ARM9 link. |
| 4 MiB cartridges | One without a ROM inside needs code from a compiler that [names its ROM](#the-rom-of-a-cartridge). A program with code pages has to [name its code cache](#slots-of-code-pages). |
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
| `code-pages split` | Start with `--output` containing a copy of `--resident`. Use `--full` for the complete source. The partition is a JSON array of arrays of symbol names. The command writes resident entry points, overlay C files and a link manifest. The entry points call pages by number, so compile and link all of the program again after every split. Use `--native-first FILE` for resident native guards and `--scenes FILE --scene-routes HEADER` for [scene copies](#scene-routing). |
| `code-pages link` | After compiling the generated C, pass `--manifest FILE --objects DIR --resident-elf ELF --output DIR --capacity BYTES` and one `--origin ADDRESS` per cache slot. It fails if a page is too large, has writable state, a constructor, ARM code or a section that has no place in an image, or if the program is of another split. See `--help` for wider slots, support objects and parallel shards. They have to be [the slots of the program](#slots-of-code-pages). |
| `apu-receipts FILE` | Decode a [sound command trace](diagnostics/APU_RECEIPTS.md) into CSV. The input is one 4 KiB page. |
| `fit` | Use the [program report and trial link](#automatic-placement-with-fit) to plan ITCM, pages and a budget for fast code. |
| `pack-pages DIR OUTPUT` | Collect `pXXXX-sN.bin` images into an indexed `pages.bin` for NitroFS. Use a clean image directory so old slots cannot enter the archive. |
| `pack-ir SOURCE ASSETS` | Rewrite compact runs and put the matching `ir-*.bin` in the asset directory. The default is paged. `--hot-records FILE` takes one 24-digit hexadecimal hash per line. Add `--direct-hot` for direct access to the preloaded prefix. Use `--resident-image` alone for the entire pool. `--manifest FILE` records byte offset, length and symbol as TSV. |
| `itcm-train` | Write the lists or headers for [training images](#itcm-from-execution-profiles), from a final map and its `fit-final.json`. |
| `itcm-objects LIST[,LIST...] LIB OUTDIR` | Copy selected objects with function sections renamed for ITCM. Lists accept `symbol`, `symbol@member.o`, a leading `?` for optional symbols, the [marks](#itcm-from-execution-profiles) `!`, `~` and `+`, and `#` comments. Object paths go to standard output. |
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
- `platform`: the sector cache table and the ROM file opened from NitroFS.
- `malloc`: alignment and the space malloc keeps above its top chunk.

The parts below are named `__snesds_heap_extra_`, because older ports add up
the `__snesds_boot_heap_` symbols on their own. A port that places sections
should ask `boot-heap --json` instead (see [Heap accounting](#heap-accounting)):

- `flashcart`: what a start from a flashcart adds, the handle and cluster
  map of the `.nds` file and the larger handle of a ROM on the card. A
  cartridge, or an emulator without `argv`, does not use it.
- `launch_path`: the copy of the launch path that `fatInit` frees. The bound
  is `kSnesDsLaunchPathCapacity`.
- `packed_ir`: the open record file, with `SNESDS_STOCK_PACKED_IR` and a
  reader (`snesds_records.h`) in the link. A port that loads all records into
  RAM does not link one.
- `trace_file`: the file of `SNESDS_HW_TRACE` or `SNESDS_M7_CAPTURE`.

The tool adds what follows from linked functions: `page_archive` for
`nitro:/pages.bin`, `cxx_exceptions` for libstdc++'s emergency pool, `dsp1`
for a DSP-1 without static storage and `dsp1_interpreter` for one with
firmware.

Three parts depend on the ROM. The program's code [names
it](#the-rom-of-a-cartridge). For code of an older compiler, `--rom ROM` reads
its size and header:

- `page_map`: one byte per ROM page, unless `SNESDS_DTCM_ROM_INDEX` holds
  the map. Without a known ROM the bound is one of 4 MiB.
- `rom_image`: what a build without paging has in memory while it loads the
  ROM. That is the file with any copier header, and twice the ROM mirrored to
  a power of two. A ROM of 768 KiB takes 768 KiB and twice 1 MiB. Without a
  known ROM the bound is one of 4 MiB. The file and one image are free again when
  the port allocates its own storage. The tool adds that on top, so the need of
  such a build is an upper bound.
- `cart_ram`: the save RAM. Without a known ROM it is not counted and the
  result is provisional: `provisional` in the report names it. A port can
  declare it with `SNESDS_BOOT_CART_RAM(bytes);` (0 for none).

A declared `cart_ram`, `sram` or any tag that ends in `_sram` is the
cartridge's save RAM and replaces the tool's own line. The ROM raises it if
its header asks for more. Give other storage, such as a copy of the save
RAM, another name.

A build with paging or a ROM shadow refuses a ROM whose size without a copier
header is no power of two. The check says so (`refused` in the report).

When only the bounds for an unknown ROM do not fit, the check fails and asks for
the ROM. Planning (`fit`, `itcm-train`) leaves such bounds out (`assumed`
in the report).

Each request counts as one malloc chunk: four bytes more, rounded up to
eight. `fit --final-map MAP --elf ELF` adds the parts, prints one line for
each with the margin, and fails when `__end__` leaves less than the need.
`fit-final.json` reports `boot_heap` with `free`, `need`, `parts`, `bounds`,
`unknown`, `assumed`, `provisional`, `refused` and `conflict`. `boot-heap --elf ELF [--rom ROM]`
makes the same check on its own. In the planning step, `--elf` also supplies
the need and the port's reserves as the default for `--heap`. The 32 MB layout
publishes nothing, because its heap does not follow the link.

`tools/build_arm9.sh` passes on `SNESDS_ROM_FILE` and the program report.
`tools/pack_cartridge.sh` checks every program that publishes a heap limit.
It prints the parts, refuses to package a program that would stop at boot and
says when the save RAM is the cause.

#### The ROM of a cartridge

Translated code is right for one ROM. The compiler writes into the program which
one that is (`g_sr_rom_identity`, `snesrecomp/rom_identity.h`): the SHA-256 and
the size of the file without a copier header, and its save RAM. The loader on
the DS, planning, the check of a link and packaging all read this constant. A
port has nothing to name.

Without a `rom.sfc` in the NitroFS tree the program takes the ROM from the card,
from `external_rom` or else `fat:/rom.sfc`. It accepts only a file with exactly
that hash, so a dump with a copier header does not start.

Whatever else names a ROM has to mean the same one. `fit`, the check of a link
and packaging stop if it does not (`conflict` in the report), whether the code
says which one it is or not:

- `rom.sfc` in the NitroFS tree. It may have a copier header, except in a program
  with a Super FX, which compares this file too.
- `SNESDS_ROM_FILE`, the ROM. If it goes on the card it may not have a copier
  header. Packaging leaves it out of the cartridge.
- `SNESDS_FIT_REPORT`, the program report of the build.

Packaging cannot see `external_rom_sha256` in the port's `SnesDsGame`. Only code
of an older compiler needs it. If it names another ROM than the code, the
cartridge stops when it starts.

A report is an error if its sizes or hashes contradict each other or what the
runtime makes of a ROM. A copier header has 512 bytes, and the image in memory is
the smallest power of two that holds the ROM, from 32 KiB on.

Code of an older compiler has no such constant. Generate it again to take the
ROM from a card. Without that it is packaged for delivery only with its ROM
inside, and only a Super FX program has something to compare that with. For the heap
checks give `SNESDS_ROM_FILE`, or a ROM of 4 MiB counts and its save RAM does
not. A port can declare that with `SNESDS_BOOT_CART_RAM(bytes);`. A sizing pass
goes on without the ROM.

`tools/build_arm9.sh` automatically checks every final 4 MiB link,
including fixed lists, builds without ITCM, rejected splits and held
layouts. The driver passes `--require-boot-heap` to catch missing stock
declarations. Diagnostic `--allow-unresolved` and intermediate sizing
links are exempt. Scope `SNESDS_ARM9_PROVISIONAL=1` to a single invocation of
`build_arm9.sh` when a port measures its own provisional layout.

A provisional link defines the absolute symbol `__snesds_provisional_link`. It
takes no memory and stays in the ELF when that is copied or renamed. Packaging
refuses such an ELF even if its heap fits. There are two ways on:

- To deliver it, pass the final check on the finished files. `--accept-final`
  then writes `game.elf.final` for this very ELF, and a failure removes it:

  ```sh
  snesds fit --final-map build/game/game.map --elf build/game/game.elf \
    --require-boot-heap --accept-final
  ```

  Packaging repeats the check with the cartridge's files. A normal link with
  the variable unset needs no `--accept-final`. To package a copy, copy
  `game.elf.final` with it. A record that belongs to a different ELF is an
  error for every program.
- To measure it, set `SNESDS_PACK_SIZING=1` for `make_nds.sh` or
  `pack_cartridge.sh`. The report is complete and nothing is refused, but the
  result is `snesds.sizing.nds` with the title `SIZING ONLY`. The normal output
  is never written.

Package the ELF as linked. Packaging refuses one without a symbol table or
without `__end__`, because it cannot tell how that was linked. An ELF with
symbols but no boot heap declarations, such as one for the 32 MB layout, has
no heap to check and is packaged unless it is provisional. A 4 MiB program that
runs the layer without them is older than the check and has to be linked again.

#### Code pages in a port

`code-pages split` leaves entry points in the program. They call
`SnesDs_CodeInvoke` with the number of a page and of one of its functions. The
port defines it, for example for the cache `s_cache` of the
[next section](#slots-of-code-pages):

```c
RecompReturn SnesDs_CodeInvoke(CpuState *cpu, unsigned page, unsigned ordinal)
{
    SnesDsCodeLease lease;
    if (!SnesDs_CodeAcquire(&s_cache, page, 0, &lease)) abort();
    const uint32_t *image = lease.entry;
    RecompReturn (*body)(CpuState *) =
        (RecompReturn (*)(CpuState *))(lease.overlay->base + image[3 + ordinal]);
    const RecompReturn result = body(cpu);
    SnesDs_CodeRelease(&lease);
    return result;
}
```

An image starts with a magic number, the number of its functions and the address
that it is linked at. One word for each function follows. It is the function's
offset in the image, and bit 0 is set because the code is Thumb. Bit 31 is set
too if only `SnesDs_CodeInvokeFallback` may enter the function, with the context
of the entry as another argument. Clear this bit before use.

The linker drops from the program what only pages call. So compile the page
sources first and name their imports for every link of the program:

```sh
arm-none-eabi-nm -u $PAGE_OBJECTS | sed -n 's/^ *U /--undefined=/p' |
  grep -v '=SnesDs_CodeBody_' | sort -u > build/page-imports
export SNESDS_LDFLAGS="-Wl,@$PWD/build/page-imports"
```

Then link the program with `tools/build_arm9.sh`, the pages with
`code-pages link`, and package both with
[`SNESDS_CODE_PAGES_DIR`](#packaging-assets).

#### Slots of code pages

A page image runs only at the address that it was linked for, and loading it
overwrites what is there. So a program names its code caches, and the memory that
it sets aside for their slots, with the macros of
[`snesds_code_cache.h`](include/snesds_code_cache.h):

```c
enum { kSlotBytes = 26624 };
#define SLOT(n) {.overlay = {.base = (uint8_t *)SNESDS_STOCK_CODE_CACHE_ADDR + (n) * kSlotBytes, .capacity = kSlotBytes}}
static SnesDsCodeSlot s_slots[] = {SLOT(0), SLOT(1)};
static SnesDsCodeCache s_cache = {.slots = s_slots, .count = 2};
SNESDS_CODE_CACHE(s_cache);
```

`SNESDS_CODE_CACHE` goes behind every cache that `SnesDs_CodeAcquire` gets. The
tools read the slots from the linked program, so the program must not fill them
in or move them at run time. Initialize only the base and the capacity.

Each slot has to lie in one of these:

- The layer's code area (`SNESDS_STOCK_NATIVE_CODE_CACHE`,
  `SNESDS_STOCK_CODE_CACHE_ADDR`). The layer sets it aside itself.
- A whole array of the program: `SNESDS_CODE_ARRAY(array);`.
- Memory that the port keeps above the heap:
  `SNESDS_CODE_AREA(name, start, bytes);`.

The check of a link fails if that is not main memory, or has another use: the
heap, what the layer keeps above it, another area, or a function or variable
of the program. ITCM and VRAM take no pages. A slot starts on a cache line and
overlaps no other slot.

Give `code-pages link` the same slots in the same order, as `--origin`. A second
cache counts from 0 again and gets `--wide-origin`. Packaging then compares every
image in `pages.bin` with the slot of the same index. It has to be linked at that
slot's base and to fit. A cache picks any of its slots, so each page needs an
image for all slots of one cache. A cache without pages is an error, and so are
pages without a cache.

An image also belongs to one page of the program that it was linked against. It
ends with a mark of that program, the page and the number of pages, and
packaging refuses all others. So link all pages again into an empty folder after
every change of the program. `--resident-elf` may be a copy of the packaged ELF
with other symbol bindings or without debug information.

`split` in the manifest names a symbol that the program of the same
`code-pages split` has. An adapter that writes its own manifest can name a symbol
of its own there, one that changes with the numbers of its pages.
`code-pages link` refuses a program without it.

Some things are not checked. A port that keeps data of its own above the heap has
to know that no area includes it. Overlays that a program loads without a code
cache (`SnesDs_OverlayLoad`) are its own concern.

#### Declarations of a port

A port that allocates in `boot()` declares that storage at file scope under
`#if SNESDS_STOCK_RAM` with
`SNESDS_BOOT_HEAP(tag, SNESDS_HEAP_CHUNK(bytes));` from `snesds.h`.
Files that `boot()` leaves open count too, with `SNESDS_HEAP_NITRO_OPEN` or
`SNESDS_HEAP_FAT_OPEN`, plus `SNESDS_HEAP_FILE` for `fopen`. For two files
opened with `open()` from NitroFS or, on a flashcart, from the card:

```c
#if SNESDS_STOCK_RAM
SNESDS_BOOT_HEAP(assets, 2u * SNESDS_HEAP_FAT_OPEN);
#endif
```

A declaration takes no memory, but it adds a symbol. The linker may then
order merged strings and Thumb veneers differently, so the image is not
byte-identical to one without it. Compare performance only between links with
the same declarations.

The tool cannot see what a port does not declare, and the line `port` in the
report is a reminder of that. Look for `open`, `fopen`, `opendir` and
`malloc` in what `boot()` calls. The need is a floor. Allocations after
boot, ROM patches (`RtlPatchRom`, eight bytes for each byte) and replays
need a reserve.

### Heap accounting

`boot-heap --elf ELF --json` is the one source for sizing and for
the final check. A driver that links more than once asks it on the sizing
image, with `--sizing` if that may be too large, and the same model judges the
final image. For code that does not name its ROM, give both of them the same
`--rom` or `--report`.

A port states what it keeps beyond the boot heap as named reserves:

```c
#if SNESDS_STOCK_RAM
SNESDS_HEAP_RESERVE(replay_file, SNESDS_HEAP_NITRO_OPEN + SNESDS_HEAP_FILE, "input replay opened after boot");
#endif
```

The purpose is a plain string without quotes, backslashes or percent signs. Every check adds the
reserves and says apart whether the program would stop at boot or only cuts
into a reserve. Planning (`fit`, `itcm-train`) keeps them free too.

`boot_heap` has the fields above and `reserves`, `reserve`, `modeled_margin`
(`free` less `need`), `available` (less the reserves too, negative by the
shortfall) and `emulator_unused`. The last lists bounds inside the need that a
start in an emulator does not use, so `modeled_margin` is not the free memory
of a running game. `free` is the heap before any allocation. To print a
measured heap beside the model, give `--walk FILE` with
`{"in_use": N, "free": N, "largest_free": N, "when": "after boot"}`. It is
rejected if it does not add up to this program's heap.

`memory_regions` divides `main_ram`, `itcm` and `dtcm` so that
`bytes = linked + boot + reserve + available`. The range of `main_ram` ends at
the heap limit, so caches, audio, stacks and page slots above it are already
excluded. `fit-final.json` has the same `boot_heap` and `memory_regions`.

The sizes of the accuracy core, handles, `FILE` and the C++ pool are those
of BlocksDS 2.0.1 and the current runtime. To check them, walk the heap.
Dump malloc's state `_gm_` (476 bytes) and the range from `__end__` to the
heap end with the runner's `--dump` after boot. Walk the chunks from
`least_addr` (offset 16) to `top` (offset 24). Each chunk's size is the word
at offset 4 with the low three bits cleared, and bit 1 marks it in use. The
chunks after `Dsp` are the accuracy core and then `DspShadow`. The chunks
before `Snes` are NitroFS, the ROM file and the page map. Those after `Cart`
belong to the save RAM, the port and the packed records.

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

### ITCM from execution profiles

Static weights only know generated code and what it calls. With execution
profiles, `fit` can rank every function of the core archive by the cycles that
ITCM would save. Without `--train` the results of `fit` do not change. Only its
usage text does, which lists the new options.

**1. Train.** A function shows its saving only while it runs from main RAM.
Build the port as usual, copy `build/game/game.map` and
`build/game/fit-final.json` out of `build/game`, then ask which images to
measure:

```sh
sh "$SNESDS_ROOT/tools/snesds" itcm-train --map build/train/base/game.map \
  --fit-report build/train/base/fit-final.json --itcm-lib "$SNESDS_CORE_LIB" \
  --itcm-lists "$SNESDS_ITCM_LIST" --itcm-marks "$SNESDS_ROOT/itcm_speed.txt" \
  --output build/train
```

It prints `"case": "empty"` when the boot heap has room for all movable ITCM
code plus `--reserve` (8,192 bytes), and writes `train-empty.txt`. Otherwise
the case is `rotate`. `train-a.txt` and `train-b.txt` each move about half
of the functions out and put other code in their place, so main RAM stays about
the same size. Build each image in the same configuration:

```sh
SNESDS_ITCM_TRAIN=build/train/train-empty.txt sh "$SNESDS_ROOT/tools/build_arm9.sh"
```

No input of the driver may be in `build/game` or reach it through a link, because
the driver recreates that folder first. It refuses such a path.

`SNESDS_ITCM_TRAIN` replaces the lists, the plan and the profiles, whatever the
port's scripts set, and works through `snesds_fit_arm9` too. A port script that
insists on `fit.json` needs its own switch for that.

**2. Profile.** Run the ordinary build and each training image on the same
routes, in folders of the same names, with the execution profiler of the
[melonDS patch](patches/melonDS/0001-arm9-cache-timing.patch). `fit` reads its
`profile.csv`, `sites.csv` and `edges.csv`, and checks them against `data.csv` if
it is there. Keep the map and ELF of each image
next to its profiles, outside `build/game`. Record the ELF as it is measured:

```sh
shasum -a 256 game.elf > build/train/empty/route1/elf.sha256
```

**3. Place.** Give the pairs to the ordinary build, the image closest to the
shipping one first:

```sh
export SNESDS_FIT_REPORT=build/fit/program.json
export SNESDS_FIT_PROFILES="build/train/base/game.map,build/train/base/game.elf=build/train/base/route1 \
  build/train/empty/game.map,build/train/empty/game.elf=build/train/empty/route1"
sh "$SNESDS_ROOT/tools/build_arm9.sh"
```

Each pair is `MAP[,ELF]=DIR[,DIR...]`, or `--train` for each pair with
`snesds fit`. A folder given twice for one image is refused, also through a
link or another spelling of its path, and so is a copy: two folders whose
`profile.csv`, `sites.csv` and `edges.csv` are identical. Either would weigh
its route double. The driver also adds `itcm_promoted.txt` to a custom list. `fit`
fills ITCM by saving for each byte and moves out what does not pay.

**The model.** The unit is modeled ARM9 cycles per guest frame. The saving
is the time of instruction fills at the function's own addresses, of fills that
jumps into it cause, and of data fills for its literal loads. Routes of one
image count equally. Each image is scaled to the first by the fills of
functions that both ran from main RAM, and the smallest saving of any image
that ran the function from main RAM counts. The model leaves out what the move
does to the cache lines of other code. A function that only ran in ITCM has no
sample. It keeps its place unless functions that must stay need it. Functions
that no window ran, or that changed size or name since training, use the static
weight in the room that is left. The report counts them.

The smallest saving only means something when every image ran the same routes.
`fit` warns when folder names or windows differ. It stops when the scale is
outside 0.5 to 2, or when the functions to compare have less than a quarter
of the fills of either image. The same routes gave 0.89 to 1.06.

**Size.** ARM code that ends in a jump to Thumb code needs a linker stub in
ITCM. `fit` finds those jumps in the trial link and reserves 8 bytes for each
target, once, and 4 for alignment (`stub_bytes`). The 256 bytes that `fit`
always leaves free are not used for this.

**Evidence.** `fit` rejects a pair when more than 5% of the direct calls in the
profile land inside functions of the map, when an executed opcode in any row
differs from the ELF, when map and ELF disagree on a function, or when
`elf.sha256` names another ELF. Without the ELF the calls are checked, and that
each address of the map keeps one opcode in all rows. A recorded hash then gives
a warning that nothing verified it. A profile must also be whole: each row once, no negative or
impossible counts, cycles that add up in each row, and every jump from and to an
instruction that ran. In each row jumps and skips are at most the steps, misses
at most the accesses, and no cycles are booked on something that was counted zero
times. For every instruction `edges.csv` has the same jumps, state changes,
target misses, target fills and refills as `sites.csv`, and `data.csv` the same
accesses and misses. The training image may be older than the program: only
functions of the same name, object and size use it.

**What may leave.** Marks before a name in any list, in any order:

| Mark | Meaning |
| --- | --- |
| `?` | Some configurations lack this function. |
| `!` | Required in ITCM. `fit` never moves it out, with or without profiles. |
| `~` | There for speed only. Profiles may move it out. |
| `+` | Its source attribute can also move it in (`SNESDS_WARM_name`). |

`??name` is optional too, but `fit` without profiles never moves it out. A name without
`@member.o` stands for every function of that name, also a small one in another
object: write `!name@member.o` to require one. A `!` in any list is an error if the
trial link does not have the function in ITCM, unless it is `?!`. Seed
entries whose object or section `fit` cannot tell apart are written back as they
are, with all that they name (`kept_entries`). Entries that put nothing in
ITCM are left out with a warning.

An unmarked entry of a port's list stays. [itcm_speed.txt](itcm_speed.txt)
marks the entries of the shared lists and says why. Mark the port's own entries
`~` where only speed is at stake, or profiles can do little for that port.

**Report.** `fit.json` gains `itcm_profile`: training files with hashes and
evidence, bytes, saving and basis for each chosen and evicted function, counts
of functions without a sample, and the prediction for the first image.
`warnings` repeats what `fit` printed. `fit-final.json` adds
`chosen_in_main_ram` and `evicted_in_itcm`, which should be empty, and
`linked_minus_planned_bytes`. The check fails when the linked ITCM is over the
limit and warns when it is over the plan.

**Ports with source attributes** pass `--train` and
`--itcm-marks "$SNESDS_ROOT/itcm_speed.txt"` with `--cold-header`, and no
`--itcm-lib`. For training, `itcm-train` without `--itcm-lib` takes
`--report build/fit/program.json` and writes headers. Use one as
`SNESDS_FIT_HEADER` for that link and skip `fit`. Build the trial link with
an empty header, not with an earlier result. With profiles, `fit` repeats the
`SNESDS_WARM_name` lines of what it keeps. Without profiles it does not, so a
body that an earlier header moved in would fall out.

**Limits**

- The list names compiler output, promoted bodies included. Train again after
  a change of compiler, options, runtime or game code.
- A profile describes one program, so `fit` then never asks for a packed
  split. To keep one, generate with fixed `--experimental-packed-fast-count`
  and `--experimental-packed-secondary-calls` in every image.
- Check the result on a route that was not used for training, as well as
  guest state, pixels and heap. See
  [the measurements](PERFORMANCE.md#choose-itcm-from-profiles).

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
every input section of `.text`, `.rodata`, `.data` and `.bss` that both
maps have first, in the reference's order. Before each one, fill moves the
location to its reference address modulo the way. A section that changed
size keeps its start, and one that grew pushes the next into the next way.
New sections follow in the linker's order.

A section is the same in both maps when its file and name are, with two
additions:

- **Objects with functions in ITCM.** `itcm-objects` replaces the archive
  member `LIB:X.o` by a changed copy `.../itcm/X.o`, for all its sections. The
  two count as one object. All copies come from one archive: the one that
  most often has the member that the copy replaces. If the maps do not settle
  that, the copies are reported and not held. Other objects named `X.o` stay
  separate.
- **LTO partitions.** Their file names are random and their numbers mean
  nothing, so the section name alone decides. That holds functions, and data
  built with `-fdata-sections`. Without it, each partition has one `.rodata`,
  `.data` and `.bss` with contents of its own, which cannot be held.

**Functions that move.** One that goes into ITCM leaves a hole. Fill takes it
up, less any whole ways, like that of a removed section. One that comes back
from ITCM has no reference position. It follows the held sections, so it moves
none of them, but its own cache position is arbitrary.

`build/game/hold.json` accounts for each output section of the ordinary link:

| Field | Meaning |
| --- | --- |
| `output_bytes` | Size: the sum of the held, `moved_from_itcm`, `unmatched` and `unplaceable` bytes |
| `held_bytes`, `held_percent` | Kept at the reference's cache position |
| `moved_to_itcm_bytes`, `moved_from_itcm_bytes` | Moved on purpose. The first are no longer in this section |
| `unmatched_bytes`, `unmatched` | Not held, and every such section of either link with the reason |
| `unplaceable_bytes` | Fill, linker stubs, and merged strings and constants |

The hold is complete when `unmatched` is empty. The section counts are held,
changed in size, removed, new and ambiguous (a name that repeats).
The report describes the ordering file. `build/game/game.plain.map` keeps the
ordinary layout, and `build/game/game.map` shows the held one.

The fill costs heap, and `fit --final-map` checks the held image like any
other. The reference must be a final map of the same port with the same
linker scripts and archive paths. The mode keeps a layout. It does not look
for a better one.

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
and writes `build/game/snesds.nds`. Without `rom.sfc` the program takes [its
ROM](#the-rom-of-a-cartridge) from the card. A cartridge needs at least one file, or
the program stops at boot. The script adds an empty one if there is no other. A
tree for `tools/pack_cartridge.sh` has to have one.

- Set `SNESDS_CODE_PAGES_DIR` to the directory of linked page images to pack
  them into `nitro:/pages.bin`. They have to be linked for
  [the slots of the program](#slots-of-code-pages).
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
| `runtime-units --map MAP --elf ELF --sources LIST[,LIST...] [--cold LIST]` | List what each unit of the portable runtime occupies in a link, as ARM, Thumb, constants and ITCM, and which [cold units](PORTING.md#runtime-units-compiled-for-size) were compiled for speed. `build_arm9.sh` writes it to `build/game/runtime-units.txt` and prints the last line. |
| `profile-report ELF DUMP [N]` | Resolve sampled ARM9 PCs and optional destination addresses. The default is the top 30. |
| `superfx-report [--limit N] FILE` | List the routines of a translated Super FX program that may cost the most on the ARM9, from the `--report` of `v2regen gsu`. The compiler counts what each routine does, and this command holds the prices. It is a ranking for hand-written replacements and not a prediction: a loop is taken to run eight times. The default is the top 30. |
| `guard-report --report FILE --nm FILE [--profile DIR] ...` | Join the compiler's optimization report with the linked program and an ARM9 profile: [which guarded helpers were linked, how often a guard held and what they cost](#guarded-helpers). |
| `assumption-counts ELF` | Locate the promotion counters in an unstripped ARM9 executable for [recording failed assumptions](#recording-failed-assumptions). |
| `rom-census-report DIR [NAME...]` | Read `NAME.rw` ROM watch traces, measure working sets and estimate page loads for a 1 MiB ROM. Omitting names selects all traces in the directory. |

### Recording failed assumptions

Generate the program with `-fpromote-count` and without `-fpromote-observed`.
Use the unstripped ARM9 ELF from the same link as the cartridge.
`assumption-counts` prints the address and byte count of
`g_sr_assumption_counts` as `0xADDRESS:BYTES`. For a replay runner that saves
a memory range at the end of the run, use that pair with its `--dump` option.

```sh
table=$(sh "$SNESDS_ROOT/tools/snesds" assumption-counts build/game/game.elf) || exit 1
"$RUNNER" game.nds --guest-keys input.csv --frames 20000 --dump "$table:run.bin"
v2regen observations --rom game.sfc --out observed.txt run.bin
```

The compiler checks the recording format, ROM identity and any failed parity
proofs. It can combine recordings of the same ROM. Regenerate with
`-fpromote-observed --promote-observations observed.txt` and compare that
build against the ordinary translation on a separate route.

Counting changes the generated code and needs extra memory. Recheck the
[boot heap](#boot-heap) for a stock build. Exclude counting builds from
performance comparisons and releases.

### Guarded helpers

The compiler names in its optimization report the functions that return whether
a guard held. `guard-report` finds them in the linked program and measures them.
Keep the ELF, the report and the manifest of one build together.

```sh
arm-none-eabi-nm -S build/game.elf > build/game.nm
sh "$SNESDS_ROOT/tools/snesds" guard-report --report build/sites.json \
  --nm build/game.nm --watch build/guards.txt --out build/link.json
# Add these options to the timed interpreter replay.
# --arm9-profile build/run --profile-window 1000:2000 --profile-returns build/guards.txt
sh "$SNESDS_ROOT/tools/snesds" guard-report --report build/sites.json \
  --nm build/game.nm --profile build/run --manifest build/passes.json \
  --out build/measured.json
```

`linked` lists the helpers in the program and `unlinked` those without a symbol.
Inlining, folding, dropped sections and overlays can hide a helper. Without a
profile, `window` is absent and zeros are no evidence.

`families` has the linked bytes, calls and costs. A one means that the guarded
operation succeeded, zero means fallback. Unknown and unfinished returns stay
apart. A shared proof serves several passes, so do not count its calls again for
each. `successful_guards_avoided` and `successful_bounds_avoided` multiply the
checks that one success saves by the successes. `exclusive` counts instructions
in the helper itself, inclusive figures also those of its callees. `overall` is
the whole profile.

With `--manifest` the output repeats the compiler's optimization manifest with
`exercised` filled in for each pass: true after a success, false if every return
is known and none succeeded, null otherwise. With `--baseline` it has the change
from an earlier output for the same window. The tool checks symbols, windows and
entry counts, and cannot tell whether two runs had the same input.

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
