#!/bin/sh
# The actual ARM7 upload loop and scalar packet interpreter, hosted without DS hardware.
set -eu
SNESDS_ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$SNESDS_ROOT/tools/runtime.sh"
cd "$SNESDS_ROOT"
mkdir -p build
dir=$(mktemp -d "$PWD/build/spc7-packets.XXXXXXXX")
trap 'rm -rf "$dir"' EXIT
for mode in 1 2; do
    ${CC:-cc} -DSNESDS_ARM7_IPL_HANDSHAKE=$mode -std=gnu11 -O2 -Wall -Wextra -Wno-unused-function -Wno-sign-compare ${CFLAGS:-} \
        -Iinclude -Iarm7 -I"$SNESDS_RUNTIME/include" tools/spc7_packets_test.c -o "$dir/test"
    "$dir/test"
done
