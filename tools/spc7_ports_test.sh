#!/bin/sh
# Host regression test of both ends of the live audio ring.
set -eu
SNESDS_ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$SNESDS_ROOT/tools/runtime.sh"
mkdir -p build
dir=$(mktemp -d "$PWD/build/spc7-ports.XXXXXXXX")
trap 'rm -rf "$dir"' EXIT
for mode in strict relaxed echo mixer receipts receipts_echo waits waits_polls waits_relaxed; do
    case $mode in
        strict) flags= ;;
        waits) flags="-USNESDS_BATCH_APU_POLLS -DSNESDS_BATCH_APU_POLLS=0 -DSNESDS_APU_WAITS=1" ;;
        waits_polls) flags=-DSNESDS_APU_WAITS=1 ;;
        waits_relaxed) flags="-USNESDS_BATCH_APU_POLLS -DSNESDS_BATCH_APU_POLLS=0 -DSNESDS_APU_WAITS=1 -DSNESDS_RELAXED_PORTS=1" ;;
        relaxed) flags=-DSNESDS_RELAXED_PORTS=1 ;;
        echo) flags="-DSNESDS_RELAXED_PORTS=1 -DSNESDS_EARLY_ECHO_MASK=8" ;;
        mixer) flags=-DSNESDS_DSP_MIX_GUARD=1 ;;
        receipts) flags="-DSNESDS_APU_RECEIPTS=1 -DSNESDS_STOCK_PACKED_IR=1" ;;
        receipts_echo) flags="-DSNESDS_APU_RECEIPTS=1 -DSNESDS_STOCK_RAM=0 -DSNESDS_RELAXED_PORTS=1 -DSNESDS_EARLY_ECHO_MASK=8" ;;
    esac
    ${CC:-cc} -O2 -std=gnu11 -Wall -Wextra -Wno-unused-function -Wno-sign-compare ${CFLAGS:-} -UNDEBUG \
        -DSNESRECOMP_PLATFORM_HOOKS=1 -DSNESDS_BATCH_APU_POLLS=1 $flags \
        -I"$SNESDS_ROOT/tools/host" -I"$SNESDS_ROOT/include" -I"$SNESDS_ROOT/arm7" -I"$SNESDS_ROOT/arm9" \
        -I"$SNESDS_RUNTIME/include" -I"$SNESDS_RUNTIME/src" -I"$SNESDS_RUNTIME/src/snes" \
        "$SNESDS_ROOT/tools/spc7_ports_test.c" -o "$dir/test" -lm
    "$dir/test"
done
