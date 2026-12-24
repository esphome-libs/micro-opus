# Opus Decode Benchmark

Benchmarks Opus decoding performance by decoding two 30-second Ogg Opus clips in a loop, reporting per-frame timing statistics (min/max/avg/stddev). Tests both CELT (music) and SILK (speech) codecs. On the ESP32-S3 it also demonstrates thread-safe concurrent decoding with up to 4 tasks pinned to alternating cores; the plain ESP32 runs a single task only.

Supported targets: **ESP32-S3** (with octal PSRAM) and plain **ESP32** (with quad PSRAM, e.g. WROVER).

## Features

- Two embedded 30-second test audio clips (public domain):
  - **MUSIC (CELT)**: High-bitrate stereo orchestral music (~498KB)
  - **SPEECH (SILK)**: Low-bitrate mono spoken word (~38KB)
- Per-frame timing with statistical analysis
- Interleaved testing of both audio types
- Thread safety demonstration with 1, 2, 3, and 4 concurrent decode tasks (ESP32-S3 only; plain ESP32 runs 1 task)
- Tasks pinned to alternating cores (task 0 → core 0, task 1 → core 1, etc.)
- Pre-configured for maximum performance (240MHz, PSRAM; floating-point on ESP32-S3, fixed-point on plain ESP32)

## Building and Flashing

### Prerequisites

- ESP-IDF (CI builds with v5.5)
- ESP32-S3 board with octal PSRAM, or plain ESP32 board with quad PSRAM (e.g. WROVER)

### Build and Flash

The project takes the library from this repository through `EXTRA_COMPONENT_DIRS` in `CMakeLists.txt`. ESP-IDF names a component after its directory, so the repository checkout must be named micro-opus, the default git clone name. From this directory, with one build directory per target:

```bash
# ESP32-S3 (for the plain ESP32, replace esp32s3 with esp32 throughout)
idf.py -B build/esp32s3 -DSDKCONFIG=build/esp32s3/sdkconfig set-target esp32s3 build
idf.py -B build/esp32s3 -p /dev/ttyUSB0 flash monitor
```

ESP-IDF adds the target's `sdkconfig.defaults.<target>` on its own (octal PSRAM, S3 cache tuning and 8 MB QIO flash for the ESP32-S3; quad PSRAM and 4 MB flash for the plain ESP32). Common settings live in `sdkconfig.defaults`. Each build keeps its `sdkconfig` in its build directory, so targets build side by side; after the first build, `-B` alone finds the right one.

### Configuration Options

The default configuration is optimized for maximum performance. To customize, edit `sdkconfig.defaults` (all targets) or `sdkconfig.defaults.<target>`, then delete that target's `build/<target>/sdkconfig` so the next build picks up the change.

The benchmark runs up to 4 concurrent tasks, or 1 on the plain ESP32 (whose default `NONTHREADSAFE_PSEUDOSTACK` is only safe with one task). To set a different cap, pass `DECODE_BENCH_MAX_CONCURRENT_TASKS` when configuring:

```bash
idf.py -B build/esp32s3 -DSDKCONFIG=build/esp32s3/sdkconfig -DDECODE_BENCH_MAX_CONCURRENT_TASKS=2 set-target esp32s3 build
```

The value stays in that build directory's CMake cache, so later builds there keep it. To return to the default, clear it (or delete the build directory):

```bash
idf.py -B build/esp32s3 -DDECODE_BENCH_MAX_CONCURRENT_TASKS= reconfigure
```

For the full ESP-IDF configuration:

```bash
idf.py -B build/esp32s3 menuconfig
```

Navigate to **Component config → Opus Audio Codec** to adjust:

- Memory allocation mode (THREADSAFE_PSEUDOSTACK, NONTHREADSAFE_PSEUDOSTACK, USE_ALLOCA)
- Floating-point vs fixed-point implementation
- Memory preferences (PSRAM vs internal RAM for state/pseudostack)
- Pseudostack size

## Expected Output

