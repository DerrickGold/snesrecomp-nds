# Resolve the portable runtime for standalone probes. A game build supplies
# its own SNESDS_RUNTIME. Support sibling repos and platforms/nds/snesds.
if [ -z "${SNESDS_RUNTIME:-}" ]; then
    for candidate in "$SNESDS_ROOT/../snesrecomp-go/runtime" \
                     "$SNESDS_ROOT/../../../snesrecomp-go/runtime"; do
        if [ -f "$candidate/src/snes/spc.c" ]; then
            SNESDS_RUNTIME=$candidate
            break
        fi
    done
    unset candidate
fi
if [ -z "${SNESDS_RUNTIME:-}" ] || [ ! -f "$SNESDS_RUNTIME/src/snes/spc.c" ]; then
    echo "Set SNESDS_RUNTIME to the runtime/ directory of snesrecomp-go." >&2
    return 1
fi
SNESDS_RUNTIME=$(cd "$SNESDS_RUNTIME" && pwd -P)
export SNESDS_RUNTIME
