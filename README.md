# microOpus - Embedded Opus Wrapper

[![CI](https://github.com/esphome-libs/micro-opus/actions/workflows/ci.yml/badge.svg)](https://github.com/esphome-libs/micro-opus/actions/workflows/ci.yml)
[![Component Registry](https://components.espressif.com/components/esphome/micro-opus/badge.svg)](https://components.espressif.com/components/esphome/micro-opus)

An embedded-focused wrapper for the Opus audio codec. Designed as an ESP-IDF component with PSRAM support and Xtensa DSP optimizations for ESP32/ESP32-S3.

[![A project from the Open Home Foundation](https://www.openhomefoundation.org/badges/ohf-project.png)](https://www.openhomefoundation.org/)

## Features

- **Ogg Opus container support**: C++ streaming decoder with zero-copy optimization
- **Small output buffers**: Any output buffer of at least one frame (4 bytes for 16-bit stereo) works; larger packets are output across several calls. See [Small Output Buffers](#small-output-buffers)
- **Xtensa DSP optimizations**: ~17-25% faster decoding on ESP32/ESP32-S3 (see [DSP Instructions](#xtensa-dsp-instructions))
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

### Small Output Buffers

Both decoders accept an output buffer smaller than a packet, down to one frame (`channels * 2` bytes). If a packet does not fit, `decode()` writes the whole units that fit (see below) and keeps the rest pending, and the following calls output more of it. Neither decoder copies the packet, so its bytes must still be there on those calls:

- `OggOpusDecoder`: pass all of your unconsumed input on every call, as always. A packet in flight that was read straight from your input stays unconsumed (`bytes_consumed` stops at its start) until it is fully decoded, so the next calls get it again. Passing at least what you passed before, less `bytes_consumed`, always does; a prefix shorter than the packet doesn't. A call that needs those bytes and doesn't get them (too few, or another TOC byte at the start) returns `OGG_OPUS_INPUT_INVALID` without consuming anything, and the packet stays in flight. Only the length and the TOC byte are checked.
- `OpusPacketDecoder`: pass the same packet again until `bytes_consumed` is nonzero. It may move between calls, but its bytes must not change. Output still pending after that (the last unit, held) needs no input.

Keep calling until `get_pending_samples()` (`get_pending_bytes()` on `OpusPacketDecoder`) is 0, including after your input runs out, or the end of the stream is lost. Once nothing of a packet is left to decode, `nullptr` with an input length of 0 drains the rest.

A buffer that holds a whole packet costs nothing extra. That holds in floating-point builds with a pseudostack below 69,632 bytes or in alloca mode too, which decode one Opus frame at a time (see [Pseudostack Sizing](#pseudostack-sizing)), reading every frame straight from the input. Otherwise the decoder works in units of at most 20 ms: an Opus frame of 20 ms or less, or a 20 ms part of a 40 or 60 ms SILK frame (decoded 20 ms at a time by `opus_decode_single_frame_part()`, from `patches/diffs/opus_decode_single_frame_part.patch`). A call writes whole units and stops at the first one that doesn't fit the space left, which stays unused; the next call starts with that unit. Only a buffer smaller than a unit takes part of one, through a holding buffer of one unit, at most 20 ms (3,840 bytes at 48 kHz stereo); such a buffer is then filled on every call except near a packet's end: the call that writes its last bytes, and for concealment, whose last unit can be shorter, the call before it when the buffer holds that last unit. So a buffer of at least 20 ms at your output rate and channel count never allocates it while decoding. The holding buffer is allocated (or grown) only by a call that has written nothing yet; if that fails, the call returns the allocation error, decodes nothing, and leaves the packet in flight: retry the call (or, on `OpusPacketDecoder`, give the packet up with `drop_pending()`). Units left for later calls are decoded from the packet you pass again, never from a copy. If you fill one buffer with several `OpusPacketDecoder::decode()` calls, check `should_stop_filling()` before each call after the first, so together they follow the same rule. With `OggOpusDecoder`, the tail that end trimming cuts from a stream's last packet (or all of that packet, when none of it is shown) is decoded only as far as the packet's first decode reaches, before the trimming is known; the rest of the tail is dropped undecoded, never through the holding buffer, while the visible part decodes as usual. Only the rest of a packet the stream rejects (an invalid granule position) is still decoded and dropped, to keep the decoder history. That goes through a 256-byte scratch buffer, and so, for any unit over 256 bytes, through the holding buffer, which it can allocate even when your buffer is 20 ms or more.

Multistream streams (more than two channels, or any channel mapping family other than 0) still need a buffer of `get_required_output_buffer_size()` bytes. In floating-point builds, a packet decoded one unit at a time is soft-clipped per unit (each Opus frame, or each 20 ms part of a 40 or 60 ms SILK frame), so audio exceeding full scale can differ from a whole-packet decode.

## Memory Usage

**PSRAM is strongly recommended.** Without it, multi-threaded usage may exhaust internal RAM.

| Allocation | Size | Notes |
| ---------- | ---- | ----- |
| Pseudostack | 57,344 bytes (fixed-point) / 120,000 (floating-point) per thread by default | Working memory during encode/decode; see [Pseudostack Sizing](#pseudostack-sizing) |
| Encoder/decoder state | ~15-50KB per instance | Plus shared tables |
| Task stack | ~4KB beyond the task's own use | ~20KB for a floating-point encoder that uses SILK or hybrid mode |
| Pending output | Up to 20 ms of audio | The unit (an Opus frame, or a 20 ms part of a 40 or 60 ms SILK frame) when the output buffer is smaller than it. A buffer of at least 20 ms never needs it while decoding; `OggOpusDecoder` can still allocate it to discard the rest of a packet the stream rejects. Packets are never copied: the rest of a packet is decoded from the input you pass again (see [Small Output Buffers](#small-output-buffers)) |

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

## Performance

ESP32-S3 @ 240MHz, 48kHz stereo, overall CPU load (dual-core):

- CELT decode: ~8% CPU (floating-point) / ~9% CPU (fixed-point)
- SILK decode: ~2% CPU (floating-point) / ~2% CPU (fixed-point)

Performance varies with bitrate, complexity, sample rate, and cache configuration.

### Fixed-Point vs Floating-Point

**Decoding**: CELT (music) takes roughly 4x more CPU than SILK (speech) to decode. ESP32-S3 defaults to floating-point, which is ~9% faster for CELT with a single decode task. However, fixed-point is ~22% faster for SILK. With multiple concurrent decode tasks, fixed-point becomes faster for CELT as well due to FPU contention. Consider fixed-point mode for speech-only applications or when running multiple concurrent decoders.

**Encoding**: Fixed-point is strongly recommended for encoding on ESP32-S3. SILK encoding with floating-point is 4-6x slower than fixed-point and fails to achieve real-time at even the lowest complexity settings. CELT encoding is only ~10-40% slower with floating-point. See the [encode benchmark](examples/encode_benchmark) for detailed performance comparisons.

## Xtensa DSP Instructions

ESP32 (LX6) and ESP32-S3 (LX7) use these DSP instructions for ~17-25% faster decoding:

| Instruction | Purpose |
| ----------- | ------- |
| MULSH | High 32 bits of 64-bit multiply |
| CLAMPS | Saturate to N bits |
| NSAU | Count leading zeros |
| MULA.DD.* | Multiply-accumulate |
| ROUND.S | Round float to integer |

Automatically enabled for ESP32 and ESP32-S3 builds.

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

Small output buffers have their own checks, which require output byte-identical to a whole-packet
decode: `test_partial_output`, `test_holding_buffer`, `conformance_vectors_partial`, and an
end-to-end script over real `.opus` files:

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
