#!/usr/bin/env bash
# Build (and optionally flash + capture) the on-target probe for one chip and arithmetic.
#   ./build.sh esp32s3 float [PORT]
# Builds in build/<target>-<arith>. With PORT, flashes and runs capture.py into ../results/.
set -euo pipefail
cd "$(dirname "$0")"
TARGET="$1"; ARITH="$2"; PORT="${3:-}"
B="build/${TARGET}-${ARITH}"
idf.py -B "$B" -DSDKCONFIG="$B/sdkconfig" -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.${ARITH}" \
    ${PROBE_PROFILE:+-DPROBE_PROFILE=$PROBE_PROFILE} ${PROBE_SECONDS:+-DPROBE_SECONDS=$PROBE_SECONDS} $([ -f "$B/sdkconfig" ] || echo set-target "$TARGET") build
if [ -n "$PORT" ]; then
    idf.py -B "$B" -p "$PORT" flash
    mkdir -p ../results
    python "$(pwd)/capture.py" "$PORT" "../results/${TARGET}-${ARITH}${PROBE_PROFILE:+-$PROBE_PROFILE}"
fi
