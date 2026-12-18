#!/bin/sh
# Synthetic Super FX board. Requires the matching snesrecomp-go source and BlocksDS.
set -eu
SNESDS_ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$SNESDS_ROOT/tools/runtime.sh"
SNESDS_STOCK_RAM=1
. "$SNESDS_ROOT/tools/env.sh"
cd "$SNESDS_ROOT"
mkdir -p build
dir=$(mktemp -d "$PWD/build/gsu-test.XXXXXX")
trap 'rm -rf "$dir"' EXIT
rom="$dir/image.sfc"
# 00:8000 IWT R14,#$A000 / GETB / FMULT / TO R5 / ROL / STOP / NOP. Put a distinctive byte
# on a separate physical page and declare LoROM cartridge type $13.
dd if=/dev/zero of="$rom" bs=32768 count=1 2>/dev/null
printf '\376\000\240\357\237\025\004\000\001' | dd of="$rom" conv=notrunc 2>/dev/null
printf '\265' | dd of="$rom" bs=1 seek=8192 conv=notrunc 2>/dev/null
printf '\040\023\005' | dd of="$rom" bs=1 seek=32725 conv=notrunc 2>/dev/null
# Complement/checksum pair and reset vector for this exact synthetic image.
printf '\116\371\261\006' | dd of="$rom" bs=1 seek=32732 conv=notrunc 2>/dev/null
printf '\000\200' | dd of="$rom" bs=1 seek=32764 conv=notrunc 2>/dev/null
rt=$SNESDS_RUNTIME
go -C "$rt/.." run ./cmd/v2regen gsu --rom "$rom" --entry 00:8000 --out "$dir/program.c" --report "$dir/report.json"
grep -Eq '"q15_fusions":[[:space:]]*1([^0-9]|$)' "$dir/report.json"

# Mark GETB, immediately after the GSU has latched the adapter's ROM byte.
go -C "$rt/.." run ./cmd/v2regen gsu --rom "$rom" --entry 00:8000 --hook 00:8003 --out "$dir/marked.c"

inc="-Iinclude -Iarm9 -I$rt/include -I$rt/src -I$rt/src/core -I$rt/src/snes -I$rt/src/support -I$rt/src/runner"
sources="tools/gsu_test.c arm9/rom_shadow.c $rt/src/snes/cart.c $rt/src/snes/rom.c $rt/src/snes/snes_other.c"
while read -r source; do
    sources="$sources $rt/$source"
done <runtime-superfx-sources.txt
flags="-Os -ffunction-sections -fdata-sections -DSNESRECOMP_SUPERFX=1 -DSNESDS_ROM_PAGE_BYTES=4096"
paged="-DSNESDS_ROM_PAGING=1 -DSNESRECOMP_ROM_PAGING=1"
case "$(uname)" in
    Darwin) gc="-Wl,-dead_strip" ;;
    *) gc="-Wl,--gc-sections" ;;
esac
for mode in resident shadow paged indexed; do
    case "$mode" in
        resident) defs="" ;;
        shadow) defs="-DSNESDS_ROM_SHADOW=1 -DSNESRECOMP_ROM_SHADOW=1" ;;
        paged) defs="$paged" ;;
        indexed) defs="$paged -DSNESDS_SPLIT_ROM_HITS=1 -DSNESDS_DTCM_ROM_INDEX=8" ;;
    esac
    for unit in program marked; do
        cc -std=c11 $inc $flags $defs $gc -DSNESRECOMP_PLATFORM_HOOKS=1 \
            -DSNESDS_STOCK_RAM=0 -DSNESDS_ROM_CACHE_SLOTS=3 -include snesds_runtime_config.h \
            $sources "$dir/$unit.c" -o "$dir/host"
        "$dir/host" "$rom"
        if [ "$unit" = marked ]; then
            "$dir/host" "$rom" decline
            "$dir/host" "$rom" replace
        fi
    done
    echo "Super FX $mode passed (plain, unbound, decline, replace)"
done

# Cross-compile the full loader and link the synthetic program, GSU runtime
# and real pager into a retail ARM9 ELF. No game files or ARM7 image needed.
arm="-mthumb -mcpu=arm946e-s+nofp -std=gnu23 -specs=$SNESDS_ROOT/arm9/ds_arm9_4mb.specs -I$BLOCKSDS/libs/libnds/include"
arm-none-eabi-gcc $arm $inc $SNESDS_RUNTIME_DEFS -Os -c arm9/main.c -o "$dir/plain.o"
if arm-none-eabi-nm "$dir/plain.o" | grep -q sr_gsu_; then
    echo "Unexpected Super FX dependency in ordinary build" >&2
    exit 1
fi
for unit in program marked; do
    arm-none-eabi-gcc $arm $inc $flags $SNESDS_RUNTIME_DEFS $paged \
        arm9/main.c $sources "$dir/$unit.c" -L"$BLOCKSDS/libs/libnds/lib" \
        -Wl,--start-group -lnds9 -lc -Wl,--end-group -o "$dir/arm9.elf"
    arm-none-eabi-nm "$dir/arm9.elf" | grep -q ' g_sr_gsu_program$'
    if [ "$unit" = marked ]; then
        arm-none-eabi-nm "$dir/arm9.elf" | grep -q ' sr_gsu_offer_region$'
    fi
    arm-none-eabi-size "$dir/arm9.elf"
done
