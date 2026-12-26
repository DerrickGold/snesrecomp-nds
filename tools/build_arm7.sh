#!/bin/sh
# Build the retail ARM7 program in build/arm7-stock (build/arm7 for SNESDS_STOCK_RAM=0).
# Run from the game's folder with SNESDS_RUNTIME set (snesds/tools/env.sh).
# Extra defines via SNESDS_ARM7_CFLAGS (test builds: -DSNESDS_ARM7_BENCH, -DSNESDS_ARM7_DSPLOG).
# The SPC700 hot loop is ARM. It shares ARM7 local memory with 64 KB of ARAM,
# the DSP and the live wait loop. Cold code and libraries run from main RAM.
set -e
S=$(cd "$(dirname "$0")/.." && pwd)  # snesds/
SNESDS_ROOT=$S; . "$S/tools/env.sh" >/dev/null
: "${SNESDS_RUNTIME:?set SNESDS_RUNTIME to the snesrecomp-go runtime/ folder}"
O=build/arm7
if [ "$SNESDS_STOCK_RAM" = 1 ]; then O=build/arm7-stock; fi
SNESDS_ARM7_CFLAGS="${SNESDS_ARM7_CFLAGS:-} -DSNESDS_STOCK_RAM=$SNESDS_STOCK_RAM"
STOCK_LINK="-Wl,--defsym=snesds_stock_ram=$SNESDS_STOCK_RAM"
# The ARM9 trace reads the DSP starvation counter written by ARM7. Forward
# only the shared switch, leaving sampler and ARM9-specific options alone.
case " ${SNESDS_CFLAGS:-} " in
    *" -DSNESDS_HW_TRACE=1 "*|*" -DSNESDS_HW_TRACE "*)
        SNESDS_ARM7_CFLAGS="${SNESDS_ARM7_CFLAGS:-} -DSNESDS_HW_TRACE=1" ;;
esac
case " ${SNESDS_CFLAGS:-} " in
    *" -DSNESDS_DSP_MIX_GUARD=1 "*|*" -DSNESDS_DSP_MIX_GUARD "*)
        SNESDS_ARM7_CFLAGS="$SNESDS_ARM7_CFLAGS -DSNESDS_DSP_MIX_GUARD=1" ;;
esac
# The diagnostic renderer maps bank D to LCDC. Both processors must
# agree that only bank C is available for decoded samples.
case " ${SNESDS_CFLAGS:-} " in
    *" -DSNESDS_M7_CAPTURE=1 "*|*" -DSNESDS_M7_CAPTURE "*)
        SNESDS_ARM7_CFLAGS="$SNESDS_ARM7_CFLAGS -DSNESDS_M7_CAPTURE=1" ;;
esac
# So does a 3D texture bank: the ARM9 keeps bank D as texture slot 0.
case " ${SNESDS_CFLAGS:-} " in
    *" -DSNESDS_3D_TEXTURES=1 "*|*" -DSNESDS_3D_TEXTURES "*)
        SNESDS_ARM7_CFLAGS="$SNESDS_ARM7_CFLAGS -DSNESDS_3D_TEXTURES=1" ;;
esac
# Sample cache counters in the shared header: both sides need the same layout.
case " ${SNESDS_CFLAGS:-} " in
    *" -DSNESDS_ARM7_PCM_STATS=1 "*|*" -DSNESDS_ARM7_PCM_STATS "*)
        SNESDS_ARM7_CFLAGS="$SNESDS_ARM7_CFLAGS -DSNESDS_ARM7_PCM_STATS=1" ;;
esac
# Both sides must agree on echo numbers and receipt tickets. Frame
# windows and port filters are applied only by the ARM9 producer.
for flag in ${SNESDS_CFLAGS:-}; do
    case $flag in
      -DSNESDS_APU_ORDERED|-DSNESDS_APU_ORDERED=*|\
      -DSNESDS_ARM7_PCM_BANK_D|-DSNESDS_ARM7_PCM_BANK_D=*|-DSNESDS_EARLY_ECHO_MASK=*|-DSNESDS_APU_RECEIPTS|-DSNESDS_APU_RECEIPTS=*)
        SNESDS_ARM7_CFLAGS="$SNESDS_ARM7_CFLAGS $flag" ;;
    esac