Each iteration tests both audio types (MUSIC and SPEECH). On ESP32-S3 the test runs at 1, 2, 3, and 4 concurrent tasks; on plain ESP32 it runs a single task only. Sample S3 output:

```text
I (1030) DECODE_BENCH: --- MUSIC (CELT) - 1 concurrent task ---
I (4420) DECODE_BENCH: Task 0 finished (3376 ms)
I (4420) DECODE_BENCH: Task 0: Frame (us): min=1990 max=4328 avg=2245.2 sd=126.6 (n=1501)
I (4420) DECODE_BENCH: Task 0: Total: 3376 ms (30.0s audio), RTF: 0.113 (8.9x real-time), core 0

I (4430) DECODE_BENCH: --- SPEECH (SILK) - 1 concurrent task ---
I (5470) DECODE_BENCH: Task 0 finished (1022 ms)
I (5470) DECODE_BENCH: Task 0: Frame (us): min=589 max=1701 avg=676.9 sd=70.8 (n=1501)
I (5470) DECODE_BENCH: Task 0: Total: 1022 ms (30.0s audio), RTF: 0.034 (29.3x real-time), core 0

...

I (36340) DECODE_BENCH: --- Summary ---
I (36350) DECODE_BENCH: MUSIC (CELT):
I (36350) DECODE_BENCH:   1 task:     3381 ms
I (36360) DECODE_BENCH:   2 tasks:    5112 ms
I (36360) DECODE_BENCH:   3 tasks:    9200 ms
I (36360) DECODE_BENCH:   4 tasks:   10655 ms
I (36370) DECODE_BENCH: SPEECH (SILK):
I (36370) DECODE_BENCH:   1 task:     1027 ms
I (36380) DECODE_BENCH:   2 tasks:    1140 ms
I (36380) DECODE_BENCH:   3 tasks:    2163 ms
I (36380) DECODE_BENCH:   4 tasks:    2284 ms
I (36390) DECODE_BENCH: All decodes successful: YES
I (36390) DECODE_BENCH: Free heap: 17106160 bytes
```

### Output Fields

- **Frame (us)**: Per-frame decode time statistics (min/max/avg/sd in microseconds, n = frame count)
- **Total**: Wall-clock time to decode all audio
- **RTF**: Real-Time Factor (decode_time / audio_duration). RTF < 1 means faster than real-time
- **Nx real-time**: How many times faster than real-time playback (1/RTF)
- **core N**: Which CPU core the task ran on

### Performance Scaling

The benchmark shows how performance scales with concurrent tasks on the dual-core ESP32-S3:

**MUSIC (CELT - stereo 128kbit/s)**:

| Tasks | Wall-clock | Per-task RTF | Notes |
| ----- | ---------- | ------------ | ----- |
| 1 | 3.4s | 0.113 (8.9x) | Single task on one core |
| 2 | 5.1s | 0.170 (5.9x) | One task per core - nearly 2x throughput |
| 3 | 9.2s | 0.306 (3.3x) | Core 0 has 2 tasks, core 1 has 1 |
| 4 | 10.7s | 0.355 (2.8x) | Two tasks per core |

**SPEECH (SILK - mono 10kbit/s)**:

| Tasks | Wall-clock | Per-task RTF | Notes |
| ----- | ---------- | ------------ | ----- |
| 1 | 1.0s | 0.034 (29.3x) | Single task on one core |
| 2 | 1.1s | 0.038 (26.5x) | One task per core |
| 3 | 2.2s | 0.072 (13.9x) | Core 0 has 2 tasks |
| 4 | 2.3s | 0.076 (13.2x) | Two tasks per core |

With 2 tasks (one per core), total throughput nearly doubles while wall-clock time only increases ~50% for CELT and ~11% for SILK. SILK decoding is significantly faster than CELT due to lower bitrate and mono audio.

### Plain ESP32 Results

