#!/usr/bin/env bash
# Decodes the official Opus test vectors with decode_vectors (which uses OpusPacketDecoder) and
# checks each decode against its reference .dec file with opus_compare. Each vector is decoded as
# mono and stereo; a decode passes if it matches either the stereo (.dec) or mono (m.dec) reference.
# The 24 decode-and-check jobs run in parallel, one per CPU.
#
# Exits 77 (CTest "skip") when no vectors are present, so the test is a no-op until you run
# tests/fetch_vectors.sh.
#
# Usage: run_vectors.sh <decode_vectors> <opus_compare> <vector_dir> [tmpdir] [rate] [out_bytes]
#   tmpdir    defaults to the current directory (scratch .sw files land in $PWD if omitted).
#   rate      defaults to 48000 (all RFC 8251 vectors are 48 kHz).
#   out_bytes decodes through an output buffer of that many bytes, at least 20 ms ("min": exactly
#             20 ms of each channel count), and requires the result byte-identical to a
#             whole-packet decode. That decode is what conformance_vectors checks against the
#             reference, so opus_compare is skipped.
set -uo pipefail

if [ "$#" -lt 3 ]; then
    echo "Usage: $(basename "$0") <decode_vectors> <opus_compare> <vector_dir> [tmpdir] [rate]" \
         "[out_bytes]" >&2
    exit 2
fi

DECODE="$1"
COMPARE="$2"
VEC="$3"
TMP="${4:-.}"
RATE="${5:-48000}"
OUT_BYTES="${6:-}"
mkdir -p "$TMP"

SUFFIX=""
if [ -n "$OUT_BYTES" ]; then
    SUFFIX=".partial"
    if [ "$OUT_BYTES" = "min" ]; then
        echo "Partial output: decoding with a 20 ms output buffer"
    else
        echo "Partial output: decoding with a ${OUT_BYTES}-byte output buffer"
    fi
fi

shopt -s nullglob
bits=("$VEC"/testvector*.bit)
if [ ${#bits[@]} -eq 0 ]; then
    echo "No test vectors found in '$VEC'."
    echo "Run tests/fetch_vectors.sh to download them. Skipping conformance test."
    exit 77
fi

echo "Found ${#bits[@]} test vectors in '$VEC'"

# One job per (channel count, vector): decode it, then check it. The jobs are independent and
# opus_compare takes a few seconds each, so they run one per CPU (xargs -P). Each job writes its
# verdict ("PASS" or the FAIL lines) to <out>.result; the results are reported in job order below.
check_one() {
    local ch="$1" bit="$2"
    local base copt="" ref ref_mono out result
    base="$(basename "$bit" .bit)"
    [ "$ch" = "2" ] && copt="-s"
    ref="$VEC/$base.dec"
    ref_mono="$VEC/${base}m.dec"
    out="$TMP/$base.${ch}ch${SUFFIX}.sw"
    result="$out.result"

    local decode_opts=()
    [ -n "$OUT_BYTES" ] && decode_opts=(--output-bytes "$OUT_BYTES")
    if ! "$DECODE" "$ch" "$bit" "$out" "${decode_opts[@]+"${decode_opts[@]}"}" > "$result.log" 2>&1; then
        { echo "FAIL: decode $base (ch=$ch)"; cat "$result.log"; } > "$result"
        rm -f "$result.log"
        return 0
    fi
    rm -f "$result.log"

    if [ -n "$OUT_BYTES" ]; then
        local whole="$TMP/$base.${ch}ch.whole.sw"
        if ! "$DECODE" "$ch" "$bit" "$whole" > "$result.log" 2>&1; then
            { echo "FAIL: decode $base (ch=$ch, whole packet)"; cat "$result.log"; } > "$result"
        elif cmp -s "$whole" "$out"; then
            echo "PASS" > "$result"
        else
            {
                echo "FAIL: $base (ch=$ch) partial output differs from the whole-packet decode"
                cmp "$whole" "$out" 2>&1 | head -1
            } > "$result"
        fi
        rm -f "$result.log"
        return 0
    fi

    # Pass if the decode matches EITHER the stereo (.dec) or mono (m.dec) reference. Try .dec
    # first and short-circuit on success (opus_compare's FFT is the slow part); only fall back to
    # m.dec if .dec fails. Capture opus_compare's output so the weighted-error detail is shown
    # when a comparison actually fails.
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
        echo "PASS" > "$result"
    else
        {
            echo "FAIL: $base (ch=$ch) does not match reference"
            [ -n "$cmp_log" ] && echo "$cmp_log"
        } > "$result"
    fi
    return 0
}
export -f check_one
export DECODE COMPARE VEC TMP RATE OUT_BYTES SUFFIX

JOBS="$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)"
jobs_list="$TMP/vector_jobs${SUFFIX}"
: > "$jobs_list"
for ch in 1 2; do
    for bit in "${bits[@]}"; do
        # A result left by an interrupted earlier run must not stand in for this run's.
        rm -f "$TMP/$(basename "$bit" .bit).${ch}ch${SUFFIX}.sw.result"
        printf '%s\n%s\n' "$ch" "$bit" >> "$jobs_list"
    done
done
# -n 2 hands each job its (ch, bit) pair; one argument per line keeps paths with spaces intact.
fail=0
passed=0
# check_one always returns 0, so a failure here is xargs itself or a worker that was killed.
if ! tr '\n' '\0' < "$jobs_list" | xargs -0 -n 2 -P "$JOBS" bash -c 'check_one "$@"' _; then
    echo "FAIL: the decode-and-check jobs did not all run (xargs failed)"
    fail=1
fi
for ch in 1 2; do
    for bit in "${bits[@]}"; do
        base="$(basename "$bit" .bit)"
        result="$TMP/$base.${ch}ch${SUFFIX}.sw.result"
        if [ ! -f "$result" ]; then
            echo "FAIL: no result for $base (ch=$ch)"
            fail=1
        elif [ "$(head -1 "$result")" = "PASS" ]; then
            passed=$((passed + 1))
        else
            cat "$result"
            fail=1
        fi
        rm -f "$result"
    done
done
rm -f "$jobs_list"

if [ -n "$OUT_BYTES" ]; then
    echo "Partial output: $passed decodes byte-identical to the whole-packet decode"
else
    echo "Conformance: $passed comparisons passed"
fi
exit $fail
