# microOpus tests

Host-side test suite for microOpus. It builds the library as a host (fixed-point) static library and
runs two kinds of tests through CTest:

- **`unit/`** holds focused tests of the wrapper and parser code: the `OpusPacketDecoder` and
  `OggOpusDecoder` wrappers and the RFC 7845 header parser.
- **`conformance/`** validates our patched libopus by decoding the official Opus test vectors with
  our decoder and comparing each result against the reference decode with upstream `opus_compare`.

A third suite, **`qemu/`**, runs the same conformance vectors on an emulated ESP32-S3 under
`qemu-system-xtensa` to validate the Xtensa assembly optimizations that this host suite cannot
compile. It is a standalone ESP-IDF firmware project, not a CTest target; see
[`qemu/README.md`](qemu/README.md).

## Running

The default build is optimized (`Release`) and runs the whole suite, conformance included:

```bash
# From the repo root
cmake -B tests/build tests
cmake --build tests/build
ctest --test-dir tests/build --output-on-failure
```

For a memory-safety pass, build the **unit tests** with sanitizers in a separate directory and run
only those. Sanitizer builds are unoptimized on purpose (so ASan/UBSan see un-elided code), which
makes the conformance vectors very slow. The decoder is already exercised under ASan by the unit
tests, so keep conformance in the optimized build above. This mirrors CI, which runs the two in
separate jobs:

```bash
cmake -B tests/build-asan -DENABLE_SANITIZERS=ON tests
cmake --build tests/build-asan
ctest --test-dir tests/build-asan -L unit --output-on-failure
```

Filter by label (against the optimized build):

```bash
ctest --test-dir tests/build -L unit          # fast wrapper/parser tests
ctest --test-dir tests/build -L conformance   # opus_compare vector validation
```

## Conformance test vectors

The conformance test needs the official RFC 8251 test vectors (the updated Opus decoder-conformance
set), which are not committed (they are large and external). Download them once:

```bash
tests/fetch_vectors.sh           # installs testvector*.bit/.dec into tests/vectors/
```

Until they are present, `conformance_vectors` and `conformance_vectors_partial` report **Skipped**
rather than failing. The fetch script pulls the RFC 8251 set by default; override the source with
`OPUS_VECTORS_URL`.

## Fixtures

`data/` holds small synthetic Ogg Opus files, one per way a packet can be split (CELT with 1, 3 and
6 frames per packet, SILK 60 ms frames, mixed SILK/hybrid), used by
`host_examples/opus_to_wav/test_partial_output.py`. They are committed;
`generate_test_data.sh` (ffmpeg and opusenc) regenerates them byte for byte.

## Tests

