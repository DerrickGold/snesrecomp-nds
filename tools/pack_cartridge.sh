#!/bin/sh
# Package a DS cartridge from matched binaries and a prepared NitroFS tree.
# A program that the heap check refuses, and a provisional link that no final
# check has passed, make no cartridge. SNESDS_PACK_SIZING=1 packages them to be
# measured, as OUTPUT without .nds plus .sizing.nds. It never writes OUTPUT.
# NITROFS needs a file, whatever it is: without a NitroFS the program stops at boot.
# Code pages (pages.bin) have to be for the slots of the program (TOOLS.md "Slots
# of code pages").
# Without rom.sfc in NITROFS the program takes from the card the ROM that its
# code was made from, which the compiler wrote into it (TOOLS.md "The ROM of a
# cartridge"). The check compares these with that if they are set, and packages
# none of them:
#   SNESDS_ROM_FILE    the ROM
#   SNESDS_FIT_REPORT  the program report of the build
set -eu
if [ "$#" -ne 4 ]; then
    echo "usage: $0 output.nds arm9.elf arm7.elf nitrofs" >&2
    exit 2
fi
output=$1
arm9=$2
arm7=$3
nitrofs=$4
if [ ! -d "$nitrofs" ]; then echo "$0: no folder for the cartridge's files: '$nitrofs'" >&2; exit 2; fi
sizing=${SNESDS_PACK_SIZING:-0}
case "$sizing" in 0|1) ;; *) echo "SNESDS_PACK_SIZING must be 0 or 1" >&2; exit 2 ;; esac
title=${SNESDS_BANNER_TITLE:-}
if [ "$sizing" = 1 ]; then
    output=${output%.nds}.sizing.nds
    title="SIZING ONLY;not a release"
    set -- --sizing --nitrofs "$nitrofs"
else
    set -- --deliver --nitrofs "$nitrofs"
fi
# Whatever stops this, OUTPUT is never an older cartridge or a part of one.
rm -f "$output" "$output.part"
if [ -n "${SNESDS_ROM_FILE:-}" ]; then set -- "$@" --rom "$SNESDS_ROM_FILE"; fi
if [ -f "${SNESDS_FIT_REPORT:-}" ]; then set -- "$@" --report "$SNESDS_FIT_REPORT"; fi
sh "$(dirname "$0")/snesds" boot-heap --elf "$arm9" "$@" >&2
set --
if [ -n "$title" ]; then
    set -- -b "${SNESDS_BANNER_ICON:-$BLOCKSDS/sys/icon.bmp}" "$title"
fi
# ndstool leaves what it has written so far when it fails.
"$BLOCKSDS/tools/ndstool/ndstool" -c "$output.part" -9 "$arm9" -7 "$arm7" -d "$nitrofs" "$@" || { status=$?; rm -f "$output.part"; exit $status; }
mv -f "$output.part" "$output"
