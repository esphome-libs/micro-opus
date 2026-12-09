# Pseudostack sizing measurements

Measured with the pseudostack probe in this directory on 2026-12-09: a 139,320-case host sweep
per arithmetic (fixed and float, through both `opus_encode()`/`opus_decode()` and the multistream
API), 7,560 decode cases through `OpusPacketDecoder`, and the 373-case `device` profile on an
ESP32 (rev 1.0), an ESP32-S3 (rev 0.2) and an ESP32-P4 (rev 1.3). All six device runs (three chips
x fixed/float) completed with every case passing; the ESP32 and ESP32-S3 agree byte for byte in
both arithmetics. The multistream cases and the 7,656-byte packet buffer were added after the
device runs and are host-only so far (the `spot` profile is the quick on-target check for them).
Numbers are the verified peak of the pseudostack pointer, in bytes (KB = 1024 bytes).

## How to read the numbers

- **Encode and decode share one pseudostack per thread**, and their calls never nest. A thread that
  does both needs the larger of the two, not the sum.
- **`THREADSAFE_PSEUDOSTACK` allocates one buffer per thread that calls Opus**, so two threads
  (an encoder task and a decoder task) cost twice the size.
- **The chip doesn't matter; the arithmetic does.** The ESP32, S3 and P4 agree byte for byte, apart
  from a few Xtensa-only cases (up to 1.6 KB, never at a peak) and 32-bit pointers saving about
  0.4 KB at 80-120 ms. The 64-bit host is the upper bound. Fixed vs float is the big split.
- **Margin:** the suggestions add about 10%. Longer audio (8 s instead of 2 s) never raised a
  fixed-point peak and raised float ones by at most 1.06 KB, and the Xtensa differences are at most
  1.6 KB, so 10% covers both.

## Fixed point (default on ESP32 and ESP32-P4, and the host library)

| Use | Measured peak | Suggested `CONFIG_OPUS_PSEUDOSTACK_SIZE` |
|---|---|---|
| Decode only, any stream, rate, channels, PLC, FEC, buffer size | 14,372 | **16,384** (16 KiB) |
| Encode mono, frames <= 20 ms | 28,368 | **32,768** (32 KiB) |
| Encode stereo, frames <= 20 ms | 42,300 | **49,152** (48 KiB) |
| Encode anything (up to 120 ms, stereo, 48 kHz) | 50,980 | **57,344** (56 KiB) |
| Decode through the multistream API | 36,964 | **40,960** (40 KiB) |
| Encode through the multistream API, frames <= 20 ms | 46,308 | **53,248** (52 KiB) |
| Encode through the multistream API, any frames | 74,188 | **81,920** (80 KiB) |

Decode is flat: about 6 KB for 2.5-5 ms packets, 13.6-14.0 KB from 20 ms up, whatever the output
rate, channels or buffer size. Encode grows with frame length and sample rate. Stereo stops
growing at 40 ms (longer frames are encoded as 20/40 ms pieces). Complexity 0 to 10 adds about 5 KB.

## Floating point (default on ESP32-S3)

| Use | Measured peak | Suggested size |
|---|---|---|
| Decode via `OpusPacketDecoder`/`OggOpusDecoder` with a <= 20 ms output buffer | 29,012 | **32,768** (32 KiB) |
| Decode, <= 20 ms packets, any buffer | 21,668 | **24,576** (24 KiB) |
| Decode, any packet, buffer that holds the whole packet | 60,384 | **69,632** (68 KiB) |
| Encode mono, frames <= 20 ms | 33,168 | **36,864** (36 KiB) |
| Encode stereo, frames <= 20 ms | 55,068 | **61,440** (60 KiB) |
| Encode anything (up to 120 ms, stereo, 48 kHz) | 107,992 | **120,000** (current default, 11% over) |
| Decode through the multistream API | 60,068 | **69,632** (68 KiB) |
| Encode through the multistream API, frames <= 20 ms | 55,236 | **61,440** (60 KiB) |
| Encode through the multistream API, any frames | 108,160 | **120,000** |

Float costs more because `opus_encode()` and `opus_decode()` take int16 PCM and make a float copy
of everything they handle on the pseudostack: the whole input frame, or the whole decoded
packet. That copy grows linearly with duration x rate x channels (120 ms of 48 kHz stereo is
45 KB). Two ways to avoid most of it:

- **Decoding:** give the wrapper an output buffer of 20 ms or less. It then decodes one Opus frame
  at a time (and conceals in 20 ms units too). The ceiling becomes a 60 ms SILK frame, which
  can't be split: 29 KB instead of 60 KB. Splitting a packet soft-clips each frame separately,
  so audio beyond full scale can differ slightly from a whole-packet decode.
- **Encoding:** use frames of 20 ms or less: 55 KB stereo instead of 108 KB.

## Two inputs that change the encoder's peak

- **The packet buffer.** For frames over 20 ms, `opus_encode()` puts a buffer sized from
  `max_data_bytes` on the pseudostack, up to libopus's cap of 1276 x 6 = 7,656 bytes. The
  figures above pass that cap; a 4,000-byte buffer needs up to 3,656 bytes less.
- **The multistream API.** `opus_multistream_encode()` adds its own `2 x frame_size` buffer, and
  `opus_multistream_decode()` a decoded-frame buffer, on top of the per-stream codec. In fixed
  point that matters: a stereo stream with 120 ms frames needs 74 KB to encode and 37 KB to
  decode. In float it stays inside the plain API's figures, because the multistream path skips
  the int16-to-float copy.

## Native task stack (on top of the pseudostack)

Measured per libopus call on all three chips:

| Path | Fixed | Float |
|---|---|---|
| Decode (any) | <= 2.9 KB | <= 3.6 KB |
| Encode, CELT only (`RESTRICTED_LOWDELAY`, music bitrates) | <= 3.3 KB | <= 3.8 KB |
| Encode, SILK or hybrid (VoIP, speech bitrates, or auto mode) | <= 3.3 KB | **<= 19.1 KB** |

So a task calling Opus needs about 4 KB of stack beyond its own, except a float encoder that
can use SILK, which needs about 20 KB. The float SILK encoder keeps large structures on the C
stack.

## Heap (opus_alloc, not pseudostack)

| State | Fixed | Float |
|---|---|---|
| Encoder, mono / stereo | 15.2 / 29.8 KB | 31.6 / 48.6 KB |
| Decoder, mono / stereo | 18.3 / 27.1 KB | 18.4 / 27.2 KB |

## Where this is applied

The README's Pseudostack Sizing section carries the tables above, and the Kconfig help for
`OPUS_PSEUDOSTACK_SIZE` points to it. The default follows the arithmetic: 57,344 in fixed point (12% over every
configuration except multistream encoding with frames over 20 ms) and 120,000 in floating point
(11% over the float worst case, multistream included). The minimum is 16,384 in fixed point
(decodes any stream) and 24,576 in floating point (decodes 20 ms packets).

## Not covered

- Streams with more than 2 channels, `ENABLE_RES24`, and the float/24-bit APIs
  (`opus_encode_float`, `opus_decode_float`). The float APIs skip the int16 copy, so they need
  less in float builds.
- DRED, OSCE and deep PLC (not compiled into the component).
