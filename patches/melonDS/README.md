# melonDS development runners

The [timing patch](0001-arm9-cache-timing.patch) adds an optional ARM9 cache model, a **4 MiB** SDL3 runner, profiling tools and tests. It works on its own. The [memory patch](0002-debug-32mib.patch) applies on top and adds a second runner with **32 MiB** of emulated main RAM. Both run in DS mode. These are command-line tools. The Qt frontend keeps its usual timing.

Use `melonds-stock --no-jit --arm9-cache timed` for performance comparisons. The [physical measurements](../../PERFORMANCE.md) show where the model helps and where it misses real bus contention. A 32 MiB run can isolate a memory limit or remove paging for an experiment. Only a stock 4 MiB run counts towards the hardware target.

## 1. Build the stock runner

Start in the root of `snesrecomp-nds` with the [probe prerequisites](../../README.md#try-it-without-a-game) installed. The commands assume a POSIX host with CMake, Ninja, pkg-config, SDL3 development files, Go 1.27.4 or newer and a C++ toolchain. They use a fresh upstream checkout at [`8818c4f`](https://github.com/melonDS-emu/melonDS/commit/8818c4fe2c48790c94bf84d49e91bbd82efe5ebc). Keep the shell open for the remaining commands.

```sh
platform="$PWD"
patches="$platform/patches/melonDS"
sh diagnostics/build.sh
probe="$platform/build/nds/diagnostics/SnesDsTiming.nds"

git clone https://github.com/melonDS-emu/melonDS.git ../melonDS-nds-test
cd ../melonDS-nds-test
git checkout --detach 8818c4fe2c48790c94bf84d49e91bbd82efe5ebc
git apply --check --whitespace=error "$patches/0001-arm9-cache-timing.patch"
git apply --index --whitespace=error "$patches/0001-arm9-cache-timing.patch"

cmake -S . -B build-core -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_QT_SDL=OFF -DBUILD_BIGRAM_RUNNER=ON \
  -DENABLE_GDBSTUB=OFF -DENABLE_OGLRENDERER=OFF -DENABLE_LTO_RELEASE=OFF
cmake --build build-core --target melonds-stock arm9-cache-test
build-core/arm9-cache-test
GOWORK=off go -C tools/bigram_runner test ./...
GOWORK=off go -C tools/bigram_runner build -o "$PWD/build-core/nds-report" ./cmd/nds-report
```

`BUILD_BIGRAM_RUNNER` is the CMake switch for the command-line targets even when only the first patch is applied. The stock executable rejects expanded RAM sizes. The patch includes a separate Go module under `tools/bigram_runner`. Its report commands and the optional memory probe use only the Go standard library.

## 2. Capture a reference

Run from the patched melonDS checkout. Give `--sd-output` a **new directory** on each run. The runner creates an empty virtual FAT card and exports its files on exit. It does not mount a physical card. Its 32 MiB storage image is separate from the DS main RAM limit.

```sh
build-core/melonds-stock "$probe" --no-jit --headless --fast --frames 6200 \
  --arm9-cache timed --cache-csv stock-cache.csv --sd-output timing-stock
sh "$platform/tools/snesds" compare --arm7 timing-stock/files/snesds-timing.csv
```

Check the startup log for `main RAM 4 MB` and `JIT off`. A complete v3.2 report has 3,936 timing rows on a working FAT and NitroFS setup, zero flags and a final `# end`. If the file is missing or incomplete, allow more display frames. The [probe guide](../../diagnostics/README.md) explains the rows. Use the same probe cartridge on the physical DS. A host wall-clock FPS printed at process exit measures how fast the computer ran melonDS.

| Interpreter setting | Use |
| --- | --- |
| `--arm9-cache off` | Original scheduling. This is the default. |
| `--arm9-cache report` | Track tags and estimate costs while preserving original scheduling. |
| `--arm9-cache timed` | Apply estimated costs as the interpreter runs, including across display and interrupt boundaries. |
| `--arm9-costs 50:100:0` | In timed mode, retain half the instruction refill cost, full data read refill cost and zero dirty writeback cost. Use 0, 50 or 100 per field. The default is `100:100:100`. |

Report and timed modes require `--no-jit`. Scaling costs preserves cache tags, issue costs, maintenance and replacement. Even `0:0:0` differs from `off`. Compare independent runs when asking what changed in the schedule. The legacy cycles in a timed CSV describe the instruction stream that ran under timed scheduling.

### Collect code coverage

Add `--no-jit --coverage run.cov` to a game run. Both runners record ARM9
execution in their selected main RAM window. Keep the matching ELF, map and
generated sources. Use [`snesds coverage-report`](../../TOOLS.md#measure-code-coverage)
to compare captures from the same build. ITCM is outside this window.

### Profile a game

Use a cartridge that can boot with the required assets and replay already available. The runner's fresh SD card starts empty. Use the matching ARM9 ELF or symbol map to find a function entered once per guest frame, such as `RtlRunFrame` when that symbol is present. Supply its address as `FRAME_PC` and the cartridge path as `NDS`. Adjust the bounds for the recording. The profile directory must be new.

```sh
build-core/melonds-stock "$NDS" --no-jit --headless --fast --frames 10000 \
  --arm9-cache timed --guest-frame-pc "$FRAME_PC" --guest-csv guest.csv \
  --arm9-profile execution --profile-window 3200:4200
build-core/nds-report guest guest.csv --window 3200 4200
build-core/nds-report execution execution guest.csv
```

- `--frames` counts DS display frames. The profile uses guest entries. Capture **both** boundaries for a window of 1,000 intervals. Use a longer run if the final boundary is missing.
- `--guest-wram ADDR` hashes the 128 KiB guest WRAM array at each entry. Supply the address of the array itself. A pointer variable's address would hash unrelated data.
- `--cache-csv FILE` measures each display frame. With `--cache-counter ADDR` pointing to an aligned guest frame counter, `build-core/nds-report cache FILE --window 3200 4200` summarizes a display-sampled window. Boundary timing avoids partial guest frames at the ends.
- `--symbols FILE` on `nds-report execution` accepts matching `arm-none-eabi-nm -S` output. Look at instruction steps, same-frame line reloads, read fills and writebacks together.

## 3. Optionally add the 32 MiB debugger

Continue in the same checkout with patch 1 applied. The synthetic RAM test uses `arm-none-eabi-gcc` and `arm-none-eabi-objcopy` from Wonderful. The stock target remains available.

```sh
git apply --check --whitespace=error "$patches/0002-debug-32mib.patch"
git apply --index --whitespace=error "$patches/0002-debug-32mib.patch"
cmake --build build-core --target melonds-stock melonds-bigram arm9-cache-test
build-core/arm9-cache-test
GOWORK=off go -C tools/bigram_runner test ./...

export PATH="${WONDERFUL_TOOLCHAIN:-/opt/wonderful}/toolchain/gcc-arm-none-eabi/bin:$PATH"
sh tools/bigram_runner/probe/build.sh
build-core/melonds-bigram tools/bigram_runner/probe/bigram-probe.nds \
  --ram 32 --no-jit --headless --fast --frames 2600 \
  --expect 0x020FFF00=0x0B16DA7A --expect 0x020FFF04=0 \
  --expect 0x020FFF0C=1 --expect 0x020FFF14=31
```

`melonds-bigram` defaults to 32 MiB and accepts `--ram 0|4|8|16|32`. Zero selects retail memory. The expanded window is contiguous at `0x0C000000–0x0DFFFFFF` in 32 MiB mode. The ordinary `0x02000000` window aliases its first 16 MiB. The probe reserves the first MiB for code and results, writes and reads the remaining 31 MiB and checks the alias. All four expectations must pass. Keep this probe off real hardware.

### Check that the timing model stayed the same

```sh
build-core/melonds-stock "$probe" --no-jit --headless --fast --frames 6200 \
  --arm9-cache timed --sd-output timing-both
build-core/melonds-bigram "$probe" --ram 32 --no-jit --headless --fast --frames 6200 \
  --arm9-cache timed --sd-output timing-expanded
cmp timing-stock/files/snesds-timing.csv timing-both/files/snesds-timing.csv
cmp timing-stock/files/snesds-timing.csv timing-expanded/files/snesds-timing.csv
```

The three runners produced byte-identical captures with the v2 cartridge. The v3 and v3.1 cartridges also matched between the stock and expanded runners built with both patches. Changing a game's linker layout can change the measured costs even when the model itself is unchanged.

The patches use [GPL-3.0-or-later](../../licenses/GPL-3.0.txt). See the [source notices](../../THIRD_PARTY_NOTICES.md).
