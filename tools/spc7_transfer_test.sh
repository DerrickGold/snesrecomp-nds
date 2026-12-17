#!/bin/sh
# spc7_transfer_test.sh: build and run the host test of computed IPL uploads (spc7_transfer_test.c).
# Run from the platform or game directory.
set -eu
SNESDS_ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$SNESDS_ROOT/tools/runtime.sh"
mkdir -p build/spc
cc -O1 -g -std=gnu11 -w -DSNESDS_STOCK_RAM=1 -DSNESDS_CHUNK_APU_TRANSFERS=1 -DSNESRECOMP_APU_IPL_BYTES=1 \
    -I"$SNESDS_ROOT/tools/host" -I"$SNESDS_ROOT/arm7" -I"$SNESDS_ROOT/include" -I"$SNESDS_RUNTIME/include" \
    "$SNESDS_ROOT/tools/spc7_transfer_test.c" -o build/spc/transfer -lm
exec build/spc/transfer "$@"
