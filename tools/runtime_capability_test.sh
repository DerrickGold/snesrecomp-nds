#!/bin/sh
# What the layer saves by relying on the runtime has to be declared by that
# runtime. Compiles the boot heap budget and the loader against this runtime,
# against the same one without its declarations, and against any older runtime
# folders given as arguments. Requires BlocksDS, no game files.
set -eu
SNESDS_ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$SNESDS_ROOT/tools/runtime.sh"
cd "$SNESDS_ROOT"
mkdir -p build
dir=$(mktemp -d "$PWD/build/capability-test.XXXXXX")
trap 'rm -rf "$dir"' EXIT
fail() { echo "$*" >&2; exit 1; }

# compile RUNTIME SOUND FILE OBJECT [flags]: as build_arm9.sh and a core makefile do
compile() {
    (
        rt=$1 SNESDS_SOUND_CPU=$2 SNESDS_STOCK_RAM=1 file=$3 object=$4
        shift 4
        unset SNESDS_RUNTIME_DEFS
        . "$SNESDS_ROOT/tools/env.sh"
        arm-none-eabi-gcc -mthumb -mcpu=arm946e-s+nofp -std=gnu23 -specs="$SNESDS_ROOT/arm9/ds_arm9_4mb.specs" \
            -I"$BLOCKSDS/libs/libnds/include" -Iinclude -Iarm9 -I"$rt/include" -I"$rt/src" -I"$rt/src/core" \
            -I"$rt/src/snes" -I"$rt/src/support" -I"$rt/src/runner" $SNESDS_RUNTIME_DEFS \
            -DSNESDS_ROM_PAGING=1 -DSNESRECOMP_ROM_PAGING=1 -Os "$@" -c "$file" -o "$object" 2>"$dir/log"
    )
}
. "$SNESDS_ROOT/tools/env.sh"
# budget OBJECT PART: an absolute symbol of boot_heap.c
budget() { printf '%d' "0x$(arm-none-eabi-nm "$1" | awk -v s="__snesds_boot_heap_$2" '$3==s {print $1}')"; }

new=$SNESDS_RUNTIME
cp -R "$new" "$dir/undeclared"
config=$dir/undeclared/include/snesrecomp/runtime_config.h
grep -v '^#define SNESRECOMP_HAS_\(LOCAL_APU\|HOT_OPTIMIZE\) ' "$config" >"$dir/config.h"
mv "$dir/config.h" "$config"

compile "$new" any arm9/boot_heap.c "$dir/full.o" || { cat "$dir/log"; fail "current runtime, any"; }
full=$(budget "$dir/full.o" runtime) core=$(budget "$dir/full.o" dsp_accuracy)
[ "$core" = 7744 ] || fail "S-DSP core budget is $core, not 7744"

compile "$new" arm7 arm9/boot_heap.c "$dir/small.o" || { cat "$dir/log"; fail "current runtime, arm7"; }
small=$(budget "$dir/small.o" runtime)
[ "$(budget "$dir/small.o" dsp_accuracy)" = 136 ] || fail "arm7: the S-DSP core is still budgeted"
[ $((full - small)) -gt 49000 ] || fail "arm7: only $((full - small)) bytes less for the machine"

for rt in "$dir/undeclared" "$@"; do
    compile "$rt" any arm9/boot_heap.c "$dir/old.o" || { cat "$dir/log"; fail "$rt, any"; }
    [ "$(budget "$dir/old.o" dsp_accuracy)" = 7744 ] || fail "$rt: the S-DSP core is not budgeted"
    if [ "$rt" = "$dir/undeclared" ]; then
        [ "$(budget "$dir/old.o" runtime)" = "$full" ] || fail "undeclared: another budget"
    fi
    for file in arm9/boot_heap.c "$rt/src/snes/dsp.c"; do
        if compile "$rt" arm7 "$file" "$dir/bad.o"; then fail "$rt: arm7 was accepted for $file"; fi
        grep -q 'needs a snesrecomp-go runtime with SNESRECOMP_HAS_LOCAL_APU' "$dir/log" || { cat "$dir/log"; fail "$rt: no clear message"; }
    done
    if compile "$rt" any "$rt/src/snes/ppu.c" "$dir/bad.o" -w -DSNESDS_COLD_UNIT=1; then fail "$rt: a cold unit was accepted"; fi
    grep -q 'needs a snesrecomp-go runtime with SNESRECOMP_HAS_HOT_OPTIMIZE' "$dir/log" || { cat "$dir/log"; fail "$rt: no clear message"; }
    echo "$(basename "$rt"): full budget $(budget "$dir/old.o" runtime) + $(budget "$dir/old.o" dsp_accuracy), requests refused"
done

# A core library built with the sound processor cannot be linked by a loader
# whose budget leaves it out.
symbol=g_sr_runtime_without_local_apu
compile "$new" arm7 arm9/main.c "$dir/main.o" || { cat "$dir/log"; fail "loader"; }
arm-none-eabi-nm "$dir/main.o" | grep -q " U $symbol$" || fail "the loader does not check the core library"
compile "$new" any arm9/main.c "$dir/main.o" || { cat "$dir/log"; fail "loader"; }
if arm-none-eabi-nm "$dir/main.o" | grep -q "$symbol"; then fail "an ordinary loader needs $symbol"; fi
compile "$new" any "$new/src/snes/apu.c" "$dir/apu.o" -w
if arm-none-eabi-nm "$dir/apu.o" | grep -q "$symbol"; then fail "an ordinary runtime claims to have no sound processor"; fi
compile "$new" arm7 "$new/src/snes/apu.c" "$dir/apu.o" -w
arm-none-eabi-nm "$dir/apu.o" | grep -q " R $symbol$" || fail "the reduced runtime does not say so"
echo "Runtime capabilities passed: machine $full -> $small, S-DSP core 7744 -> 136"