The plain ESP32 (LX6 cores, no fast FPU usable from Opus's tight loops, quad PSRAM) is significantly slower than the S3. The benchmark only runs a single concurrent task on this target. Concurrent decoding with the threadsafe pseudostack does not fit, so the default config uses `NONTHREADSAFE_PSEUDOSTACK` and limits the test to 1 task.

Defaults: 240MHz, fixed-point, NONTHREADSAFE_PSEUDOSTACK, pseudostack in PSRAM, flash and PSRAM at 40MHz.

| Codec | Wall-clock | Per-task RTF | Avg frame |
| ----- | ---------- | ------------ | --------- |
| MUSIC (CELT, stereo 128kbit/s) | 20.6s | 0.687 (1.5x) | 13690 us |
| SPEECH (SILK, mono 10kbit/s) | 2.7s | 0.091 (11.0x) | 1776 us |

CELT decoding keeps up with real-time playback, but takes about 70% of a core. SILK has plenty of headroom for real-time speech use cases.

The memory clock matters most here: with flash and PSRAM at 80MHz (`CONFIG_ESPTOOLPY_FLASHFREQ_80M=y`; ESP-IDF allows 80MHz PSRAM only with 80MHz flash), CELT takes about 30% less time and SILK about 5% less. Results also depend on where the linker places the code: moving it by a few KB changes CELT by 10% or more, so compare builds at several placements.

Fixed-point is the better choice on this chip. It takes 5-14% less time than floating-point for SILK. For CELT it is slightly faster at 40MHz, and the two are equal at 80MHz.

### Floating-point vs Fixed-point

The ESP32-S3 has a hardware FPU, and Opus can be built in either floating-point (default) or fixed-point mode:

**MUSIC (CELT - stereo 128kbit/s)**:

| Tasks | Floating-point | Fixed-point | Difference |
| ----- | -------------- | ----------- | ---------- |
| 1 | 3.4s (8.9x) | 4.4s (6.9x) | Fixed 29% slower |
| 2 | 5.1s (5.9x) | 5.2s (5.8x) | Fixed 1% slower |
| 4 | 10.7s (2.8x) | 11.5s (2.6x) | Fixed 8% slower |

**SPEECH (SILK - mono 10kbit/s)**:

| Tasks | Floating-point | Fixed-point | Difference |
| ----- | -------------- | ----------- | ---------- |
| 1 | 1.0s (29.3x) | 1.0s (29.4x) | Same |
| 2 | 1.1s (26.5x) | 1.1s (26.5x) | Same |
| 4 | 2.3s (13.2x) | 2.3s (13.2x) | Same |

**Key observations:**

- **SILK takes the same time in both** - SILK decoding is integer code in both builds, and plain SILK frames never go through floating point. Hybrid frames, frames next to a CELT frame, and decoding with an output gain do in the floating-point build.
- **CELT favors floating-point** - Complex FFT transforms benefit from the hardware FPU. The advantage is largest with a single task.

**Recommendations:**

- Decoding: Use floating-point (default)
- Tight on memory: Fixed-point decodes with a smaller pseudostack (see the [main README](../../README.md#pseudostack-sizing))

## Thread Safety

On the ESP32-S3 this example demonstrates the thread-safe pseudostack feature. Each FreeRTOS task:

- Creates its own `OggOpusDecoder` instance
- Gets its own 120KB pseudostack via thread-local storage
- Is pinned to a specific core (alternating 0, 1, 0, 1)
- Decodes independently without interference

The concurrent decode shows all tasks running simultaneously with correct results, verifying the thread-local pseudostack works correctly for multi-threaded applications.

**Memory usage with concurrent tasks (ESP32-S3):**

- Each task needs its own 120KB pseudostack
- With 4 concurrent tasks: 480KB total pseudostack memory
- Plus 8KB FreeRTOS stack per task

The plain ESP32 build does not exercise concurrent decoding. It uses `NONTHREADSAFE_PSEUDOSTACK` (a single shared 57KB pseudostack) and limits the benchmark to one task. Concurrent decoding with the threadsafe pseudostack does not fit in available memory and FPU/cache contention from a second task wipes out any throughput gain.

## Configuration

Defaults vary by target:

- **ESP32-S3**: 240MHz, floating-point, THREADSAFE_PSEUDOSTACK, pseudostack in PSRAM, up to 4 concurrent tasks.
- **Plain ESP32**: 240MHz, fixed-point, NONTHREADSAFE_PSEUDOSTACK, pseudostack in PSRAM, 1 concurrent task only. Floating-point is not enabled by default: it is slower for SILK and no faster for CELT.

To reduce PSRAM usage, set pseudostack to prefer internal RAM via menuconfig (better performance but uses 120KB internal RAM per thread).

## Regenerating Test Audio

The included test audio uses public domain recordings. To regenerate or use different audio:

### Music (CELT)

```bash
# Download source (e.g., from Musopen Collection on Archive.org)
curl -L -o source.flac "https://archive.org/download/MusopenCollectionAsFlac/..."

# Extract 30 seconds and encode to Opus (high bitrate for CELT)
ffmpeg -i source.flac -ss 60 -t 30 -c:a libopus -b:a 128k -vbr on main/test_audio.opus

# Convert to C header
python3 convert_opus.py main/test_audio.opus main/test_audio_music.h \
    --name test_opus_music_data \
    --description "Audio description here"
```

### Speech (SILK)

```bash
# Download speech source (e.g., from LibriVox on Archive.org)
curl -L -o speech.mp3 "https://archive.org/download/art_of_war_librivox/..."

# Extract 30 seconds and encode to Opus (low bitrate mono for SILK)
ffmpeg -i speech.mp3 -t 30 -c:a libopus -b:a 10k -ac 1 -ar 16000 -application voip main/test_audio_speech.opus

# Convert to C header
python3 convert_opus.py main/test_audio_speech.opus main/test_audio_speech.h \
    --name test_opus_speech_data \
    --description "Audio description here"
```

Keep clips ~30 seconds to fit in flash.

**Note**: To ensure SILK codec usage, encode speech at ≤12kbit/s with 16kHz sample rate. Higher bitrates may use Hybrid mode (SILK+CELT).

## Memory Usage

| Type | Size | Notes |
| ---- | ---- | ----- |
| Flash | ~640KB | 100KB code + 498KB music + 38KB speech |
| Task stack | 8KB each | Per FreeRTOS task |
| Decoder state | ~80-150KB | PSRAM preferred |
| Pseudostack | 120KB per thread | PSRAM by default |

On ESP32-S3 with 4 concurrent decode tasks, expect ~480KB for pseudostacks plus decoder state. On plain ESP32 the single task uses one 57KB pseudostack.

## Troubleshooting

| Problem | Solution |
| ------- | -------- |
| Watchdog timeout | Disable in menuconfig: Component config → ESP System Settings → Task Watchdog |
| Stack overflow | Increase task stack size |
| Allocation failures | Check PSRAM is enabled, reduce pseudostack size, or set state to prefer PSRAM |
| Concurrent decode fails | Ensure THREADSAFE_PSEUDOSTACK is enabled (default on ESP32-S3; plain ESP32 defaults to NONTHREADSAFE and only supports a single decoder) |

## Technical Details

**Music Audio (CELT)**: Beethoven Symphony No. 3 "Eroica", Op. 55, Movement I, 30s extract.

- Performer: Czech National Symphony Orchestra
- Source: [Musopen Collection](https://archive.org/details/MusopenCollectionAsFlac) on Archive.org
- License: Public Domain
- Format: Ogg Opus 48kHz stereo ~128kbit/s VBR (CELT codec)

**Speech Audio (SILK)**: The Art of War, Chapters 1-2, 30s extract.

- Author: Sun Tzu
- Reader: Moira Fogarty
- Source: [LibriVox](https://archive.org/details/art_of_war_librivox) on Archive.org
- License: Public Domain
- Format: Ogg Opus 16kHz mono ~10kbit/s (SILK codec)

**Timing**: Uses `esp_timer_get_time()` for microsecond precision. Only measures `decoder.decode()` calls that produce samples.
