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
#   SNESDS_FIT_REPORT optional: --program-report from this build, outside build/game.
#                     Plan ITCM from a trial link using SNESDS_ITCM_LIST as the seed.
#   SNESDS_FIT_PROFILES optional, with SNESDS_FIT_REPORT: choose ITCM from execution profiles.
#                     Training pairs MAP[,ELF]=DIR[,DIR...] separated by spaces, all outside
#                     build/game (snesds fit --train, TOOLS.md).
#   SNESDS_ITCM_TRAIN optional: list from snesds itcm-train. Links a training image with
#                     exactly this list, whatever the three settings above say.
#   SNESDS_ROM_FILE   optional: the game's ROM, for the boot heap check (TOOLS.md "The ROM of a
#                     cartridge"). Only code of an older compiler needs it. Nothing is linked from it.
# SNESDS_ARM9_PROVISIONAL=1 is for sizing and relocation passes only. It defines
# __snesds_provisional_link in the ELF, and packaging refuses every copy of it.
# Before packaging, run a normal build or pass the final check with
# fit --final-map MAP --elf ELF --require-boot-heap --accept-final. That also
# checks the slots of code pages, which the program names with SNESDS_CODE_CACHE.
# fit_arm9.sh uses --fit-packed-plan and --fit-packed-check=N to stop
# before publication only when it needs to regenerate the core.
# SNESDS_LAYOUT_REFERENCE optional: map of an earlier final link. Relink so that
#                     unchanged sections keep its cache positions (snesds hold-layout).
# Test options: SNESDS_CFLAGS (both halves), SNESDS_LDFLAGS, SNESDS_NO_ITCM=1,
# SNESDS_ROM_SHADOW=1 or SNESDS_ROM_PAGING=1 (build the core with the same option).
# snes-ds is compiled with only the runtime, snesds/ and libnds on its include path, so a game
# header there fails the build.
set -e
usage() {
  echo "Usage: build_arm9.sh [--allow-unresolved | --fit-packed-plan | --fit-packed-check=N (1..253)]" >&2
  exit 2
}
# A plan is either a zero-byte decline or one canonical decimal number.
packed_count() {
  awk 'NR != 1 || !/^[1-9][0-9]?[0-9]?$/ || $0+0 > 253 { exit 1 }
       { print }
       END { if (!NR) exit 1 }'
}
UNRES=""
# Scope this to one invocation. Older drivers simply ignore it.
provisional=${SNESDS_ARM9_PROVISIONAL:-0}
case "$provisional" in
  0|1) ;;
  *) echo "SNESDS_ARM9_PROVISIONAL must be 0 or 1" >&2; exit 2 ;;
esac
packed_plan=""
packed_check=""
if [ "$#" -ne 0 ]; then
  [ "$#" -eq 1 ] || usage
  case "$1" in
    --allow-unresolved) UNRES="-Wl,--warn-unresolved-symbols" ;;
    --fit-packed-plan) packed_plan=build/game/packed-count ;;
    --fit-packed-check=*)
      packed_plan=build/game/packed-count
      packed_check=$(printf '%s\n' "${1#*=}" | packed_count) || usage ;;
    *) usage ;;
  esac
fi
if [ -n "$packed_plan" ] && [ "$provisional" = 1 ]; then
  echo "Automatic packed placement must finish with a checked link" >&2
  exit 2
fi
if [ -n "$packed_plan" ] && [ -z "${SNESDS_FIT_REPORT:-}" ]; then
  echo "Packed placement requires SNESDS_FIT_REPORT" >&2
  exit 2
