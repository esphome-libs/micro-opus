#!/usr/bin/env bash
# Compare the raw PCM the QEMU firmware streamed off UART1 against the RFC
# references with opus_compare. The emulated esp32s3 produced the PCM with the
# Xtensa assembly enabled; this is the host side that checks it still matches.
#
# Each QEMU run (one per shard; see run-qemu.sh) writes its decodes' interleaved
# int16 PCM, back-to-back, to a single raw file (UART1 -> "<log>.pcm"), and
# prints one marker per decode on the console (UART0 -> the log):
#
#   @@VEC name=testvector01 ch=2 rate=48000
#   @@END name=testvector01 ch=2 bytes=1234560 status=ok
#
# For each log we replay the @@END markers in order and carve that many bytes off
# its PCM file for each decode (a shared read fd advances in lockstep). Then
# opus_compare runs on every decode, several at once: each takes a few seconds
# and they are independent. Results are reported in log order.
#
# The accept logic mirrors tests/conformance/run_vectors.sh exactly: each (vector,
# channel-count) decode passes if it matches EITHER the stereo (.dec) or mono
# (m.dec) reference; -s is passed to opus_compare for the 2-channel decode.
#
# The logs together must cover every decode exactly once: 2 per embedded vector
# (the firmware's "vectors=N" line), so a shard that never ran is a failure.
# Every log must carry that line, with the same count.
#
# The firmware also checks dual_inner_prod(), which only the encoder uses, against
# plain C (main/inner_prod_test.c), and the range check ahead of soft clipping, whose
# edges no vector reaches (main/limit_check_test.c), and SILK's resampler against upstream's
# filter (main/resampler_test.c). Any wrong result fails the run.
#
# Exits 77 (CTest "skip") when the firmware reported zero vectors (i.e. the
# vectors were not fetched before building the firmware).
#
# Usage: compare.sh [-j JOBS] [-r RATE] <opus_compare> <vector_dir> <tmpdir> <qemu.log>...
#   Each log's raw PCM is read from "<qemu.log>.pcm" (written by run-image.sh).
#   JOBS defaults to the number of CPUs, RATE to 48000.
set -uo pipefail

usage() {
    echo "Usage: $(basename "$0") [-j JOBS] [-r RATE] <opus_compare> <vector_dir> <tmpdir> <qemu.log>..." >&2
    exit 2
}

JOBS="$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)"
RATE=48000
while [ "$#" -gt 0 ]; do
    case "$1" in
        -j) shift; [ "$#" -ge 1 ] || usage; JOBS="$1" ;;
        -r) shift; [ "$#" -ge 1 ] || usage; RATE="$1" ;;
        -*) usage ;;
        *) break ;;
    esac
    shift
done
[ "$#" -ge 4 ] || usage
COMPARE="$1"
VEC="$2"
TMP="$3"
shift 3
mkdir -p "$TMP"

fail=0
vectors=""
for log in "$@"; do
    if [ ! -f "$log" ]; then
        echo "QEMU log '$log' not found." >&2
        exit 1
    fi
    # The firmware checks these kernels itself, with or without vectors
    for kernel in inner_prod limit_check resampler; do
        if ! grep -q "^$kernel cases=[0-9]* failures=0" "$log"; then
            echo "FAIL: '$log' has no passing $kernel result"
            grep "^@@FAIL $kernel\|^$kernel" "$log" || true
            exit 1
        fi
    done
    v=$(sed -n 's/^vectors=\([0-9]*\).*/\1/p' "$log" | head -1)
    if [ "$v" = "0" ]; then
        echo "Firmware embedded no vectors (run tests/fetch_vectors.sh before building). Skipping."
        exit 77
    fi
    if [ -z "$v" ]; then
        echo "FAIL: QEMU log '$log' has no vectors=N line"
        fail=1
    elif [ -z "$vectors" ]; then
        vectors="$v"
    elif [ "$v" != "$vectors" ]; then
        echo "FAIL: QEMU log '$log' reports vectors=$v, an earlier log vectors=$vectors"
        fail=1
    fi
done

