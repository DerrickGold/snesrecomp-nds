# Sourced by env.sh and the standalone ARM9 link step. Only an explicit
# zero selects the expanded emulator layout.
export SNESDS_STOCK_RAM=${SNESDS_STOCK_RAM:-1}
case "$SNESDS_STOCK_RAM" in
    1|0) ;;
    *) echo "SNESDS_STOCK_RAM must be 1 (retail) or 0 (32 MiB emulator)" >&2; return 2 ;;
esac