| Test | Exercises |
|---|---|
| `test_opus_header` | `src/opus_header.cpp`: OpusHead/OpusTags parsing, mapping families, every error path |
| `test_raw_packet` | `OpusPacketDecoder`: encode/decode round-trip, the 20 ms output minimum (`OUTPUT_BUFFER_TOO_SMALL` below it, consuming nothing), PLC, reset |
| `test_silent_channels` | `OggOpusDecoder`: channel mapping family 1 with a silent channel (value 255) |
| `test_chunked` | `OggOpusDecoder`: reassembling a real multi-page stream fed 64 bytes at a time |
| `test_min_output_buffer`, `_float` | Both decoders through an app loop with exactly 20 ms of output per call, byte-identical to a whole-packet libopus decode: every output rate (8 to 48 kHz), mono and stereo output, 2.5, 5, 10 and 20 ms CELT, 10 and 20 ms hybrid, and 40 and 60 ms SILK (multi-frame packets up to 120 ms), each packet padded to its own length. `OpusPacketDecoder` takes the expected number of calls (whole units while the next fits, never one split) and drains concealment in 20 ms steps; `OggOpusDecoder` covers pre-skip inside one packet and across several, end trimming, a fully hidden last packet, and whole and 61-byte chunked input (zero-copy and demuxer-buffer paths), plus other buffer sizes. No call returns nothing while something is pending, and neither the decoders' allocator nor the pseudostack allocates after the decoder state exists (`MICRO_OPUS_TEST_HOOKS`, armed from the first audio packet; plain `malloc`/`new` is not tracked). Also: below 20 ms is refused consuming nothing; a rejected packet (bad granule) is decoded to its end so the following audio matches, including a 40/60 ms SILK packet rejected partway; and end trimming inside a 40/60 ms SILK frame stops decoding, after which `reset()` and another SILK stream decode as on a fresh decoder |
| `test_partial_output` | Both decoders: output buffers of 20 ms and up that are smaller than a packet match a whole-packet decode byte for byte. `OpusPacketDecoder` takes a packet passed again, also from another address, refuses no packet, another length or another TOC while units are left, ignores a new packet while only concealment is pending, refuses `conceal_loss()` while units are left, consumes a dropped (corrupt) packet, and refuses a buffer below 20 ms; `OggOpusDecoder` leaves a packet in flight unconsumed in the input (decoding from fresh, scrambled-after-use input copies), refuses a call without it, with too few bytes or with another TOC (consuming nothing), keeps a packet assembled from small input chunks itself (drained with no input), ends exactly at a trimmed end on a buffer boundary, and matches with random input reads and output sizes |
| `test_reset` | Both decoders: reused across `reset()` (formats, layouts, mid-packet), each stream matches a new decoder |
| `test_alloc_retry` | `OggOpusDecoder`: a failed multistream state allocation (injected in the allocator via `MICRO_OPUS_TEST_HOOKS`) is retried with no input lost, including growing to a larger layout after `reset()`, and matches a decoder that never failed; a reused layout allocates nothing. `OpusPacketDecoder`: a multi-frame packet split across calls (five frames, then one), passed again each call, allocates nothing and matches a whole-packet buffer |
| `test_scratch_alloc`, `_float` | A failed pseudostack allocation (injected in `opus_alloc_scratch` via `MICRO_OPUS_TEST_HOOKS`, on a fresh thread or with the global pseudostack freed) comes back as a retryable error: both decoders return `ALLOCATION_FAILED` without consuming input, including a packet in flight and a multistream stream, and every guarded libopus entry point (decode and encode in each format, single frame and part, multistream, projection, packet padding, repacketizer with extensions) returns `OPUS_ALLOC_FAIL` with its state unchanged, matching a twin that never failed, including a 60 ms SILK frame failing on its first part and on a continuation part; calls that need no pseudostack (unpad, repacketizing without extensions) never try. A concealment drained 20 ms at a time fails its drain on a fresh pseudostack with nothing written or lost, and the retry matches a decoder that never failed. Built in the configured allocation mode; in alloca mode nothing allocates |
| `test_multistream_guard`, `test_multistream_guard_small` | `OggOpusDecoder`: with a 16384-byte pseudostack (fixed point, libopus' overflow check on), a 5.1 stream and a mapping-family-1 stereo stream are rejected at OpusHead, decode nothing and stay rejected without consuming input; with the default they decode. Family 0 mono/stereo fixtures decode in both |
| `test_large_output_buffer`, `_float`, `_float_small`, `_float_mono` | `OpusPacketDecoder` and `OggOpusDecoder`: 120 ms CELT, SILK and hybrid packets (and a 120 ms concealment) into an output buffer that holds the whole packet, to mono and stereo output. The fixed-point and default floating-point builds take the whole-packet fast path and must match one `opus_decode()` per packet (under alloca, floating point decodes one frame at a time instead). Hardened floating-point builds (libopus' overflow check on) at 28672 bytes, and at 24576 for mono output only, must decode one unit (at most 20 ms) at a time without overflowing and match a 20 ms buffer decode |
| `test_decode_single_frame`, `_float` | The patched `opus_decode_single_frame()` matches `opus_decode()` on the equivalent code 0 packet (return value, PCM, final range, last duration) for SILK, hybrid and CELT frames into mono and stereo output, loud frames past full scale (float soft clipping), ignored frame-count bits, 0- and 1-byte frames, the 1275-byte limit, a too-small output buffer and bad arguments. `opus_decode_single_frame_part()` (40/60 ms SILK in 20 ms parts) matches it too, on every case and on an encoder-generated stream of forced mode switches including medium-band SILK, at every output rate (8 to 48 kHz), plus two spliced orders (CELT into SILK without redundancy, a SILK -> CELT hand-off into SILK); that stream through `OpusPacketDecoder` with 20 ms to 50 ms buffers, passing each packet again from a fresh copy scrambled after every call, matches a whole-packet buffer; corrupted split frames after CELT (bit flips and truncation, reaching rare SILK parse paths) match too; and the part API refuses out-of-order calls |
| `test_silk_int16_output` | The floating-point build's shortcut that writes plain SILK frames to a 16-bit caller without a trip through floating point (`silk_int16_output.patch`) is taken on plain SILK and matches the path it skips, rebuilt from `opus_decode_float()` and `opus_pcm_soft_clip()`: `opus_decode()` and the single-frame functions at every output rate, mono and stereo, over streams that switch between SILK, hybrid, CELT, mono and stereo and are loud enough to soft-clip into the next frame, with packet loss, concealment, FEC and gain changes |
| `test_silk_resampler` | SILK's interpolating resampler (`silk_resampler_phases.patch`), which filters one phase at a time, matches upstream's filter exactly from 8, 12 and 16 kHz to every output rate that needs it, over noise, full-scale signals and impulses in blocks of different lengths. The QEMU firmware runs the same check on the Xtensa build |
| `test_move_bytes` | `opus_move_bytes()` (`patches/move_bytes.c`), which replaces `memmove()` in libopus on Xtensa, matches `memmove()` for sizes up to 4832 bytes, distances up to 1300 and every alignment, moving up and down. Only the sanitizer build catches a `memcpy()` of overlapping bytes, since a host `memcpy()` usually copies them correctly |
| `conformance_vectors` | Patched libopus: official vectors decoded by us vs reference decodes (`opus_compare`) |
| `conformance_vectors_partial` | The same vectors through a 20 ms output buffer (the minimum), byte-compared with a whole-packet decode |
| `conformance_vectors_float_small` | The same vectors decoded in floating point with a 28672-byte pseudostack (overflow check on) into a whole-packet buffer, so one frame at a time, vs the reference decodes |

### Why the conformance test uses `opus_compare`

`opus_compare` measures the perceptual difference between a decode and a **reference decode** of the
same bitstream, so it needs the `.dec` files shipped with the vectors. The conformance test decodes
each `.bit` vector with our patched libopus and checks the result against its `.dec` reference.
Round-trip encode/decode correctness is covered by `test_raw_packet`.

The host build is fixed-point and the decode still passes against the float-derived references
because `opus_compare` uses a perceptual threshold, not bit-exactness. The vectors are decoder
vectors, so they validate the decode path (notably the always-on `celt_stack_alloc` patch). The
Xtensa DSP optimizations build only for ESP32/ESP32-S3 targets, so they are not exercised by this
host suite. The [`qemu/`](qemu/README.md) suite covers them on an emulated ESP32-S3.

## Tools

`tools/measure_zerocopy.cpp` is a measurement tool, not a test. It needs the demuxer's debug stats,
so it is opt-in:

```bash
cmake -B tests/build -DBUILD_MEASURE_TOOLS=ON tests
cmake --build tests/build
./tests/build/measure_zerocopy <input.opus>
```

[`tools/pseudostack/`](tools/pseudostack/README.md) measures how much pseudostack each encode and
decode configuration uses, on the host and on ESP32 targets. It is a standalone CMake project (plus
an ESP-IDF app), not part of this suite.
