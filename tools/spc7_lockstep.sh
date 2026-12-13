#!/bin/sh
# spc7_lockstep.sh: build and run the host lockstep test of the ARM7 SPC700 interpreter
# Run from the platform or game directory. Supply build/spc/aram.bin for a driver run.
set -eu
SNESDS_ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$SNESDS_ROOT/tools/runtime.sh"
mkdir -p build/spc
cc -O2 -std=gnu11 -w -I"$SNESDS_ROOT/tools" -I"$SNESDS_ROOT/arm7" \
    -I"$SNESDS_RUNTIME/src/snes" "$SNESDS_ROOT/tools/spc7_lockstep.c" -o build/spc/lockstep
set --
if [ -f build/spc/aram.bin ]; then set -- build/spc/aram.bin; fi
exec build/spc/lockstep "$@"
