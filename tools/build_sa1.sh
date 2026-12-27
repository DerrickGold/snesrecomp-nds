#!/bin/sh
# build_sa1.sh: the experimental SA-1 smoke cartridge (expanded 32 MiB layout, arm9/sa1).
# Run from the build folder of a port. Makes build/sa1/game.elf and build/sa1/snesds.nds.
#   SNESDS_RUNTIME  runtime/ of the compiler export
#   SA1_NATIVE      folder of lane.h, follow.h and guest.c of that export (internal/sa1/testdata/native)
#   SA1_PORT        the port's sources: the game descriptor, the input, the image
#   SA1_PORT_DEFS   defines for them
#   SA1_IMAGE       the image. An assembly file of the port includes it as SNESDS_SA1_IMAGE
#   SA1_TABLES      C file with the tables of the stepper for both processors
#   SA1_PROGRAMS    folder with main/ and sa1/, the generated C of the two programs, or empty
#   SA1_ITCM        optional: file with function sections to place in ITCM (see tools/sa1.mk)
#   SA1_SOUND       arm9 (local, silent) or arm7 (ordered live ports, paired firmware)
#   SA1_VIDEO       hw: the picture through the DS video hardware (video_hw.c). Default: software renderer
#   SA1_PLAY=1      hardware video with the emulator observing frames, writes layout.bin
#   SA1_WINDOW_ENTRIES, SA1_STACK  optional sizes: the scheduler's record of a window, a stack of a compiled program
#   SA1_STACK_SLOTS optional shared stack count for both programs (1 to 12, default 0 for dedicated stacks)
#   JOBS            parallel compilations (default 3)
set -eu
S=$(cd "$(dirname "$0")/.." && pwd)
export SNESDS_STOCK_RAM=0 SNESDS_ROOT="$S"
. "$S/tools/env.sh"
: "${SNESDS_RUNTIME:?}" "${SA1_NATIVE:?}" "${SA1_PORT:?}" "${SA1_TABLES:?}" "${SA1_IMAGE:?}"
export SA1_NATIVE SA1_PORT SA1_TABLES SA1_IMAGE SA1_PROGRAMS="${SA1_PROGRAMS:-}" SA1_PORT_DEFS="${SA1_PORT_DEFS:-}" SA1_ITCM="${SA1_ITCM:-}" SA1_SOUND="${SA1_SOUND:-arm9}" SA1_VIDEO="${SA1_VIDEO:-}" SA1_WINDOW_ENTRIES="${SA1_WINDOW_ENTRIES:-}" ${SA1_STACK:+SA1_STACK="$SA1_STACK"}
out=build/sa1/snesds.nds
rm -f "$out" "$out.part"
case "$SA1_SOUND" in
    arm9) ;;
    arm7) export SNESDS_CFLAGS="-DSNESDS_APU_ORDERED=1" ;;
    *) echo 'SA1_SOUND must be arm9 or arm7' >&2; exit 2 ;;
esac
# This target can change its image, clock tables, program or firmware in place.
# Rebuild every linked object to avoid keeping an earlier embedded image or ABI.
make -B -f "$S/tools/sa1.mk" -j"${JOBS:-3}" ${HOT:+HOT="$HOT"}
if [ "${SA1_PLAY:-0}" = 1 ]; then
    arm-none-eabi-objcopy -O binary --only-section=.rodata.sa1_layout \
        build/sa1/ds/sa1_console.o build/sa1/layout.bin
    test "$(wc -c < build/sa1/layout.bin)" -eq 32
fi
mkdir -p build/sa1/nitrofs && : > build/sa1/nitrofs/empty
arm7="$BLOCKSDS/sys/default_arm7/arm7.elf"
if [ "$SA1_SOUND" = arm7 ]; then
    sh "$S/tools/build_arm7.sh"
    arm7=build/arm7/arm7.elf
fi
"$BLOCKSDS/tools/ndstool/ndstool" -c "$out.part" -9 build/sa1/game.elf -7 "$arm7" \
    -d build/sa1/nitrofs -b "$BLOCKSDS/sys/icon.bmp" "${SNESDS_BANNER_TITLE:-SA-1 smoke;experimental}" >build/sa1/ndstool.log 2>&1 || {
    cat build/sa1/ndstool.log >&2; rm -f "$out.part"; exit 1; }
sh "$S/tools/snesds" fix-arm7 "$out.part"
arm-none-eabi-nm -n -S build/sa1/game.elf > build/sa1/game.nm
mv -f "$out.part" "$out"
