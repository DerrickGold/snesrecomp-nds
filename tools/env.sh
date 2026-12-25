# snes-ds toolchain environment: . snesds/tools/env.sh (or source a game's env that does).
# BlocksDS via Wonderful. Callers can supply their own installation paths.
export WONDERFUL_TOOLCHAIN=${WONDERFUL_TOOLCHAIN:-/opt/wonderful}
export BLOCKSDS=${BLOCKSDS:-$WONDERFUL_TOOLCHAIN/thirdparty/blocksds/core}
export BLOCKSDSEXT=${BLOCKSDSEXT:-$WONDERFUL_TOOLCHAIN/thirdparty/blocksds/external}
export PATH="$WONDERFUL_TOOLCHAIN/bin:$WONDERFUL_TOOLCHAIN/toolchain/gcc-arm-none-eabi/bin:$PATH"
# Optional expanded-memory emulator used by development scripts.
if [ -z "${MELONDS_BIGRAM:-}" ] && [ -x "$PWD/../melonDS-bigram/build-core/melonds-bigram" ]; then
    MELONDS_BIGRAM="$PWD/../melonDS-bigram/build-core/melonds-bigram"
fi
export MELONDS_BIGRAM=${MELONDS_BIGRAM:-melonds-bigram}
# Set by the game's env (or by snes-ds's own scripts) before sourcing this:
#   SNESDS_ROOT     the snesds/ folder
#   SNESDS_RUNTIME  the snesrecomp-go runtime the game builds against (its runtime/ folder;
#                   needed by the build scripts)
: "${SNESDS_ROOT:?set SNESDS_ROOT to the snesds/ folder}"
export SNESDS_ROOT SNESDS_RUNTIME
. "$SNESDS_ROOT/tools/memory.sh" || return $?
# A game opts in before sourcing this file. Both processors must use the same mode.
export SNESDS_SPC_BATCHING=${SNESDS_SPC_BATCHING:-off}
case "$SNESDS_SPC_BATCHING" in
    off) SNESDS_SPC_DEFS= ;;
    polls) SNESDS_SPC_DEFS="-DSNESRECOMP_REMOTE_APU_POLLS=1 -DSNESDS_BATCH_APU_POLLS=1" ;;
    packets) SNESDS_SPC_DEFS="-DSNESRECOMP_REMOTE_APU_POLLS=1 -DSNESDS_BATCH_APU_POLLS=1 -DSNESDS_CHUNK_APU_TRANSFERS=1" ;;
    upload|upload-polls) SNESDS_SPC_DEFS="-DSNESRECOMP_REMOTE_APU_POLLS=1 -DSNESRECOMP_APU_IPL_BYTES=1 -DSNESDS_CHUNK_APU_TRANSFERS=1"
        if [ "$SNESDS_SPC_BATCHING" = upload-polls ]; then
            SNESDS_SPC_DEFS="$SNESDS_SPC_DEFS -DSNESDS_BATCH_APU_POLLS=1"
        fi ;;
    *) echo "SNESDS_SPC_BATCHING must be off, polls, packets, upload, or upload-polls" >&2; return 2 ;;
esac
# A port that regenerates with the compiler pass `waits` sets this to 1: a
# wait of the main processor on a sound port then goes to the ARM7 as one
# message for every 32 reads that the loop would make. Needs live ports, and
# is independent of the batching mode above.
export SNESDS_APU_WAITS=${SNESDS_APU_WAITS:-0}
# With the waits the runtime may also let the program run ahead of the sound
# processor from one wait to the next (an exchange) and hand the kept writes
# and waits over together. SNESDS_APU_EXCHANGE=0 leaves that out, for a
# comparison. Without the waits nothing of either is compiled.
export SNESDS_APU_EXCHANGE=${SNESDS_APU_EXCHANGE:-1}
case "$SNESDS_APU_WAITS:$SNESDS_APU_EXCHANGE" in
    0:[01]) ;;
    1:0) SNESDS_SPC_DEFS="$SNESDS_SPC_DEFS -DSNESDS_APU_WAITS=1" ;;
    1:1) SNESDS_SPC_DEFS="$SNESDS_SPC_DEFS -DSNESDS_APU_WAITS=1 -DSNESRECOMP_WAIT_EXCHANGE=1" ;;
    *) echo "SNESDS_APU_WAITS and SNESDS_APU_EXCHANGE must be 0 or 1" >&2; return 2 ;;
esac
# A port whose descriptor sets spc_live_ports or spc_port_write never runs the
# SPC700 on the ARM9. With arm7 the runtime leaves that processor and the S-DSP
# out. The default keeps them for reference builds with -DSNESDS_SPC_HLE=0.
export SNESDS_SOUND_CPU=${SNESDS_SOUND_CPU:-any}
case "$SNESDS_SOUND_CPU" in
    any) ;;
    arm7) SNESDS_SPC_DEFS="$SNESDS_SPC_DEFS -DSNESRECOMP_LOCAL_APU=0" ;;
    *) echo "SNESDS_SOUND_CPU must be any or arm7" >&2; return 2 ;;
esac

# Compile both the game core and the adapter with the same runtime settings.
export SNESDS_RUNTIME_DEFS="-DSNESDS_STOCK_RAM=$SNESDS_STOCK_RAM -DSNESRECOMP_TRACE=0 -DSNESRECOMP_REVERSE_DEBUG=0 -DSYSTEM_VOLUME_MIXER_AVAILABLE=0 -include snesds_runtime_config.h -DSNESRECOMP_PLATFORM_HOOKS=1 $SNESDS_SPC_DEFS"
