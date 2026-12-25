#!/bin/sh
# An upload to the boot program through the portable runtime, the ARM9 link
# and the ARM7, on the host: as the loops are written, with the waits handed
# to the ARM7, and with the program running ahead of it. All three must leave
# the same sound processor, clocks and registers. Needs CMake for the runtime.
set -eu
SNESDS_ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$SNESDS_ROOT/tools/runtime.sh"
cd "$SNESDS_ROOT"
mkdir -p build
dir=$(mktemp -d "$PWD/build/spc7-exchange.XXXXXXXX")
trap 'rm -rf "$dir"' EXIT
# The runtime as a cartridge builds it: platform hooks, the latest block only.
common="-DSNESRECOMP_PLATFORM_HOOKS=1 -DSNESRECOMP_REMOTE_APU_POLLS=1 -DSNESRECOMP_APU_IPL_BYTES=1 \
-DSNESRECOMP_BLOCK_TRACE_MODE=2 -DSNESRECOMP_COMPACT_SHIPPING=1 -DSNESRECOMP_MINIMAL_ACTIVATION_STACK=1 \
-DSNESRECOMP_MINIMAL_ENTRY_DIAGNOSTICS=1 -DSNESRECOMP_TRACE=0 -DSNESRECOMP_TRACE_RECORDER=0 \
-DSNESRECOMP_WATCHDOG=0 -DSNESRECOMP_COUNT_WATCHDOG_HEADERS=1 -DSNESRECOMP_WAIT_STATS=1"
build() { # NAME EXTRA: the runtime and the test with it
    cmake -S "$SNESDS_RUNTIME" -B "$dir/$1" -DBUILD_TESTING=OFF -DCMAKE_BUILD_TYPE=Release \
        -DSNESRECOMP_ENABLE_IPO=OFF -DCMAKE_C_FLAGS="$common $2" -DCMAKE_CXX_FLAGS="$common $2" >"$dir/$1.log" 2>&1
    cmake --build "$dir/$1" --target snesrecomp_runtime -j 3 >>"$dir/$1.log" 2>&1 || { tail -20 "$dir/$1.log"; exit 1; }
}
build on "-DSNESRECOMP_WAIT_EXCHANGE=1"
build off "-DSNESRECOMP_WAIT_EXCHANGE=0"
for handshake in 0 1 2; do
    for runtime in on off; do
        extra=-DSNESRECOMP_WAIT_EXCHANGE=1
        [ $runtime = off ] && extra=-DSNESRECOMP_WAIT_EXCHANGE=0
        ${CC:-cc} -O2 -std=gnu11 -Wall -Wextra -Wno-unused-function -Wno-sign-compare -Wno-unused-parameter ${CFLAGS:-} -UNDEBUG \
            $common $extra -DSNESDS_APU_WAITS=1 -DSNESDS_CHUNK_APU_TRANSFERS=1 -DSNESDS_ARM7_IPL_HANDSHAKE=$handshake \
            -I"$SNESDS_ROOT/tools/host" -I"$SNESDS_ROOT/include" -I"$SNESDS_ROOT/arm7" -I"$SNESDS_ROOT/arm9" \
            -I"$SNESDS_RUNTIME/include" -I"$SNESDS_RUNTIME/src" -I"$SNESDS_RUNTIME/src/snes" -I"$SNESDS_RUNTIME/src/core" \
            -I"$SNESDS_RUNTIME/src/runner" -I"$SNESDS_RUNTIME/src/support" \
            "$SNESDS_ROOT/tools/spc7_exchange_test.c" "$dir/$runtime/libsnesrecomp_runtime.a" -lc++ -lm -o "$dir/test-$runtime"
    done
    for bytes in 2 31 32 33 200 1000; do
        "$dir/test-on" written $bytes >"$dir/written"
        "$dir/test-off" waits $bytes >"$dir/waits"
        "$dir/test-on" exchange $bytes >"$dir/exchange"
        for run in waits exchange; do
            if [ "$(grep '^state' "$dir/written")" != "$(grep '^state' "$dir/$run")" ]; then
                echo "handshake $handshake, $bytes bytes: $run leaves another machine" >&2
                grep -h '^state' "$dir/written" "$dir/$run" >&2
                exit 1
            fi
        done
        [ $bytes = 1000 ] && grep -h '^work' "$dir/written" "$dir/waits" "$dir/exchange"
    done
done
echo "Exchange checks passed"
