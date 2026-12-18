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
| `test_raw_packet` | `OpusPacketDecoder`: encode/decode round-trip, buffer-too-small recovery, PLC, reset |
| `test_silent_channels` | `OggOpusDecoder`: channel mapping family 1 with a silent channel (value 255) |
| `test_chunked` | `OggOpusDecoder`: reassembling a real multi-page stream fed 64 bytes at a time |
| `test_partial_output` | Both decoders: small output buffers match a whole-packet decode byte for byte. `OpusPacketDecoder` takes a packet passed again, also from another address, refuses no packet, another length or another TOC while units are left, and ignores a new packet while only concealment or held output is pending, refuses `conceal_loss()` while units are left, and consumes a dropped (corrupt) packet; `OggOpusDecoder` leaves a packet in flight unconsumed in the input (decoding from fresh, scrambled-after-use input copies), refuses a call without it, with too few bytes or with another TOC (consuming nothing), keeps a packet assembled from small input chunks itself (drained with no input), and matches with random input reads and output sizes |
| `test_reset` | Both decoders: reused across `reset()` (formats, layouts, mid-packet), each stream matches a new decoder |
| `test_alloc_retry` | `OggOpusDecoder`: a failed multistream state allocation (injected in the allocator via `MICRO_OPUS_TEST_HOOKS`) is retried with no input lost, including growing to a larger layout after `reset()`, and matches a decoder that never failed; a reused layout allocates nothing |
| `test_holding_buffer`, `_float` | The holding buffer of a packet split across calls, its allocations counted and failed through `MICRO_OPUS_TEST_HOOKS`. `OpusPacketDecoder`: buffers of one unit or more (one, 1.5 and 5.5 units) allocate nothing and match a whole-packet decode, for 20 ms frames, 2.5 and 10 ms CELT frames at 48 kHz stereo, and 60 ms (16 kHz) and 40 ms (8 kHz) mono SILK frames in 20 ms parts, with 0.75 units through the holding buffer matching too; a buffer smaller than a unit is filled on every call but a packet's last, and for concealment with a shorter last unit, but the last two; a holding buffer that fails on a packet's first unit, partway through, while growing for a longer unit, while draining concealment, or before concealing a span with a shorter last unit writes and consumes nothing (and leaves nothing pending where nothing was), and the retry matches; `drop_pending()` gives the packet up instead; `should_stop_filling()` with nothing in flight, a unit in flight, held output (into a buffer below and above 20 ms), and less than a frame of room. `OggOpusDecoder`: a holding buffer that fails on a packet's first decode, on a resumed packet, or while growing for a longer unit retries with no audio lost, with the packet in the input or in the demuxer's buffer; every packet of a test stream has its own length, so one wrongly left in flight is refused; after a first pass through a whole-packet buffer and `reset()`, buffers of 1, 1.5 and 3 frames allocate nothing from the stream's first call through pre-skip (within the first packet, or past it) and end trimming, with whole and chunked input, and 1000 bytes matches too; a holding buffer left from an earlier stream changes no call's output; a failed decoder state on the first audio packet discards it before pre-skip counts it; a last packet that end trimming or pre-skip hides entirely is dropped after its first decode, so a failed holding buffer there is no error; a rejected packet is discarded through the holding buffer, also with a 20 ms buffer, keeping the decoder history, and one whose discard fails leaves the stream decoding. Not built against the small-pseudostack float library, which is too small to encode the fixtures |
| `test_scratch_alloc`, `_float` | A failed pseudostack allocation (injected in `opus_alloc_scratch` via `MICRO_OPUS_TEST_HOOKS`, on a fresh thread or with the global pseudostack freed) comes back as a retryable error: both decoders return `ALLOCATION_FAILED` without consuming input, including a packet in flight and a multistream stream, and every guarded libopus entry point (decode and encode in each format, single frame and part, multistream, projection, packet padding, repacketizer with extensions) returns `OPUS_ALLOC_FAIL` with its state unchanged, matching a twin that never failed, including a 60 ms SILK frame failing on its first part and on a continuation part; calls that need no pseudostack (unpad, repacketizing without extensions, draining held output from either decoder) never try. Concealment whose holding buffer fails conceals nothing, so its retry matches a decoder that never failed. Built in the configured allocation mode; in alloca mode nothing allocates |
| `test_multistream_guard`, `test_multistream_guard_small` | `OggOpusDecoder`: with a 16384-byte pseudostack (fixed point, libopus' overflow check on), a 5.1 stream and a mapping-family-1 stereo stream are rejected at OpusHead, decode nothing and stay rejected without consuming input; with the default they decode. Family 0 mono/stereo fixtures decode in both |
| `test_large_output_buffer`, `_float`, `_float_small`, `_float_mono` | `OpusPacketDecoder` and `OggOpusDecoder`: 120 ms CELT, SILK and hybrid packets (and a 120 ms concealment) into an output buffer that holds the whole packet, to mono and stereo output. The fixed-point and default floating-point builds take the whole-packet fast path and must match one `opus_decode()` per packet (under alloca, floating point decodes one frame at a time instead). Hardened floating-point builds (libopus' overflow check on) at 28672 bytes, and at 24576 for mono output only, must decode one unit (at most 20 ms) at a time without overflowing and match a 20 ms buffer decode |
| `test_decode_single_frame`, `_float` | The patched `opus_decode_single_frame()` matches `opus_decode()` on the equivalent code 0 packet (return value, PCM, final range, last duration) for SILK, hybrid and CELT frames into mono and stereo output, loud frames past full scale (float soft clipping), ignored frame-count bits, 0- and 1-byte frames, the 1275-byte limit, a too-small output buffer and bad arguments. `opus_decode_single_frame_part()` (40/60 ms SILK in 20 ms parts) matches it too, on every case and on an encoder-generated stream of forced mode switches including medium-band SILK, at every output rate (8 to 48 kHz), plus two spliced orders (CELT into SILK without redundancy, a SILK -> CELT hand-off into SILK); that stream through `OpusPacketDecoder` with small buffers, passing each packet again from a fresh copy scrambled after every call, matches a whole-packet buffer; corrupted split frames after CELT (bit flips and truncation, reaching rare SILK parse paths) match too; and the part API refuses out-of-order calls |
| `conformance_vectors` | Patched libopus: official vectors decoded by us vs reference decodes (`opus_compare`) |
| `conformance_vectors_partial` | The same vectors through a 100-byte output buffer, byte-compared with a whole-packet decode |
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
