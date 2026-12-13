#!/bin/sh
# make_nds.sh [ROM.sfc [SAVE.srm [REPLAY.rec [POST.rec]]]]: run from the game's folder. Packs
# build/game/game.elf and the matching ARM7 into build/game/snesds.nds. The default
# is build/arm7-stock/arm7.elf. SNESDS_ARM7=default uses the BlocksDS ARM7.
# Optional inputs go into NitroFS as rom.sfc, save.srm, replay.rec and post.rec.
# The adapter decides when to use the second recording. Pass an empty string
# to skip an earlier input.
# ndstool lays the ARM7 right after the oversized ARM9 (0x0D...) and ignores -r7/-e7, so the
# header's ARM7 entry/RAM fields are patched back to the ELF's 0x02380000 and the CRC redone.
set -e
SNESDS_ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$SNESDS_ROOT/tools/env.sh"
rm -rf build/game/nitrofs && mkdir -p build/game/nitrofs
[ -n "$1" ] && cp "$1" build/game/nitrofs/rom.sfc
[ -n "$2" ] && cp "$2" build/game/nitrofs/save.srm
[ -n "$3" ] && cp "$3" build/game/nitrofs/replay.rec
[ -n "$4" ] && cp "$4" build/game/nitrofs/post.rec
# Packed compact-record data is named by the generated header.
if [ -n "${SNESDS_PACKED_IR_ASSET:-}" ]; then
    cp "$SNESDS_PACKED_IR_ASSET" build/game/nitrofs/
fi
# Native code pages go into one indexed archive, nitro:/pages.bin (tools/snesds pack-pages).
if [ -n "${SNESDS_CODE_PAGES_DIR:-}" ]; then
    sh "$SNESDS_ROOT/tools/snesds" pack-pages "$SNESDS_CODE_PAGES_DIR" build/game/nitrofs/pages.bin
fi
if [ "$SNESDS_STOCK_RAM" = 1 ]; then
    A7=${SNESDS_ARM7:-build/arm7-stock/arm7.elf}
else
    A7=${SNESDS_ARM7:-build/arm7/arm7.elf}
fi
[ "$A7" = default ] && A7="$BLOCKSDS/sys/default_arm7/arm7.elf"
sh "$SNESDS_ROOT/tools/pack_cartridge.sh" build/game/snesds.nds build/game/game.elf "$A7" build/game/nitrofs \
    > build/game/ndstool.log 2>&1
if [ "$SNESDS_STOCK_RAM" = 1 ]; then exit 0; fi
sh "$SNESDS_ROOT/tools/snesds" fix-arm7 build/game/snesds.nds
