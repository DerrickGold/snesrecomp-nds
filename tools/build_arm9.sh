#!/bin/sh
# build_arm9.sh [--allow-unresolved]: compile snes-ds (snesds/arm9) and a game's port, then link
# them with the game's core archive into build/game/game.elf (+ .map, link.log, unresolved.txt).
# Run from the game's folder after sourcing its env (snesds/tools/env.sh), with:
#   SNESDS_RUNTIME    the snesrecomp-go runtime/ folder the core was built against
#   SNESDS_PORT_DIR   the port's C sources (the descriptor and host stubs)
#   SNESDS_PORT_INC   include flags for the port (the game's headers)
#   SNESDS_PORT_DEFS  defines for the port only (the game's own switches)
#   SNESDS_CORE_LIB   the game's core archive: runtime + game code + generated code, built
#                     with $SNESDS_RUNTIME_DEFS
#   SNESDS_ITCM_LIST  optional: functions to copy into ITCM (snesds itcm-objects format)
# Test options: SNESDS_CFLAGS (both halves), SNESDS_LDFLAGS, SNESDS_NO_ITCM=1,
# SNESDS_ROM_SHADOW=1 or SNESDS_ROM_PAGING=1 (build the core with the same option).
# snes-ds is compiled with only the runtime, snesds/ and libnds on its include path, so a game
# header there fails the build.
set -e
: "${SNESDS_RUNTIME:?}" "${SNESDS_PORT_DIR:?}" "${SNESDS_CORE_LIB:?}"
S=${SNESDS_ROOT:?} RT=$SNESDS_RUNTIME
# The port may have extended SNESDS_RUNTIME_DEFS since sourcing env.sh.
. "$S/tools/memory.sh"
INC_RT="-I$RT/include -I$RT/src -I$RT/src/core -I$RT/src/snes -I$RT/src/support -I$RT/src/runner -I$RT/src/snes/accuracy/include"
INC_DS="-I$S/include -I$S/arm9 -I$BLOCKSDS/libs/libnds/include"
ARCH="-mthumb -mcpu=arm946e-s+nofp"
C="-std=gnu23 -Wall -Wno-unused-parameter -ffunction-sections -fdata-sections"
case " ${SNESDS_RUNTIME_DEFS:-} " in
    *" -DSNESDS_STOCK_RAM=$SNESDS_STOCK_RAM "*) ;;
    *" -DSNESDS_STOCK_RAM="*)
        echo "SNESDS_STOCK_RAM changed after runtime configuration. Rebuild the core with the selected layout." >&2
        exit 2 ;;
    *) C="$C -DSNESDS_STOCK_RAM=$SNESDS_STOCK_RAM" ;;
esac
if [ "$SNESDS_STOCK_RAM" = 1 ]; then
    SP="-specs=$S/arm9/ds_arm9_4mb.specs"
else
    SP="-specs=$S/arm9/ds_arm9_32mb.specs"
fi
case "${SNESDS_ROM_SHADOW:-0}:${SNESDS_ROM_PAGING:-0}" in
    0:0) ;;
    1:0) C="$C -DSNESDS_ROM_SHADOW=1 -DSNESRECOMP_ROM_SHADOW=1" ;;
    0:1) C="$C -DSNESDS_ROM_PAGING=1 -DSNESRECOMP_ROM_PAGING=1" ;;
    *) echo "Select resident, shadow, or paged ROM mode" >&2; exit 2 ;;
esac
rm -rf build/game && mkdir -p build/game/snesds build/game/port
for c in $S/arm9/*.c; do
  # Per-frame hot paths run as ARM -O2 like the core; the rest stays Thumb -Os for size.
  case "$c" in
    */video_hw.c) OPT="-marm -O2" ;;
    */packed_records.c) OPT=${SNESDS_PACKED_RECORD_OPTS:--Os} ;;
    *) OPT="-Os" ;;
  esac
  arm-none-eabi-gcc $ARCH $SP $OPT $C $INC_RT $INC_DS $SNESDS_RUNTIME_DEFS $SNESDS_CFLAGS \
    -c "$c" -o "build/game/snesds/$(basename "$c" .c).o"
done
arm-none-eabi-gcc -mcpu=arm946e-s+nofp -c $S/arm9/coroutine.S -o build/game/snesds/coroutine.o
for c in $SNESDS_PORT_DIR/*.c; do
  case "$c" in
    */packed_ir.c) OPT=${SNESDS_PACKED_RECORD_OPTS:--Os} ;;
    *) OPT="-Os" ;;
  esac
  arm-none-eabi-gcc $ARCH $SP $OPT $C $SNESDS_PORT_INC $INC_RT $INC_DS $SNESDS_RUNTIME_DEFS $SNESDS_PORT_DEFS \
    $SNESDS_CFLAGS -c "$c" -o "build/game/port/$(basename "$c" .c).o"
done
UNRES=""
[ "$1" = "--allow-unresolved" ] && UNRES="-Wl,--warn-unresolved-symbols"
set +e
# Hot core functions go to ITCM: copies of their objects, linked ahead of the archive.
ITCM_OBJS=""
if [ -n "$SNESDS_ITCM_LIST" ] && [ -z "$SNESDS_NO_ITCM" ]; then
  ITCM_OBJS=$(sh "$S/tools/snesds" itcm-objects "$SNESDS_ITCM_LIST" "$SNESDS_CORE_LIB" build/game/itcm) || exit 1
fi
arm-none-eabi-gcc $ARCH $SP build/game/snesds/*.o build/game/port/*.o $ITCM_OBJS -L$BLOCKSDS/libs/libnds/lib \
  -Wl,--start-group "$SNESDS_CORE_LIB" -lnds9 -lstdc++ -lsupc++ -lc -Wl,--end-group \
  -Wl,--gc-sections -Wl,--wrap=exit,--wrap=abort $SNESDS_LDFLAGS $UNRES -Wl,-Map,build/game/game.map -o build/game/game.elf > build/game/link.log 2>&1
rc=$?
grep -oE "undefined reference to \`[^']+'" build/game/link.log | sed "s/undefined reference to \`//;s/'$//" | sort -u > build/game/unresolved.txt
echo "link rc=$rc, unresolved symbols: $(wc -l < build/game/unresolved.txt)"
[ -f build/game/game.elf ] && arm-none-eabi-size build/game/game.elf
exit $rc
