#!/usr/bin/env bash
# Build the on-target conformance firmware with idf.py, run it under native
# qemu-system-xtensa, and check the decoded PCM against the RFC references with a
# host build of opus_compare. Fully native on the host, no Docker.
#
# This validates the decoder + Xtensa LX7 assembly built with xtensa-gcc, which
# the host suite (host gcc/clang) cannot. CI runs the same firmware the same way
# in the espressif/idf image (.github/workflows/qemu-conformance.yml).
#
# Usage:
#   tests/qemu/run-qemu.sh [--variant float|fixed] [--pseudostack-size BYTES] [--no-build]
#                          [--timeout SECONDS] [--shards N]
#
# --variant picks the decode path: float (the ESP32-S3 default) or fixed, which
# layers sdkconfig.fixed.defaults. The fixed variant exercises fixed_lx7.h, which
# the float build never compiles, and checks the encoder's dual_inner_prod(). Run
# it for both to cover both decode paths. Each variant builds in build/<variant>
# with its own sdkconfig; later runs build incrementally. To pick up a change to
# the sdkconfig.defaults files, delete that build directory.
#
# --pseudostack-size sets CONFIG_OPUS_PSEUDOSTACK_SIZE (default: the Kconfig
# default, 120000 float or 57344 fixed) and builds in build/<variant>-<BYTES>.
# The firmware decodes into a buffer that holds a whole packet, so
# --pseudostack-size 28672 checks that float decoding takes one unit (an Opus
# frame, or a 20 ms part of a 40 or 60 ms SILK frame) at a time and still
# conforms at the README's smallest float size for stereo output.
#
# --no-build runs the firmware already in build/<variant>; CI builds it first,
# with the same idf.py command, so its ccache steps can sit between the two.
#
# --shards N splits the 24 decodes across N QEMU processes run in parallel from
# the same image (default: the number of CPUs, at most 24). Each emulated chip
# runs on one host thread and the float decode is slow under emulation, so this
# is where most of the wall-clock time goes. --timeout applies to each shard.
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
STACK_SIZE=""
BUILD=1
# The decode streams ~95 MB of raw PCM over the emulated UART; give it room.
TIMEOUT=900
NCPU="$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 1)"
SHARDS="$NCPU"

while [ "${1:-}" != "" ]; do
    case "$1" in
        --variant)
            shift; [ "$#" -ge 1 ] || { echo "--variant requires a value" >&2; exit 2; }
            VARIANT="$1" ;;
        --pseudostack-size)
            shift; [ "$#" -ge 1 ] || { echo "--pseudostack-size requires a value" >&2; exit 2; }
            # Empty would mean the default build, run under the requested size's name
            [ -n "$1" ] || { echo "--pseudostack-size needs a number of bytes" >&2; exit 2; }
            STACK_SIZE="$1" ;;
        --no-build) BUILD=0 ;;
        --timeout)
            shift; [ "$#" -ge 1 ] || { echo "--timeout requires a value" >&2; exit 2; }
            TIMEOUT="$1" ;;
        --shards)
            shift; [ "$#" -ge 1 ] || { echo "--shards requires a value" >&2; exit 2; }
            SHARDS="$1" ;;
        *) echo "unknown arg: $1" >&2; exit 2 ;;
    esac
    shift
done

case "$SHARDS" in
    ''|*[!0-9]*|0) echo "--shards needs a positive number, got '$SHARDS'" >&2; exit 2 ;;
esac
# There are 24 decodes (12 vectors at 1 and 2 channels); more shards sit idle.
[ "$SHARDS" -le 24 ] || SHARDS=24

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
NAME="$VARIANT"
if [ -n "$STACK_SIZE" ]; then
    case "$STACK_SIZE" in
        ''|0*|*[!0-9]*)
            # A leading 0 would reach the compiler as an octal GLOBAL_STACK_SIZE
            echo "--pseudostack-size needs a number of bytes, got '$STACK_SIZE'" >&2; exit 2 ;;
    esac
    NAME="$VARIANT-$STACK_SIZE"
fi
BUILD_DIR="$PROJ/build/$NAME"
WORK="$PROJ/build/qemu-work/$NAME"

if [ "$BUILD" = "1" ]; then
    command -v idf.py > /dev/null || {
        echo "idf.py not found; set up ESP-IDF first: . \"\$IDF_PATH/export.sh\"" >&2
        exit 1
    }
    echo "==> Building conformance firmware (idf.py, $NAME)"
    if [ -n "$STACK_SIZE" ]; then
        # A defaults fragment of the build's own, layered last
        mkdir -p "$PROJ/build"
        stack_defaults="$PROJ/build/sdkconfig.$NAME.defaults"
        echo "CONFIG_OPUS_PSEUDOSTACK_SIZE=$STACK_SIZE" > "$stack_defaults"
        DEFAULTS="$DEFAULTS;$stack_defaults"
    fi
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
# Kconfig drops an out-of-range size (with only a warning) and builds the default, which would test
# the wrong size under this build's name
if [ -n "$STACK_SIZE" ] &&
    ! grep -qx "CONFIG_OPUS_PSEUDOSTACK_SIZE=$STACK_SIZE" "$BUILD_DIR/sdkconfig"; then
    echo "$BUILD_DIR/sdkconfig does not set CONFIG_OPUS_PSEUDOSTACK_SIZE=$STACK_SIZE" \
         "(outside the Kconfig range?)" >&2
    exit 1
fi

mkdir -p "$WORK"
echo "==> Building host opus_compare"
cc -O2 -o "$WORK/opus_compare" "$ROOT/lib/opus/src/opus_compare.c" -lm

# Clear the previous run's logs and PCM, which may come from a different shard
# count.
rm -f "$WORK"/qemu*.log "$WORK"/qemu*.log.pcm "$WORK"/run.*.out

# One QEMU per shard, in parallel. Each run's output goes to its own file and is
# printed in shard order once all have finished, so the logs don't interleave.
echo "==> Running $SHARDS QEMU shard(s) in parallel (timeout ${TIMEOUT}s each)"
start=$SECONDS
logs=()
pids=()
for ((i = 0; i < SHARDS; i++)); do
    log="$WORK/qemu.$i.log"
    logs+=("$log")
    "$PROJ/run-image.sh" \
        "$BUILD_DIR/bootloader/bootloader.bin" \
        "$BUILD_DIR/partition_table/partition-table.bin" \
        "$BUILD_DIR/qemu_opus_test.bin" \
        "$log" \
        --timeout "$TIMEOUT" --shard "$i/$SHARDS" > "$WORK/run.$i.out" 2>&1 &
    pids+=("$!")
done
run_failed=0
for ((i = 0; i < SHARDS; i++)); do
    if ! wait "${pids[$i]}"; then run_failed=1; fi
done
for ((i = 0; i < SHARDS; i++)); do
    echo "--- shard $i of $SHARDS"
    cat "$WORK/run.$i.out"
done
echo "==> QEMU finished in $((SECONDS - start))s"
if [ "$run_failed" -ne 0 ]; then
    echo "==> FAILED: at least one QEMU shard did not finish (see above)"
    exit 1
fi

echo "==> Comparing decoded PCM against references"
exec "$PROJ/compare.sh" -j "$NCPU" "$WORK/opus_compare" "$ROOT/tests/vectors" "$WORK" "${logs[@]}"
