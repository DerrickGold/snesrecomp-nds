# Source this in the port and pass a function or command that regenerates
# and compiles the core, forwarding its arguments to the CPU generator.
# The callback must refresh SNESDS_FIT_REPORT on every generation.
snesds_fit_arm9() (
    set -e
    if [ "$#" -ne 1 ]; then
        echo "Usage: snesds_fit_arm9 BUILD_CORE" >&2
        exit 2
    fi
    case "$1" in
        ''|-*|*[!A-Za-z0-9_./+-]*) echo "Expected a single build command" >&2; exit 2 ;;
    esac
    : "${SNESDS_ROOT:?}"
    export SNESDS_ROOT
    # A training image is one plain generation and link. Execution profiles
    # describe that program, so fit then never asks for a split.
    if [ -n "${SNESDS_ITCM_TRAIN:-}" ]; then
        "$1"
        rc=$?
        [ "$rc" -eq 0 ] || exit "$rc"
        sh "$SNESDS_ROOT/tools/build_arm9.sh"
        exit $?
    fi
    if [ -n "${SNESDS_FIT_REPORT:-}" ]; then
        export SNESDS_FIT_REPORT
        case "$SNESDS_FIT_REPORT" in
            -*|*/|build/game/*|*/build/game/*)
                echo "Expected a report file outside build/game" >&2
                exit 2 ;;
        esac
        # Each link recreates build/game. Save only decisions that led to
        # a regeneration, and only for this invocation.
        rm -f "$SNESDS_FIT_REPORT.fit.json" "$SNESDS_FIT_REPORT.check.json" "$SNESDS_FIT_REPORT.retry.json" || exit $?
    fi

    # Check statuses explicitly as conditionals in callers can suppress
    # errexit. Keep the callback itself outside an AND/OR list so ordinary
    # set -e builds also stop on a failure inside a shell function.
    "$1"
    rc=$?
    [ "$rc" -eq 0 ] || exit "$rc"
    if [ -z "${SNESDS_FIT_REPORT:-}" ]; then
        sh "$SNESDS_ROOT/tools/build_arm9.sh"
        exit $?
    fi
    sh "$SNESDS_ROOT/tools/build_arm9.sh" --fit-packed-plan || exit $?
    if [ ! -s build/game/packed-count ]; then exit 0; fi
    count=$(cat build/game/packed-count) || exit $?
    set -- "$1" "$count"
    mv build/game/fit.json "$SNESDS_FIT_REPORT.fit.json" || exit $?
    rm -f build/game/packed-count || exit $?

    "$1" "--experimental-packed-fast-count=$2" --experimental-packed-secondary-calls
    rc=$?
    [ "$rc" -eq 0 ] || exit "$rc"
    sh "$SNESDS_ROOT/tools/build_arm9.sh" "--fit-packed-check=$2" || exit $?
    if [ -s build/game/packed-count ]; then exit 0; fi

    mv build/game/fit.json "$SNESDS_FIT_REPORT.check.json" || exit $?
    # Only a size miss suggests a smaller prefix: one handler fewer when the
    # miss is within one handler, otherwise a scaled count. Each new primary
    # must pass all the same checks on its own report, ELF and map. Every
    # suggestion is smaller than the last, so the loop ends.
    # $SNESDS_FIT_REPORT.retry.json keeps the last rejected retry.
    while [ -s build/game/packed-count.retry ]; do
        retry=$(awk -v limit="$2" 'NR != 1 || !/^[1-9][0-9]?[0-9]?$/ || $0+0 >= limit+0 { exit 1 }
            { print }
            END { if (!NR) exit 1 }' build/game/packed-count.retry) || {
            echo "Invalid smaller packed handler count" >&2
            exit 2
        }
        set -- "$1" "$retry"
        "$1" "--experimental-packed-fast-count=$2" --experimental-packed-secondary-calls
        rc=$?
        [ "$rc" -eq 0 ] || exit "$rc"
        sh "$SNESDS_ROOT/tools/build_arm9.sh" "--fit-packed-check=$2" || exit $?
        if [ -s build/game/packed-count ]; then exit 0; fi
        mv build/game/fit.json "$SNESDS_FIT_REPORT.retry.json" || exit $?
    done
    # No safe split. Return to the unsplit generator once.
    "$1"
    rc=$?
    [ "$rc" -eq 0 ] || exit "$rc"
    sh "$SNESDS_ROOT/tools/build_arm9.sh"
)
