#!/usr/bin/env bash
# Build the on-target conformance firmware with idf.py, run it under native
# qemu-system-xtensa, and check the decoded PCM against the RFC references with a
# host build of opus_compare. Fully native on the host, no Docker.
#
# This validates the decoder + Xtensa LX7 assembly built with xtensa-gcc, which
# the host suite (host gcc/clang) cannot. CI runs the same firmware the same way
# in the espressif/idf image (the cross-qemu job in .github/workflows/ci.yml).
#
# Usage:
#   tests/qemu/run-qemu.sh [--variant float|fixed] [--no-build] [--timeout SECONDS]
#
# --variant picks the decode path: float (the ESP32-S3 default) or fixed, which
# layers sdkconfig.fixed.defaults. The fixed variant exercises fixed_lx7.h and the
# FIXED_POINT path of pitch_lx7.h, which the float build never compiles. Run it
# for both to cover both decode paths. Each variant builds in build/<variant>
# with its own sdkconfig; later runs build incrementally. To pick up a change to
# the sdkconfig.defaults files, delete that build directory.
#
# --no-build runs the firmware already in build/<variant>; CI builds it first,
# with the same idf.py command, so its ccache steps can sit between the two.
#
# Requirements:
#   - An ESP-IDF environment (idf.py on PATH: . "$IDF_PATH/export.sh"). ESP-IDF
#     names a component after its directory, so the checkout must be named
#     micro-opus.
#   - Espressif's qemu-system-xtensa; see run-image.sh for how it is located.
#   - A C compiler (cc) for the host opus_compare build.
#   - The RFC vectors fetched into tests/vectors/ (tests/fetch_vectors.sh).
set -euo pipefail

PROJ="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$PROJ/../.." && pwd)"
VARIANT="float"
BUILD=1
# The decode streams ~95 MB of raw PCM over the emulated UART; give it room.
TIMEOUT=900

while [ "${1:-}" != "" ]; do
    case "$1" in
        --variant)
            shift; [ "$#" -ge 1 ] || { echo "--variant requires a value" >&2; exit 2; }
            VARIANT="$1" ;;
        --no-build) BUILD=0 ;;
        --timeout)
            shift; [ "$#" -ge 1 ] || { echo "--timeout requires a value" >&2; exit 2; }
            TIMEOUT="$1" ;;
        *) echo "unknown arg: $1" >&2; exit 2 ;;
    esac
    shift
done

case "$VARIANT" in
    float) DEFAULTS="sdkconfig.defaults" ;;
    fixed) DEFAULTS="sdkconfig.defaults;sdkconfig.fixed.defaults" ;;
    *) echo "unknown variant: $VARIANT (expected float or fixed)" >&2; exit 2 ;;
esac

# Per-variant build and work dirs, so the float and fixed builds sit side by side
# and don't clobber each other's logs. The work dir stays outside the idf.py build
# dir: set-target runs fullclean, which refuses a non-empty directory that holds
# no CMakeCache.txt, so a --no-build run on a fresh checkout would otherwise
# leave a directory that every later build fails on.
BUILD_DIR="$PROJ/build/$VARIANT"
WORK="$PROJ/build/qemu-work/$VARIANT"

if [ "$BUILD" = "1" ]; then
    command -v idf.py > /dev/null || {
        echo "idf.py not found; set up ESP-IDF first: . \"\$IDF_PATH/export.sh\"" >&2
        exit 1
    }
    echo "==> Building conformance firmware (idf.py, $VARIANT)"
    # set-target always runs fullclean, so only a fresh build dir gets it. A build
    # dir without a CMakeCache.txt (a configure that failed, say) is removed first:
    # fullclean refuses to clear one, and this directory is the script's own.
    actions=(build)
    if [ ! -f "$BUILD_DIR/CMakeCache.txt" ]; then
        rm -rf "$BUILD_DIR"
        actions=(set-target esp32s3 build)
    fi
    idf.py -C "$PROJ" -B "$BUILD_DIR" -DSDKCONFIG="$BUILD_DIR/sdkconfig" \
        -DSDKCONFIG_DEFAULTS="$DEFAULTS" "${actions[@]}"
fi

mkdir -p "$WORK"
echo "==> Building host opus_compare"
cc -O2 -o "$WORK/opus_compare" "$ROOT/lib/opus/src/opus_compare.c" -lm

LOG="$WORK/qemu.log"
"$PROJ/run-image.sh" \
    "$BUILD_DIR/bootloader/bootloader.bin" \
    "$BUILD_DIR/partition_table/partition-table.bin" \
    "$BUILD_DIR/qemu_opus_test.bin" \
    "$LOG" \
    --timeout "$TIMEOUT"

echo "==> Comparing decoded PCM against references"
exec "$PROJ/compare.sh" "$LOG" "$WORK/opus_compare" "$ROOT/tests/vectors" "$WORK"
