#!/bin/sh
set -eu
SNESDS_ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$SNESDS_ROOT/tools/runtime.sh"
cd "$SNESDS_ROOT"
dir=$(mktemp -d "${TMPDIR:-/tmp}/snesds-rom.XXXXXXXX")
trap 'rm -rf "$dir"' EXIT
rt=$SNESDS_RUNTIME/src
budget() {
    "${CC:-cc}" -std=c11 -O2 -Iinclude -I"$SNESDS_RUNTIME/include" -I"$rt" "$@" \
        tools/rom_budget_test.c "$rt/snes/rom.c" -o "$dir/budget"
}
budget
"$dir/budget"
budget -DSNESDS_ROM_PRIMARY_BYTES=8192 -DSNESDS_ROM_SECONDARY_BYTES=4096
"$dir/budget"
budget -DSNESDS_ROM_PRIMARY_BYTES=4096 -DSNESDS_ROM_SECONDARY_BYTES=0
"$dir/budget"
for invalid in SNESDS_ROM_PRIMARY_BYTES=123 SNESDS_ROM_SECONDARY_BYTES=524288; do
    if budget "-D$invalid" 2>"$dir/error"; then exit 1; fi
    grep -q 'pager budget' "$dir/error"
done
"${CC:-cc}" -std=c11 -O2 -I"$SNESDS_RUNTIME/include" -I"$rt/support" tools/rom_progress_test.c "$rt/support/sha256.c" -o "$dir/progress"
"$dir/progress"
# The runtime's reference to the constant is weak. Apple's linker has to be told.
case "$(uname)" in Darwin) weak=-Wl,-U,_g_sr_rom_identity ;; *) weak= ;; esac
for code in "" -DROM_A; do
    for fx in 0 1; do
        "${CC:-cc}" -std=gnu11 -O2 -Wall -Wextra -Wno-missing-field-initializers -Werror $code -DSNESRECOMP_SUPERFX=$fx -Iinclude \
            -I"$SNESDS_RUNTIME/include" -I"$rt/support" tools/rom_open_test.c "$rt/support/sha256.c" $weak -o "$dir/open"
        "$dir/open" >/dev/null
    done
done
