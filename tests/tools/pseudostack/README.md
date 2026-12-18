# Pseudostack probe

Measures how much of the Opus pseudostack (`CONFIG_OPUS_PSEUDOSTACK_SIZE`) each encode and decode
configuration really uses, on the host and on ESP32 targets. It is a measurement tool, not a
test, and it needs no change to the component. The sizes it measured are in the main README's
Pseudostack Sizing section.

Runs write to `results/`, which is git-ignored.

## How it measures

The probe hands libopus a buffer of its own instead of the lazily allocated one (it presets the
thread's `global_stack`/`scratch_ptr`, which `ALLOC_STACK` then leaves alone). Each case runs twice:

1. With the buffer painted, encoding or decoding about 2 s of audio (1 s of speech, then 1 s of
   music). The highest byte that lost its paint is the painted high-water mark.
2. With libopus's own pseudostack bound check (`ENABLE_HARDENING`) moved to exactly that mark.
   If no allocation crosses it, the painted mark is the true peak of the pseudostack pointer. If
   one does (an allocation whose top bytes are never written), the bound is bisected until it holds.
   `probe_shim.c` overrides `celt_fatal` so the overflow returns to the probe instead of aborting.

The `exact` column holds the verified number. Audio for the encoder, and for the streams the
decode cases decode, is produced on a second pseudostack swapped in between calls, so it never
shows up in the measurement. On the ESP targets, each libopus call also gets its native task-stack
use measured (`task_stack`): the stack below the call site is painted before the call and scanned
after it.

## Host

```bash
cmake -B tests/tools/pseudostack/build tests/tools/pseudostack
cmake --build tests/tools/pseudostack/build -j
cd tests/tools/pseudostack
./build/pseudostack_probe_fixed --profile full > results/host-fixed-full.csv   # ~4 min on 10 cores
./build/pseudostack_probe_float --profile full > results/host-float-full.csv
```

`pseudostack_probe_fixed` links the real host library (fixed point). `pseudostack_probe_float`
builds the same staged sources as floating point, the ESP32-S3 default. The `full` profile sweeps
70,200 cases: every sample rate, both channel counts, all frame sizes from 2.5 to 120 ms,
complexity 0 to 10, every application, forced SILK/hybrid/CELT, three bitrates, FEC, DTX and CBR,
plus decode of SILK, hybrid, CELT and mode-switching streams into every output rate and channel
count, with packet loss concealment and FEC recovery. Those decode cases call `opus_decode()` with
a buffer the size of the packet. The whole grid runs twice: through `opus_encode()`/`opus_decode()`
and through the multistream API (one stream, coupled when stereo; `ms` column), which adds
pseudostack buffers of its own.

Every encode passes a 7,656-byte packet buffer, libopus's own cap on `max_data_bytes`. For frames
over 20 ms `opus_encode()` sizes a pseudostack buffer from that argument, so this measures the
worst case for any caller's buffer.

`--profile wrapper` decodes the same streams through `OpusPacketDecoder` with 20 ms (its minimum)
and 120 ms output buffers (`dec_buf_ms` column), with and without concealment, to show what the partial-output
path saves in floating point. The libraries are compiled with a 120000-byte `GLOBAL_STACK_SIZE`, so
the 120 ms buffer takes the whole-packet fast path. Configure with `-DPROBE_GSS=32768` (in its own
build directory) to measure a floating-point build below the fast-path size instead, where every
buffer decodes one Opus frame at a time.

## ESP32 targets

```bash
. $IDF_PATH/export.sh
cd tests/tools/pseudostack/esp
PROBE_PROFILE=device ./build.sh esp32s3 float /dev/cu.usbmodem1101   # build, flash, capture
```

`build.sh TARGET fixed|float [PORT]` builds in `build/<target>-<arith>` and, given a port,
flashes and runs `capture.py`, which resets the board and writes `../results/<target>-<arith>-
<profile>.csv` and `.log`. The `device` profile is `device_cases.inc`, generated from the two
host sweeps: the worst configuration of every (channels, rate, frame size) group for both
arithmetics, plus a grid over the coding paths for the native stack numbers:

```bash
python3 analyze.py device-cases results/host-fixed-full.csv results/host-float-full.csv > device_cases.inc
```

`PROBE_PROFILE=spot` runs only the worst case of each (kind, API, channels) group, from
`spot_cases.inc` (`analyze.py spot-cases`), for a check that takes minutes instead of hours.
`PROBE_SECONDS=0.5` shortens each speech and music segment (default 1 s).

## Reports

```bash
python3 analyze.py report results/*.csv                     # tables per variant
python3 analyze.py compare results/host-float-full.csv results/esp32s3-float-device.csv
```
