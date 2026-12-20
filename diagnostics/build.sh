#!/bin/sh
set -eu
here=$(cd "$(dirname "$0")" && pwd)
SNESDS_ROOT=${SNESDS_ROOT:-$(dirname "$here")}
SNESDS_ROOT=$(cd "$SNESDS_ROOT" && pwd)
. "$SNESDS_ROOT/tools/runtime.sh"
export SNESDS_RUNTIME SNESDS_SPC_BATCHING=upload
. "$SNESDS_ROOT/tools/env.sh"
out=${1:-build/nds/diagnostics}
mkdir -p "$out"
out=$(cd "$out" && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/snesds-probe.XXXXXX")
trap 'rm -rf "$work"' EXIT
cd "$work"
sh "$SNESDS_ROOT/tools/snesds" fixtures
# Leave the stock stack guard intact. Keep the interpreter at -O2 and save
# local RAM in the wrappers. The ordinary game build keeps its own settings.
export SNESDS_STOCK_RAM=1 SPC7_OPT="-O2 -fno-inline-small-functions -fno-guess-branch-probability"
export SNESDS_ARM7_LOCAL_IRQ=1
export SNESDS_ARM7_CFLAGS="-DSNESDS_STOCK_PACKED_IR=1 -DSNESDS_IRQ_PROBE=1 -Os -Werror"
# Link a second copy of the same SDK dispatch routine for the main-RAM
# control. Both copies use the real IRQ table and the local thread notifier.
arm-none-eabi-ar p "$BLOCKSDS/libs/libnds/lib/libnds7.a" interruptDispatcher.s.o > dispatch.o
arm-none-eabi-objcopy --redefine-sym IntrMain=ProbeMainIrq \
    --rename-section .text.IntrMain=.ewram_text.probe dispatch.o probe-irq.o
export SNESDS_ARM7_EXTRA_OBJECTS=probe-irq.o
SNESDS_ARM7_ENTRY="$here/arm7.c" sh "$SNESDS_ROOT/tools/build_arm7.sh"
arm7=build/arm7-stock/arm7.elf
# Catch linker changes that would silently invalidate the comparison.
arm-none-eabi-nm "$arm7" | awk '
    $3=="CheckMain" && $1~/^0238/ {main=1}
    $3=="CheckLocal" && $1~/^03/ {localcode=1}
    $3=="Spc7_Pump" && $1~/^0238/ {pump=1}
    $3=="LocalSpin" && $1~/^03/ {spin=1}
    $3=="Live" && $1~/^0238/ {live=1}
    $3=="ProbeMainIrq" && $1~/^0238/ {control=1}
    END {exit !(main && localcode && pump && spin && live && control)}'
arm-none-eabi-gcc -mcpu=arm946e-s+nofp -marm -O2 -std=gnu11 -Wall -Wextra -Werror \
    -ffunction-sections -fdata-sections -DSNESDS_STOCK_RAM=1 -DSNESDS_STOCK_PACKED_IR=1 \
    -specs="$BLOCKSDS/sys/crts/ds_arm9.specs" -DARM9 -D__NDS__ -D__BLOCKSDS__ \
    -I"$BLOCKSDS/libs/libnds/include" -I"$SNESDS_ROOT/include" -I. "$here/arm9.c" \
    -L"$BLOCKSDS/libs/libnds/lib" -Wl,--gc-sections -Wl,--start-group -lnds9 -lc -Wl,--end-group -o arm9.elf
# The video kernels and the local store control must use the TCMs.
arm-none-eabi-nm arm9.elf | awk '
    $3=="VideoCopy" && $1~/^01ff/ {copy=1}
    $3=="VideoTime" && $1~/^01ff/ {timing=1}
    $3=="fast" && $1~/^02ff/ {localdata=1}
    END {exit !(copy && timing && localdata)}'
SNESDS_BANNER_TITLE='SNESDS Timing;Hardware diagnostics' \
    sh "$SNESDS_ROOT/tools/pack_cartridge.sh" probe.nds arm9.elf "$arm7" nitro
cp probe.nds "$out/SnesDsTiming.nds"
echo "$out/SnesDsTiming.nds"