# Phase 1: carve every log's PCM into one .sw file per decode ("<name>.ch<ch>.sw"
# in TMP), and list the decodes in a manifest ("name ch status"), in log order.
# The manifest holds no paths, so xargs can split it on whitespace below.
manifest="$TMP/manifest"
: > "$manifest"
for log in "$@"; do
    pcm="${log}.pcm"
    if [ ! -f "$pcm" ]; then
        echo "FAIL: raw PCM file '$pcm' not found (expected from run-image.sh)."
        fail=1
        continue
    fi
    exec 3< "$pcm"
    while IFS= read -r line; do
        line=${line%$'\r'}  # ESP-IDF's UART console emits CRLF.
        case "$line" in
            @@END*)
                name=$(printf '%s\n' "$line" | sed -n 's/.*name=\([^ ]*\).*/\1/p')
                ch=$(printf '%s\n' "$line" | sed -n 's/.*ch=\([0-9]*\).*/\1/p')
                bytes=$(printf '%s\n' "$line" | sed -n 's/.*bytes=\([0-9]*\).*/\1/p')
                status=$(printf '%s\n' "$line" | sed -n 's/.*status=\([a-z]*\).*/\1/p')
                # Only ch=1 and ch=2 count, so 2N distinct (name, ch) pairs below can
                # only be the complete set.
                case "$ch" in
                    1|2) ;;
                    *)
                        echo "FAIL: unexpected marker in '$log': $line"
                        fail=1
                        continue
                        ;;
                esac
                out="$TMP/${name}.ch${ch}.sw"
                # A result left by an interrupted earlier run must not stand in for
                # this run's.
                rm -f "$out.result"
                : > "$out"
                if [ "${bytes:-0}" -gt 0 ]; then
                    head -c "$bytes" <&3 > "$out"
                    got=$(wc -c < "$out")
                    if [ "$got" -ne "$bytes" ]; then
                        echo "FAIL: PCM stream short for $name (ch=$ch): got $got of $bytes bytes"
                        fail=1
                        rm -f "$out"
                        continue
                    fi
                fi
                echo "$name $ch ${status:-ok}" >> "$manifest"
                ;;
        esac
    done < "$log"
    exec 3<&-
done

decodes=$(wc -l < "$manifest" | tr -d ' ')
unique=$(awk '{print $1, $2}' "$manifest" | sort -u | wc -l | tr -d ' ')
if [ "$decodes" -eq 0 ] && [ "$fail" -eq 0 ]; then
    echo "No decode markers found in: $*"
    exit 1
fi
if [ -n "$vectors" ] && { [ "$decodes" -ne $((vectors * 2)) ] || [ "$unique" -ne "$decodes" ]; }; then
    echo "FAIL: expected $((vectors * 2)) distinct decodes (2 per vector), the logs hold $decodes ($unique distinct)"
    fail=1
fi

# Phase 2: compare each decode, JOBS at a time. Each writes its verdict (first
# line PASS or FAIL) and any opus_compare output to "<file>.result".
compare_one() {
    local name="$1" ch="$2" status="$3"
    local out="$TMP/${name}.ch${ch}.sw"
    local result="${out}.result"
    if [ "$status" != "ok" ]; then
        echo "FAIL: on-device decode failed for $name (ch=$ch)" > "$result"
        return 0
    fi
    local copt=""
    [ "$ch" = "2" ] && copt="-s"
    local ref="$VEC/$name.dec"
    local ref_mono="$VEC/${name}m.dec"
    local ok=1 cmp_log="" log=""
    if [ -f "$ref" ]; then
        if log=$("$COMPARE" $copt -r "$RATE" "$ref" "$out" 2>&1); then ok=0; else cmp_log="$log"; fi
    fi
    if [ "$ok" -ne 0 ] && [ -f "$ref_mono" ]; then
        if log=$("$COMPARE" $copt -r "$RATE" "$ref_mono" "$out" 2>&1); then
            ok=0
        else
            cmp_log="${cmp_log}${cmp_log:+
}${log}"
        fi
    fi
    if [ "$ok" -eq 0 ]; then
        echo "PASS: $name (ch=$ch)" > "$result"
    else
        {
            echo "FAIL: $name (ch=$ch) does not match reference"
            [ -n "$cmp_log" ] && echo "$cmp_log"
        } > "$result"
    fi
    return 0
}
export -f compare_one
export COMPARE VEC RATE TMP

# compare_one always returns 0, so a failure here is xargs itself (a bad -j, say)
# or a worker that was killed.
if ! xargs -P "$JOBS" -L 1 bash -c 'compare_one "$@"' _ < "$manifest"; then
    echo "FAIL: the comparison jobs did not all run (xargs failed)"
    fail=1
fi

# Phase 3: report in manifest order.
passed=0
while read -r name ch status; do
    out="$TMP/${name}.ch${ch}.sw"
    result="${out}.result"
    if [ -f "$result" ] && head -1 "$result" | grep -q "^PASS:"; then
        passed=$((passed + 1))
    else
        fail=1
    fi
    if [ -f "$result" ]; then
        cat "$result"
    else
        echo "FAIL: no comparison result for $name (ch=$ch)"
    fi
    rm -f "$out" "$result"
done < "$manifest"
rm -f "$manifest"

echo "QEMU conformance: $passed comparisons passed"
exit $fail