done
mkdir -p $O
sdk_lib=$BLOCKSDS/libs/libnds/lib
lib=$sdk_lib
# Keep the hot loop small enough to leave space for the user stack.
# Only spc7.c gets this option. An explicit SPC7_OPT, even empty, wins.
SPC7_OPT=${SPC7_OPT--fno-guess-branch-probability}
case "${SNESDS_ARM7_LOCAL_IRQ:-0}" in
  0) ;;
  1)
    # Keep the SDK dispatcher, thread notification and rescheduling path
    # local. Use a private archive, leaving the installed SDK intact.
    lib=$O/local-irq
    mkdir -p "$lib"
    arm-none-eabi-objcopy \
      --rename-section .text.IntrMain=.iwram_poll \
      --rename-section .text.cothread_send_irq=.iwram_poll \
      --rename-section .text.cothread_list_active_add_ctx=.iwram_poll \
      --rename-section .text.cothread_set_active_thread=.iwram_poll \
      --rename-section .text.cothread_list_active_get_and_remove_first_ctx=.iwram_poll \
      "$sdk_lib/libnds7.a" "$lib/libnds7.a"
    SNESDS_ARM7_CFLAGS="$SNESDS_ARM7_CFLAGS -DSNESDS_ARM7_LOCAL_IRQ=1"
    ;;
  *) echo "SNESDS_ARM7_LOCAL_IRQ must be 0 or 1" >&2; exit 2 ;;
esac
SNES=$SNESDS_RUNTIME/src/snes
F="-mcpu=arm7tdmi -O2 -std=gnu11 -ffunction-sections -fdata-sections -Wall -Wno-unused-function
   -specs=$BLOCKSDS/sys/crts/ds_arm7.specs -D__NDS__ -D__BLOCKSDS__ -DARM7 $SNESDS_SPC_DEFS $SNESDS_ARM7_CFLAGS
   -I$BLOCKSDS/libs/libnds/include -I$S/include -I$S/arm7 -I$SNES -I$SNESDS_RUNTIME/include"
# The game entry lives in main RAM. The timing probe also needs local code.
entry=${SNESDS_ARM7_ENTRY:-$S/arm7/main.c}
entry_obj="$O/main.o"
if [ -n "${SNESDS_ARM7_ENTRY:-}" ]; then entry_obj="$O/probe.o"; fi
arm-none-eabi-gcc $F -mthumb -c "$entry" -o "$entry_obj"
arm-none-eabi-gcc $F -mthumb -c $S/arm7/dsp7.c -o $O/dsp7.o
arm-none-eabi-gcc $F -marm $SPC7_OPT -c $S/arm7/spc7.c -o $O/spc7.o
# The specs file links with $BLOCKSDS/sys/crts/ds_arm7.ld: point it at our copy ($S/arm7/arm7.ld).
mkdir -p $O/sdk/sys/crts
cp $S/arm7/arm7.ld $O/sdk/sys/crts/ds_arm7.ld
ln -sf $BLOCKSDS/sys/crts/ds_arm7_crt0.o $O/sdk/sys/crts/ds_arm7_crt0.o
BLOCKSDS=$PWD/$O/sdk arm-none-eabi-gcc $F -mthumb -o $O/arm7.elf "$entry_obj" $O/dsp7.o $O/spc7.o \
  ${SNESDS_ARM7_EXTRA_OBJECTS:-} -L"$lib" $STOCK_LINK -Wl,--gc-sections -Wl,-Map,$O/arm7.map -Wl,--start-group -lnds7 -lc -Wl,--end-group
case " $SNESDS_ARM7_CFLAGS " in
    *" -DSNESDS_ARM7_LOCAL_BRR=1 "*|*" -DSNESDS_ARM7_LOCAL_BRR "*)
        arm-none-eabi-nm "$O/arm7.elf" | awk '
            $1~/^03(7f[89a-f]|80)/ && $3=="DecodeBrr" { placed=1 }
            END { exit !placed }' || {
            echo "BRR sample decoding must fit in ARM7 local memory." >&2
            exit 1
        }
        ;;
esac
if [ "${SNESDS_ARM7_LOCAL_IRQ:-0}" = 1 ]; then
    arm-none-eabi-nm "$O/arm7.elf" | awk '
        $1~/^03(7f[89a-f]|80)/ { localcode[$3]=1 }
        END { exit !(localcode["IntrMain"] && localcode["cothread_send_irq"] &&
                     localcode["cothread_list_active_add_ctx"] && localcode["cothread_set_active_thread"] &&
                     localcode["cothread_list_active_get_and_remove_first_ctx"] &&
                     localcode["Dsp7_Tick"] && localcode["Volume"] && localcode["Apply"] &&
                     localcode["StopVoice"] && localcode["fifo_thread_stack"]) }' || {
        echo "Unexpected ARM7 IRQ placement. Check the SDK archive and arm7.map." >&2
        exit 1
    }
fi
# An idle loop in main RAM can starve ARM9 even when the queue is empty.
if [ -z "${SNESDS_ARM7_ENTRY:-}" ]; then
    arm-none-eabi-nm "$O/arm7.elf" | awk '
        $3=="WaitForAudio" && $1~/^03(7f[89a-f]|80)/ { localcode=1 }
        END { exit !localcode }' || {
        echo "ARM7 live audio wait must run from local memory" >&2
        exit 1
    }
fi
arm-none-eabi-size $O/arm7.elf
