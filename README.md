# microOpus - Embedded Opus Wrapper

[![CI](https://github.com/esphome-libs/micro-opus/actions/workflows/ci.yml/badge.svg)](https://github.com/esphome-libs/micro-opus/actions/workflows/ci.yml)
[![Component Registry](https://components.espressif.com/components/esphome/micro-opus/badge.svg)](https://components.espressif.com/components/esphome/micro-opus)

An embedded-focused wrapper for the Opus audio codec. Designed as an ESP-IDF component with PSRAM support and Xtensa DSP optimizations for ESP32/ESP32-S3.

[![A project from the Open Home Foundation](https://www.openhomefoundation.org/badges/ohf-project.png)](https://www.openhomefoundation.org/)

## Features

- **Ogg Opus container support**: C++ streaming decoder with zero-copy optimization
- **20 ms output buffers**: An output buffer of 20 ms (3,840 bytes at 48 kHz stereo) decodes any mono or stereo stream with no allocation for output; longer packets are output across several calls. See [Output Buffer Size](#output-buffer-size)
- **Xtensa DSP optimizations**: decoding takes 23-45% less time on ESP32-S3 and 16-29% less on ESP32 (see [DSP Instructions](#xtensa-dsp-instructions))
- **PSRAM-aware allocation**: Configurable memory placement with automatic fallback
- **Thread-safe**: A per-thread pseudostack (57,344 bytes fixed-point, 120,000 floating-point by default) enables concurrent usage with small task stacks
- **Full Opus API**: Encoding, decoding, and multistream functionality

## Supported Targets

| Target | Default | Notes |
| ------ | ------- | ----- |
| ESP32 | Fixed-point + Xtensa DSP | Fixed-point optional via menuconfig |
| ESP32-S3 | Floating-point + Xtensa DSP | Fixed-point optional via menuconfig |
| ESP32-C3 | Fixed-point | RISC-V architecture |
| ESP32-C6 | Fixed-point | RISC-V architecture |

## Configuration

```bash
idf.py menuconfig
# Navigate to: Component config → Opus Audio Codec
```

### Memory Allocation

- **Allocation mode**: Thread-safe pseudostack (default), non-threadsafe pseudostack, or alloca
- **Pseudostack size**: 16,384-240,000 bytes (24,576 minimum in floating point); default 57,344 fixed-point, 120,000 floating-point. See [Pseudostack Sizing](#pseudostack-sizing)

### Memory Placement

Each memory type can be configured independently with four placement options:

- **Prefer PSRAM** (default): Try PSRAM first, fall back to internal RAM
- **Prefer internal RAM**: Better performance, falls back to PSRAM
- **PSRAM only / Internal only**: Strict placement, fails if unavailable

| Memory Type | Size | Notes |
| ----------- | ---- | ----- |
| State | ~15-50KB per instance | Encoder/decoder state |
| Pseudostack | 16,384-120,000 bytes per thread | Working memory, heavily accessed during encode/decode |
| OggOpus buffers | 1-61KB | Ogg demuxer (most packets use zero-copy) |

### Recommended ESP32-S3 Settings

For best performance (if your chip supports these options):

```ini
# PSRAM
CONFIG_SPIRAM=y
CONFIG_SPIRAM_MODE_OCT=y
CONFIG_SPIRAM_USE_CAPS_ALLOC=y
CONFIG_SPIRAM_SPEED_80M=y

# Cache
CONFIG_ESP32S3_DATA_CACHE_64KB=y
CONFIG_ESP32S3_DATA_CACHE_LINE_64B=y
CONFIG_ESP32S3_INSTRUCTION_CACHE_32KB=y
```

## Usage Example

### Basic Decoding

```c
#include "opus.h"
#include "esp_log.h"

static const char *TAG = "opus_example";

void opus_decode_example(const uint8_t *opus_data, int opus_bytes) {
    int error;

    // Create decoder (48kHz, stereo)
    OpusDecoder *decoder = opus_decoder_create(48000, 2, &error);
    if (error != OPUS_OK) {
        ESP_LOGE(TAG, "Failed to create decoder: %s", opus_strerror(error));
        return;
    }

    // Decode frame
    int16_t pcm[960 * 2]; // 20ms @ 48kHz, stereo
    int samples = opus_decode(decoder, opus_data, opus_bytes, pcm, 960, 0);

    if (samples < 0) {
        ESP_LOGE(TAG, "Decode error: %s", opus_strerror(samples));
    } else {
        ESP_LOGI(TAG, "Decoded %d samples", samples);
        // Process PCM audio...
    }

    opus_decoder_destroy(decoder);
}
```

### Basic Encoding

```c
#include "opus.h"
#include "esp_log.h"

static const char *TAG = "opus_example";

void opus_encode_example(const int16_t *pcm_data, int frame_size) {
    int error;

    // Create encoder (48kHz, stereo)
    OpusEncoder *encoder = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &error);
    if (error != OPUS_OK) {
        ESP_LOGE(TAG, "Failed to create encoder: %s", opus_strerror(error));
        return;
    }

    // Set bitrate (e.g., 128 kbps)
    opus_encoder_ctl(encoder, OPUS_SET_BITRATE(128000));

    // Encode frame
    uint8_t opus_data[4000]; // Maximum packet size
    int bytes = opus_encode(encoder, pcm_data, frame_size, opus_data, sizeof(opus_data));

    if (bytes < 0) {
        ESP_LOGE(TAG, "Encode error: %s", opus_strerror(bytes));
    } else {
        ESP_LOGI(TAG, "Encoded %d bytes", bytes);
        // Transmit or store opus_data...
    }

    opus_encoder_destroy(encoder);
}
```

See the [encode benchmark example](examples/encode_benchmark) for a complete working example along with performance data across different complexity levels and bitrates.

### Ogg Opus Decoding (C++)

The `OggOpusDecoder` is a portable C++ wrapper that works on any platform, not just ESP32. It builds against this component's patched Opus (the partial-output path uses `opus_decode_single_frame()`, added by `patches/diffs/opus_decode_single_frame.patch`) and provides efficient streaming decode with zero-copy optimization via [micro-ogg-demuxer](https://github.com/esphome-libs/micro-ogg-demuxer).

```cpp
#include "micro_opus/ogg_opus_decoder.h"

// Create decoder
micro_opus::OggOpusDecoder decoder;

// Allocate output buffer (int16_t for 16-bit PCM samples)
int16_t pcm_buffer[960 * 2];  // 20ms @ 48kHz stereo

// Decode loop; keep calling while output is pending, even after the input runs out
while (have_input_data || decoder.get_pending_samples() > 0) {
    size_t bytes_consumed, samples_decoded;

    micro_opus::OggOpusResult result = decoder.decode(
        input_ptr, input_len,
        reinterpret_cast<uint8_t*>(pcm_buffer), sizeof(pcm_buffer),
        bytes_consumed, samples_decoded
    );

    // Stop on any error: some (an invalid or rejected stream, a too-small output buffer, or a
    // packet in flight missing from the input) consume no input, so retrying the same call would
    // repeat forever
    if (result != micro_opus::OGG_OPUS_OK) {
        // Handle the error
        break;
    }

    if (samples_decoded > 0) {
        // Process decoded PCM samples (int16_t)
        // Send to I2S DAC, save to file, etc.
    }

    // Advance input pointer
    input_ptr += bytes_consumed;
    input_len -= bytes_consumed;
}

// Get stream info
uint32_t sample_rate = decoder.get_sample_rate();
uint8_t channels = decoder.get_channels();
```

See the [decode benchmark example](examples/decode_benchmark) for a complete working example.

### Output Buffer Size

For mono and stereo streams (channel mapping family 0), the contract is: pass an output buffer of at least 20 ms on every `decode()` call, and advance your input by `bytes_consumed`. That always works, with no heap allocation or extra stack for output: only the decoder state, the pseudostack and, for `OggOpusDecoder`, the demuxer's buffer (which grows for a packet split across pages or input chunks) are allocated. 20 ms is `sample_rate / 50 * channels * 2` bytes at the decoder's output rate and channel count: 3,840 bytes at 48 kHz stereo, 320 bytes at 8 kHz mono. A smaller buffer gets `OUTPUT_BUFFER_TOO_SMALL` and consumes nothing. Before `OggOpusDecoder` has read the OpusHead the channel count is unknown, so use 20 ms of stereo at the output rate (3,840 bytes at 48 kHz), which always works; calls that only parse headers take any buffer.

A packet that fits the buffer is decoded in one call. A longer one (40, 60 or up to 120 ms) is decoded in units of at most 20 ms, straight into your buffer: an Opus frame of 20 ms or less, or a 20 ms part of a 40 or 60 ms SILK frame (decoded 20 ms at a time by `opus_decode_single_frame_part()`, from `patches/diffs/opus_decode_single_frame_part.patch`). Each call decodes whole units while the next one fits the room left and never splits a unit; the rest of the packet is decoded on the following calls. Neither decoder copies the packet, so its bytes must still be there on those calls:

- `OggOpusDecoder`: pass all of your unconsumed input on every call, as always. A packet in flight that was read straight from your input stays unconsumed (`bytes_consumed` stops at its start) until it is fully decoded, so the next calls get it again. Passing at least what you passed before, less `bytes_consumed`, always does; a prefix shorter than the packet doesn't. A call that needs those bytes and doesn't get them (too few, or another TOC byte at the start) returns `OGG_OPUS_INPUT_INVALID` without consuming anything, and the packet stays in flight. Only the length and the TOC byte are checked.
- `OpusPacketDecoder`: pass the same packet again until `bytes_consumed` is nonzero. It may move between calls, but its bytes must not change. Once it is consumed nothing of it is pending. `conceal_loss()` works the same way: a concealment longer than the buffer is output 20 ms at a time, and `decode(nullptr, 0, ...)` outputs the rest.

Keep calling until `get_pending_samples()` (`get_pending_bytes()` on `OpusPacketDecoder`) is 0, including after your input runs out, or the end of the stream is lost.

`OggOpusDecoder` applies pre-skip and end trimming to each call's output. A call whose decoded audio is all pre-skip keeps decoding the packet into the same buffer, so a call returns no samples only when nothing is left to show. Once the visible part of the stream's last packet is out, the end-trimmed rest is not decoded. A packet the stream rejects (an invalid granule position, say) is still decoded to its end, into your output buffer, so the decoder history stays the stream's; then the call returns the error. The output buffer's contents are unspecified after any error.

Floating-point builds with a pseudostack below 69,632 bytes, or in alloca mode, decode every packet one unit at a time, even one that fits (see [Pseudostack Sizing](#pseudostack-sizing)). In floating-point builds a packet decoded one unit at a time is soft-clipped per unit, so audio exceeding full scale can differ slightly from a whole-packet decode; otherwise the output is byte-identical whatever the buffer size.

Multistream streams (more than two channels, or any channel mapping family other than 0) are the exception: they decode whole packets, so the buffer must hold the whole packet. Size it for 120 ms of every channel (`sample_rate * 3 / 25 * get_channels() * 2` bytes, 69,120 at 48 kHz 5.1) once the OpusHead is read, before the first audio. A packet that doesn't fit is consumed and dropped with `OGG_OPUS_OUTPUT_BUFFER_TOO_SMALL`, and `get_required_output_buffer_size()` then gives the size it needed; growing the buffer and calling again doesn't bring that packet back.

## Memory Usage

**PSRAM is strongly recommended.** Without it, multi-threaded usage may exhaust internal RAM.

| Allocation | Size | Notes |
| ---------- | ---- | ----- |
| Pseudostack | 57,344 bytes (fixed-point) / 120,000 (floating-point) per thread by default | Working memory during encode/decode; see [Pseudostack Sizing](#pseudostack-sizing) |
| Encoder/decoder state | ~15-50KB per instance | Plus shared tables |
| Task stack | ~4KB beyond the task's own use | ~20KB for a floating-point encoder that uses SILK or hybrid mode |
| Output buffer | 20 ms of audio (3,840 bytes at 48 kHz stereo) | Yours; the minimum for mono and stereo streams. Longer packets are decoded across several calls from the input you pass again, never from a copy (see [Output Buffer Size](#output-buffer-size)) |

Both decoders allocate on first use and keep their memory until destroyed. `reset()` reuses it for the next stream, even one with a different channel count or layout, so decoding another stream of the same kind allocates nothing; memory grows only when a stream needs more than any before it, and then stays at that size (a stream with many multistream channels keeps its larger state after `reset()`). Destroy the decoder to free it.

### Pseudostack Sizing

`CONFIG_OPUS_PSEUDOSTACK_SIZE` sets the pseudostack. These sizes are the measured peak plus about 10% headroom, on any ESP32 chip, and cover every sample rate, complexity, bitrate, FEC setting and packet loss:

| Use | Fixed-point | Floating-point |
| --- | ----------- | -------------- |
| Decode to mono output | 16384 | 24576 |
| Decode to mono or stereo output | 16384 | 28672 |
| Decode a whole 120 ms packet in one call (the fast path, below) | 16384 | 69632 |
| Decode through the multistream API | 40960 | 69632 |
| Encode mono, frames of 20 ms or less | 32768 | 36864 |
| Encode stereo, frames of 20 ms or less | 49152 | 61440 |
| Encode anything (120 ms frames, 48 kHz stereo) | 57344 | 120000 |
| Encode through the multistream API, frames of 20 ms or less | 53248 | 61440 |
| Encode through the multistream API, any frames | 81920 | 120000 |

- Encoding and decoding on the same thread share one pseudostack: size it for the larger of the two, not their sum. Each thread that calls Opus gets its own.
- The defaults (57344 fixed-point, 120000 floating-point) cover every row except fixed-point multistream encoding with frames over 20 ms.
- Both decoders decode channel mapping family 0 streams (mono and stereo) through `OpusPacketDecoder`, which has two paths. Other streams, mono and stereo ones included, go through the multistream API and need its row, in alloca mode too. When a packet fits the output buffer, its fast path decodes it in one Opus call; it is used in fixed point always, and in floating point only with a pseudostack of at least the fast-path row (69632). Alloca mode has no pseudostack to compare, so floating point there never takes the fast path, and the decode rows size the task stack for family 0 streams. Otherwise, and whenever the packet doesn't fit, it decodes one unit of at most 20 ms at a time (an Opus frame, or a 20 ms part of a 40 or 60 ms SILK frame), straight into the output buffer. In floating point that keeps decoding to what a 20 ms frame needs, so the decode rows above hold whatever the size of the output buffer. Audio beyond full scale can then differ slightly from a whole-packet decode, as each unit is soft-clipped on its own.
- 24576 is the smallest floating-point size and only decodes to mono output: stereo output at 48 kHz needs 28672. It is too small for any encoding.
- Opus does not bounds-check the pseudostack: too small a size corrupts memory instead of failing.
- Failing to allocate the pseudostack is reported, not a crash. It is allocated by the first libopus call on a thread that needs it, such as an encode or decode (once per process in non-threadsafe mode). If that fails, `OggOpusDecoder` and `OpusPacketDecoder` return their `ALLOCATION_FAILED` result without consuming input, and libopus calls return `OPUS_ALLOC_FAIL` with the encoder or decoder unchanged, so the same call can be retried. `opus_ensure_pseudostack()` (a microOpus addition to `opus.h`) allocates it up front for the calling thread.
- `OggOpusDecoder` guards the multistream row. A stream whose channel mapping family is not 0 decodes through the multistream API, even a mono or stereo one. With a pseudostack below that row's size, `decode()` rejects such a stream at its OpusHead with `OGG_OPUS_INPUT_INVALID`, before any audio, and keeps returning that error without consuming input until `reset()`. Family 0 mono and stereo streams are unaffected, so 16384 (fixed-point) decodes them and safely refuses the rest. The alloca mode has no pseudostack and is not checked. Direct calls to the libopus multistream API are not guarded.

### Thread-Safe Architecture

The default thread-safe pseudostack mode provides:

- Per-thread isolation via pthread thread-local storage (TLS)
- Automatic cleanup when threads exit
- C11 `_Thread_local` caching for near-zero overhead (<0.1% vs non-threadsafe mode)

See [examples/decode_benchmark](examples/decode_benchmark) for multi-threaded usage with tasks pinned to different cores.

### Symbol Prefix

Other components built from libopus, such as Espressif's `esp_audio_codec`, export the same names, and a firmware holding both would not link (against `esp_audio_codec` 2.7.0, about 300 symbols collide, depending on the configuration). microOpus renames every external symbol of its libopus build to `mopus_*` in the preprocessor, so it links beside them. Map files, backtraces and `nm` show the `mopus_` names.

- The public API (`patches/opus_symbol_prefix.h`) comes in through the staged `opus_types.h`, so code that includes `opus.h` (or any other libopus header) calls `opus_encode()`, `opus_decode()` and the rest by their documented names and needs no change.
- Internal names (`patches/opus_symbol_prefix_internal.h`) are renamed only inside the library and never reach your code.
- Code that declares a public libopus function itself instead of including its header has to include `opus_symbol_prefix.h` first. Anything that names a libopus symbol outside C, such as `-Wl,--wrap=opus_decode` or a linker script, needs the `mopus_` name.
- Internal symbols, such as the pseudostack's `global_stack` and `_opus_alloc_and_register_pseudostack()`, are not part of the API, and a declaration of one outside the library no longer links. To allocate a thread's pseudostack ahead of time, call `opus_ensure_pseudostack()`.
- The prefix covers what Kconfig and the host build can enable. libopus's `CUSTOM_MODES` and its `dnn/` features (DRED, OSCE, deep PLC) would add unprefixed names.

## Performance

ESP32-S3 @ 240MHz, 48kHz stereo, overall CPU load (dual-core):

- CELT decode: ~6% CPU (floating-point) / ~7% CPU (fixed-point)
- SILK decode: ~2% CPU (floating-point) / ~2% CPU (fixed-point)

Performance varies with bitrate, complexity, sample rate, and cache configuration.

### Fixed-Point vs Floating-Point

**Decoding**: CELT (stereo music) takes roughly 4x as much CPU as SILK (mono speech) to decode. ESP32-S3 defaults to floating-point, which takes ~22% less time for CELT with a single decode task and 1-8% less with several. SILK takes the same time in both. Fixed-point needs a smaller [pseudostack](#pseudostack-sizing).

**Encoding**: Fixed-point is strongly recommended for encoding on ESP32-S3. SILK encoding with floating-point is 5-7x slower than fixed-point and, above 10 kbit/s, fails to achieve real-time even at the lowest complexity. CELT encoding ranges from slightly faster to ~40% slower with floating-point, depending on complexity and bitrate. See the [encode benchmark](examples/encode_benchmark) for detailed performance comparisons.

## Xtensa DSP Instructions

ESP32 (LX6) and ESP32-S3 (LX7) use these DSP instructions to speed up decoding:

| Instruction | Purpose |
| ----------- | ------- |
| MULSH | High 32 bits of 64-bit multiply |
| CLAMPS | Saturate to N bits |
| MULA | 16-bit multiply-accumulate |
| NSAU | Count leading zeros |
| ROUND.S | Round float to integer |

Automatically enabled for ESP32 and ESP32-S3 builds (`CONFIG_OPUS_ENABLE_XTENSA_OPTIMIZATIONS`). Time saved compared with the generic C code:

| Build | CELT | SILK |
| ----- | ---- | ---- |
| ESP32-S3, floating-point | 45% | 31-32% |
| ESP32-S3, fixed-point | 23-25% | 31-32% |
| ESP32, fixed-point | 16% | 26-29% |

## Testing

A host-based CTest suite lives in [`tests/`](tests/): unit tests for the wrapper and parser code,
plus `opus_compare` conformance against the official RFC 8251 vectors. See
[tests/README.md](tests/README.md) for details.

```bash
cmake -B tests/build -DENABLE_SANITIZERS=ON tests
cmake --build tests/build
ctest --test-dir tests/build --output-on-failure
```

An on-target conformance suite in [`tests/qemu/`](tests/qemu/) runs the same RFC 8251 vectors on an
emulated ESP32-S3 under `qemu-system-xtensa` to exercise the Xtensa LX7 assembly that the host suite
cannot compile. See [tests/qemu/README.md](tests/qemu/README.md).

Output buffers smaller than a packet have their own checks, which require output byte-identical to
a whole-packet decode: `test_min_output_buffer` (an app loop with exactly 20 ms per call),
`test_partial_output`, `conformance_vectors_partial`, and an end-to-end script over real `.opus`
files:

```bash
python3 host_examples/opus_to_wav/test_partial_output.py --decoder build/opus_to_wav
```

## License

This project uses a dual-license structure:

- **microOpus wrapper code** (examples, OggOpusDecoder, host tools): [Apache License 2.0](LICENSE)
- **Opus library** (upstream submodule in `lib/opus/`): BSD-style license - see [lib/opus/COPYING](lib/opus/COPYING)
- **Patches** (in `patches/`): BSD-style license to match upstream Opus

The patches maintain BSD licensing for compatibility with the upstream Opus project, allowing potential contribution back to the main repository.

## Links

- [Opus Official Site](https://opus-codec.org/)
- [Opus Documentation](https://opus-codec.org/docs/)
- [ESP-IDF pthread Thread Local Storage](https://docs.espressif.com/projects/esp-idf/en/latest/esp32/api-reference/system/pthread.html#thread-local-storage)
