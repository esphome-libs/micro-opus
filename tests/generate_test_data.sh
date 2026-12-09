#!/usr/bin/env bash
# Generate the Ogg Opus fixtures in tests/data/ used by
# host_examples/opus_to_wav/test_partial_output.py.
#
# The files are checked in, so nothing needs an encoder installed; rerun this
# only to change the fixture set. Each fixture covers one way a packet can be
# split across decode() calls. Both encoders are run with a fixed serial (and
# ffmpeg with bitexact flags), so regeneration is byte-deterministic.
#
# Requires: ffmpeg with libopus (tone generation, 120 ms packets) and opusenc
# from opus-tools.

set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
cd "$here"

for tool in ffmpeg opusenc; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "error: $tool not on PATH" >&2
        exit 1
    fi
done

mkdir -p data
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

tone() {
    local out=$1 exprs=$2 layout=$3 dur=$4
    ffmpeg -hide_banner -loglevel error -y -f lavfi \
        -i "aevalsrc=exprs='$exprs':c=$layout:s=48000:d=$dur" "$tmp/$out"
}

# Wideband stereo tones with a little noise (encodes as CELT), and a mono
# signal with speech-like low harmonics (encodes as SILK or hybrid).
tone music.wav "0.3*sin(2*PI*440*t)+0.1*sin(2*PI*3500*t)+0.03*(random(0)-0.5)|0.3*sin(2*PI*660*t)+0.1*sin(2*PI*5200*t)+0.03*(random(1)-0.5)" stereo 1
tone speech.wav "0.3*sin(2*PI*150*t)*(0.5+0.5*sin(2*PI*3*t))+0.15*sin(2*PI*700*t)*(0.5+0.5*sin(2*PI*4*t))+0.08*sin(2*PI*1800*t)*(0.5+0.5*sin(2*PI*5*t))" mono 1.5

enc() { opusenc --quiet --serial 1 "$@"; }

# CELT, one 20 ms frame per packet
enc --bitrate 96 --framesize 20 "$tmp/music.wav" data/celt_stereo_20ms.opus
# CELT, three 20 ms frames per packet
enc --bitrate 96 --framesize 60 "$tmp/music.wav" data/celt_stereo_60ms.opus
# CELT, six 20 ms frames per packet (opusenc stops at 60 ms)
ffmpeg -hide_banner -loglevel error -y -i "$tmp/music.wav" -c:a libopus -b:a 96k \
    -frame_duration 120 -fflags +bitexact -flags:a +bitexact -map_metadata -1 \
    -serial_offset 1 data/celt_stereo_120ms.opus
# SILK, one 60 ms frame per packet
enc --bitrate 10 --framesize 60 "$tmp/speech.wav" data/silk_mono_60ms.opus
# SILK and hybrid 20 ms frames, switching between them
enc --bitrate 24 --framesize 20 --speech "$tmp/speech.wav" data/hybrid_mono_20ms.opus

ls -l data/*.opus