fi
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
# This script recreates build/game before anything reads its inputs. Compare
# the folders themselves (-ef), because a path can be written in many ways.
in_output() {
  at=$1
  while ! [ "$at" -ef build/game ]; do
    case "$at" in /|//|.) return 1 ;; esac
    at=$(dirname -- "$at")
  done
}
# Neither the path nor any file or folder it links to may go through the
# output. readlink -f is not everywhere. What does not exist is left to its
# reader, and so are links in a circle.
outside_output() {
  if [ ! -d build/game ]; then return 0; fi
  real=$2 links=0
  while :; do
    if [ -d "$real" ]; then dir=$real; else dir=$(dirname -- "$real"); fi
    # cd -P reads .. after a link like everything else does.
    dir=$(CDPATH= cd -P -- "$dir" 2>/dev/null && pwd -P) || dir=/
    if in_output "$real" || in_output "$dir"; then
      echo "$1 must be outside build/game: $2" >&2
      exit 2
    fi
    links=$((links + 1))
    if [ ! -L "$real" ] || [ "$links" -gt 40 ]; then return 0; fi
    to=$(readlink "$real")
    case "$to" in
      /*) real=$to ;;
      *) real=$(dirname -- "$real")/$to ;;
    esac
  done
}
outside_output SNESDS_ROOT "$S"
outside_output SNESDS_RUNTIME "$RT"
outside_output SNESDS_PORT_DIR "$SNESDS_PORT_DIR"
outside_output SNESDS_CORE_LIB "$SNESDS_CORE_LIB"
if [ -n "${SNESDS_ROM_FILE:-}" ]; then
  outside_output SNESDS_ROM_FILE "$SNESDS_ROM_FILE"
fi
if [ -n "${SNESDS_LAYOUT_REFERENCE:-}" ]; then
  outside_output SNESDS_LAYOUT_REFERENCE "$SNESDS_LAYOUT_REFERENCE"
fi
if [ -n "${SNESDS_ITCM_TRAIN:-}" ]; then
  if [ -n "$packed_plan" ] || [ -n "$SNESDS_NO_ITCM" ]; then
    echo "SNESDS_ITCM_TRAIN needs a plain link with ITCM placement enabled" >&2
    exit 2
  fi
  case "$SNESDS_ITCM_TRAIN" in *,*) echo "SNESDS_ITCM_TRAIN must be one list" >&2; exit 2 ;; esac
  if [ ! -f "$SNESDS_ITCM_TRAIN" ]; then
    echo "Missing training list: $SNESDS_ITCM_TRAIN" >&2
    exit 2
  fi
  outside_output SNESDS_ITCM_TRAIN "$SNESDS_ITCM_TRAIN"
  SNESDS_ITCM_LIST=$SNESDS_ITCM_TRAIN SNESDS_FIT_REPORT="" SNESDS_FIT_PROFILES=""
fi
if [ -n "${SNESDS_FIT_PROFILES:-}" ]; then
  if [ -z "${SNESDS_FIT_REPORT:-}" ]; then
    echo "SNESDS_FIT_PROFILES requires SNESDS_FIT_REPORT" >&2
    exit 2
  fi
  if [ -n "$packed_check" ]; then
    echo "Execution profiles cannot check a regenerated packed split" >&2
    exit 2
  fi
  for path in $(printf '%s' "$SNESDS_FIT_PROFILES" | tr ',=' '  '); do
    if [ ! -e "$path" ]; then
      echo "Missing training input: $path" >&2
      exit 2
    fi
    outside_output SNESDS_FIT_PROFILES "$path"
    if [ -d "$path" ]; then
      for name in profile.csv sites.csv edges.csv data.csv elf.sha256; do
        outside_output SNESDS_FIT_PROFILES "$path/$name"
      done
    fi
  done
fi
if [ -n "${SNESDS_FIT_REPORT:-}" ]; then
  if [ -z "$SNESDS_ITCM_LIST" ] || [ -n "$SNESDS_NO_ITCM" ]; then
    echo "SNESDS_FIT_REPORT requires SNESDS_ITCM_LIST and enabled ITCM placement" >&2
    exit 2
  fi
  case "/$SNESDS_FIT_REPORT" in
    */build/game/*) echo "SNESDS_FIT_REPORT must be outside build/game" >&2; exit 2 ;;
  esac
  if [ ! -f "$SNESDS_FIT_REPORT" ]; then
    echo "Missing --program-report file: $SNESDS_FIT_REPORT" >&2
    exit 2
  fi
  outside_output SNESDS_FIT_REPORT "$SNESDS_FIT_REPORT"
  if [ -n "$packed_check" ]; then
    outside_output SNESDS_FIT_REPORT "$SNESDS_FIT_REPORT.fit.json"
  fi
fi
if [ -n "${SNESDS_ITCM_LIST:-}" ] && [ -z "$SNESDS_NO_ITCM" ]; then
  rest=$SNESDS_ITCM_LIST,
  while [ -n "$rest" ]; do
    outside_output SNESDS_ITCM_LIST "${rest%%,*}"
    rest=${rest#*,}
  done
fi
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
# Copy the selected core objects ahead of the archive. Both links use the
# same compiled sources, archive and flags, apart from the trial-only options.
# The planning link below only measures, whatever the build is for.
PROV_LINK=-Wl,--defsym=__snesds_provisional_link=1
link_arm9() {
  image=$1
  shift
  arm-none-eabi-gcc $ARCH $SP build/game/snesds/*.o build/game/port/*.o $ITCM_OBJS -L$BLOCKSDS/libs/libnds/lib \
    -Wl,--start-group "$SNESDS_CORE_LIB" -lnds9 -lstdc++ -lsupc++ -lc -Wl,--end-group \
    -Wl,--gc-sections -Wl,--wrap=exit,--wrap=abort $SNESDS_LDFLAGS $UNRES $PROV_LINK "$@" -Wl,-Map,"$image.map" -o "$image.elf"
}
ITCM_OBJS=""
if [ -n "$SNESDS_ITCM_LIST" ] && [ -z "$SNESDS_NO_ITCM" ]; then
  lists=$SNESDS_ITCM_LIST
  # The stock compact pair leaves room for promoted calls. Custom lists
  # already budget for their own hot code and can opt in explicitly.
  if [ "$lists" = "$S/itcm_runtime.txt,$S/itcm_compact.txt" ]; then
    lists="$lists,$S/itcm_promoted.txt"
  elif [ -n "${SNESDS_FIT_PROFILES:-}" ]; then
    # With profiles, fit moves out what does not pay in any list.
    case ",$lists," in
      *"/itcm_promoted.txt,"*) ;;
      *) lists="$lists,$S/itcm_promoted.txt" ;;
    esac
  fi
  if [ -n "${SNESDS_FIT_REPORT:-}" ]; then
    trial=build/game/.fit
    mkdir "$trial"
    trap 'rm -rf build/game/.fit' EXIT
    ITCM_OBJS=$(sh "$S/tools/snesds" itcm-objects "$lists" "$SNESDS_CORE_LIB" "$trial/itcm")
    # An overflowing seed is useful input. Only keep the final, checked ELF.
    link_arm9 "$trial/game" -Wl,--emit-relocs,--noinhibit-exec >build/game/fit-link.log 2>&1 || {
      tail -n 16 build/game/fit-link.log >&2
      exit 1
    }
    set --
    if [ -n "${SNESDS_FIT_PROFILES:-}" ]; then
      set -- --itcm-lib "$SNESDS_CORE_LIB" --itcm-marks "$S/itcm_speed.txt"
      for pair in $SNESDS_FIT_PROFILES; do set -- "$@" --train "$pair"; done
    fi
    if [ -n "${SNESDS_ROM_FILE:-}" ]; then set -- "$@" --rom "$SNESDS_ROM_FILE"; fi
    if [ -n "$packed_plan" ]; then
      set -- "$@" --packed-plan "$packed_plan"
      if [ -n "$packed_check" ]; then
        set -- "$@" --packed-check "$packed_check" --packed-retry "$packed_plan.retry" \
          --packed-reference "$SNESDS_FIT_REPORT.fit.json"
      fi
    fi
    sh "$S/tools/snesds" fit --report "$SNESDS_FIT_REPORT" --lib "$trial/game.elf" \
      --map "$trial/game.map" --elf "$trial/game.elf" --output "$trial/pages.json" \
      --itcm-lists "$lists" --itcm-output build/game/itcm.txt "$@" >build/game/fit.json
    if [ -n "$packed_plan" ]; then
      if [ ! -f "$packed_plan" ]; then
        echo "fit did not write $packed_plan" >&2
        exit 2
      fi
      if [ -s "$packed_plan" ]; then
        chosen=$(packed_count < "$packed_plan") || {
          echo "Invalid packed handler count in $packed_plan" >&2
          exit 2
        }
        if [ -z "$packed_check" ]; then exit 0; fi
        if [ "$chosen" != "$packed_check" ]; then
          echo "fit checked $packed_check packed handlers but returned $chosen" >&2
          exit 2
        fi
      elif [ -n "$packed_check" ]; then
        exit 0
      fi
    fi
    lists=build/game/itcm.txt
  fi
  ITCM_OBJS=$(sh "$S/tools/snesds" itcm-objects "$lists" "$SNESDS_CORE_LIB" build/game/itcm)
fi
if [ "$provisional" = 0 ]; then PROV_LINK=""; fi
rc=0
link_arm9 build/game/game >build/game/link.log 2>&1 || rc=$?
if [ "$rc" -eq 0 ] && [ -n "${SNESDS_LAYOUT_REFERENCE:-}" ]; then
  # Opt-in, for measurements: relink with the sections this link shares
  # with the reference map at their reference cache positions.
  sh "$S/tools/snesds" hold-layout --reference "$SNESDS_LAYOUT_REFERENCE" --map build/game/game.map \
    --output build/game/hold.ld >build/game/hold.json
  mv build/game/game.map build/game/game.plain.map
  link_arm9 build/game/game -Wl,--section-ordering-file=build/game/hold.ld >>build/game/link.log 2>&1 || rc=$?
fi
grep -oE "undefined reference to \`[^']+'" build/game/link.log | sed "s/undefined reference to \`//;s/'$//" | sort -u > build/game/unresolved.txt
echo "link rc=$rc, unresolved symbols: $(wc -l < build/game/unresolved.txt)"
[ -f build/game/game.elf ] && arm-none-eabi-size build/game/game.elf
# What the runtime occupies, by unit, and whether the units that this platform
# rarely enters were compiled for size (tools/cold_runtime.mk). It is only a
# report, so it cannot fail a build.
if [ "$rc" -eq 0 ]; then
  if sh "$S/tools/snesds" runtime-units --map build/game/game.map --elf build/game/game.elf \
    --sources "$S/runtime-sources.txt,$S/runtime-dsp1-sources.txt,$S/runtime-superfx-sources.txt,$S/runtime-wait-sources.txt" \
    --cold "$S/runtime-cold-sources.txt" >build/game/runtime-units.txt; then
    tail -n 1 build/game/runtime-units.txt
  else
    echo "No runtime unit report" >&2
  fi
fi
# Validate the actual final ELF, including a held layout or a fallback
# after fit rejected a split. Expanded builds have a separate fixed heap.
if [ "$rc" -eq 0 ] && [ -z "$UNRES" ] && [ "$provisional" = 0 ] &&
   { [ "$SNESDS_STOCK_RAM" = 1 ] || [ -n "$packed_plan" ]; }; then
  set -- --final-map build/game/game.map --elf build/game/game.elf
  if [ "$SNESDS_STOCK_RAM" = 1 ]; then set -- "$@" --require-boot-heap; fi
  if [ -n "${SNESDS_ROM_FILE:-}" ]; then set -- "$@" --rom "$SNESDS_ROM_FILE"; fi
  if [ -f "${SNESDS_FIT_REPORT:-}" ]; then set -- "$@" --report "$SNESDS_FIT_REPORT"; fi
  if [ -n "${SNESDS_FIT_PROFILES:-}" ]; then set -- "$@" --itcm-plan build/game/fit.json; fi
  sh "$S/tools/snesds" fit "$@" >build/game/fit-final.json
  if [ -n "$packed_plan" ]; then cat build/game/fit-final.json; fi
fi
exit $rc
