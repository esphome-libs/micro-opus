# microOpus - Claude Development Guide

ESP-IDF component wrapping the Opus audio codec with PSRAM support and Xtensa DSP optimizations.

## Project Structure

```text
lib/opus/                 # Upstream Opus (git submodule, never modify)
lib/micro-ogg-demuxer/    # Ogg parser (git submodule)
patches/                  # ESP32-specific patches applied at build time
  diffs/                  # .patch files applied to staged opus copy
  celt/xtensa/           # Xtensa assembly optimizations
  silk/xtensa/           # SILK Xtensa optimizations
  custom_support.h       # PSRAM-aware memory allocation
  move_bytes.c           # memmove() replacement for Xtensa
cmake/                   # Build system modules
  staging.cmake          # Copies opus to build/opus-staged/ and applies patches
include/micro_opus/      # Public API headers
src/                     # OggOpusDecoder implementation
examples/                # ESP-IDF examples
host_examples/           # Host platform tools (opus_to_wav)
tests/                   # Host CTest suite (unit + opus_compare conformance)
  unit/                  # Wrapper/parser tests
  conformance/           # opus_compare validation against RFC test vectors
  qemu/                  # On-target (ESP32-S3 QEMU) conformance: validates Xtensa asm
  support/               # Shared test helpers (in-memory Ogg muxing)
  tools/                 # Measurement tools (opt-in)
  data/                  # Small Ogg Opus fixtures (from generate_test_data.sh)
  fetch_vectors.sh       # Downloads the RFC 8251 test vectors
```

## Build Commands

### ESP-IDF

The ESP32 apps in `examples/` build with `idf.py` (CI: ESP-IDF v5.5), one build directory per target with its `sdkconfig` inside. ESP-IDF names a component after its directory, so the checkout must be named `micro-opus`.

```bash
cd examples/decode_benchmark                # or encode_benchmark (ESP32-S3 only)
idf.py -B build/esp32s3 -DSDKCONFIG=build/esp32s3/sdkconfig set-target esp32s3 build   # configure + build (also esp32)
idf.py -B build/esp32s3 -p /dev/ttyUSB0 flash monitor                                  # flash and watch benchmark output
idf.py -B build/esp32s3 menuconfig                                                     # Component config → Opus Audio Codec
```

### Host (macOS/Linux)

```bash
cd host_examples/opus_to_wav
mkdir build && cd build
cmake .. && make
./opus_to_wav input.opus output.wav

# With sanitizers (recommended for development)
cmake -DENABLE_SANITIZERS=ON .. && make
```

## Key Architecture Decisions

1. **Upstream submodule is never modified** - All customizations via patches
2. **Staging build system** - Copies opus to `build/opus-staged/`, applies patches, builds from there
3. **Thread-safe pseudostack** - Uses C11 `_Thread_local` for per-thread working memory (default 57,344 bytes fixed-point, 120,000 floating-point)
4. **PSRAM preference** - Uses `heap_caps_malloc_prefer()` for flexible memory placement
5. **20 ms output contract** - For mono and stereo streams the caller passes at least 20 ms of
   output on every `decode()` call (`PcmFormat::min_output_bytes()`; below it,
   `OUTPUT_BUFFER_TOO_SMALL`, consuming nothing) and advances its input by `bytes_consumed`; that
   always works with no allocation for output (only the decoder state, the pseudostack and the
   Ogg demuxer's buffer are allocated). There is no
   holding buffer. A packet that doesn't fit is decoded unit by unit straight into the caller's
   buffer, whole units while the next fits, never splitting one: a unit is an Opus frame of at most
   20 ms (`opus_decode_single_frame()`, from `opus_decode_single_frame.patch`, which takes the
   packet's TOC apart from the frame bytes, so the input is never written) or a 20 ms part of a
   40/60 ms SILK frame (`opus_decode_single_frame_part()`, `opus_decode_single_frame_part.patch`).
   Packets are never copied: `OpusPacketDecoder` callers pass the same packet again until
   `bytes_consumed` is nonzero, and `OggOpusDecoder` leaves a packet in flight unconsumed in the
   caller's input (or reads it from the demuxer's buffer, untouched until the next packet).
   `OggOpusDecoder` windows each call's output for pre-skip and end trimming (decode, then move the
   visible part to the front), decodes a rejected packet's remaining units into the caller's
   buffer to keep decoder history, and resets the packet decoder instead of decoding an
   end-trimmed tail. Floating-point builds with a pseudostack below 69632, or in alloca mode,
   always decode unit by unit, even when the packet fits (`WHOLE_PACKET_DECODE_FITS_PSEUDOSTACK`).
   Multistream is the exception: it decodes whole packets, and a packet that doesn't fit the
   buffer is consumed and dropped with `OUTPUT_BUFFER_TOO_SMALL`

## Configuration (Kconfig)

- **Allocation mode**: THREADSAFE_PSEUDOSTACK (default), NONTHREADSAFE_PSEUDOSTACK, USE_ALLOCA
- **Pseudostack size**: 16,384-240,000 bytes (24,576 minimum floating-point); default 57,344 fixed-point, 120,000 floating-point. Measured sizes per use are in the README's Pseudostack Sizing section
- **Memory placement**: Prefer PSRAM/internal, or strict PSRAM-only/internal-only
- **Floating-point**: Enabled by default for ESP32/ESP32-S3

## Common Tasks

### Adding a new patch

1. Create `.patch` file in `patches/diffs/`
2. Add to appropriate list in `cmake/staging.cmake` (core vs xtensa patches)
3. Add any new non-static function, table or global variable to `patches/opus_symbol_prefix_internal.h`
   (or `patches/opus_symbol_prefix.h` if a public header declares it)
4. Re-run cmake to trigger re-staging

### Testing changes

Tests live in the repo-root `tests/` directory (CTest). See `tests/README.md` for details.

```bash
# Optimized build: runs the whole suite, conformance included
cmake -B tests/build tests
cmake --build tests/build
ctest --test-dir tests/build --output-on-failure

# opus_compare conformance against the official RFC vectors (download once, then it runs)
tests/fetch_vectors.sh
ctest --test-dir tests/build -L conformance --output-on-failure

# Memory-safety pass on the unit tests only. Sanitizer builds are unoptimized, so the conformance
# vectors crawl; the decoder is already exercised here, so keep conformance in the optimized build
# above. This mirrors CI, which runs the two in separate jobs.
cmake -B tests/build-asan -DENABLE_SANITIZERS=ON tests
cmake --build tests/build-asan
ctest --test-dir tests/build-asan -L unit --output-on-failure

# On-target Xtensa conformance under QEMU (needs ESP-IDF and Espressif's qemu-system-xtensa)
tests/qemu/run-qemu.sh                  # float build
tests/qemu/run-qemu.sh --variant fixed  # fixed-point build

# ESP32 benchmark
cd examples/decode_benchmark
idf.py -B build/esp32s3 -DSDKCONFIG=build/esp32s3/sdkconfig set-target esp32s3 build
idf.py -B build/esp32s3 -p /dev/ttyUSB0 flash monitor
```

### Updating opus submodule

```bash
cd lib/opus
git fetch && git checkout <new-version>
cd ../..
git add lib/opus
# Test that patches still apply cleanly
```

## Things to Watch Out For

- **Never modify files in `lib/`** - Use patches instead
- **Pseudostack overflow is unchecked** - An undersized `CONFIG_OPUS_PSEUDOSTACK_SIZE` corrupts memory instead of failing; size it from the README's Pseudostack Sizing table. `OggOpusDecoder` rejects multistream (mapping family != 0) streams below the multistream row, and float `OpusPacketDecoder` skips its whole-packet fast path below the "Decode a whole 120 ms packet in one call" row; the thresholds live in `src/pseudostack_limits.h` and must track that table
- **Pseudostack allocation is checked at the entry points** - libopus allocates the pseudostack
  lazily in `ALLOC_STACK`, which can't report a failure. `pseudostack_alloc_check.patch` makes every
  public entry point that reaches an `ALLOC_STACK` (or an `ALLOC` after `SAVE_STACK`) test
  `PSEUDOSTACK_READY()` first and return `OPUS_ALLOC_FAIL`; the wrappers check
  `opus_ensure_pseudostack()` before touching input. A patch that adds an entry point must add the
  check too, and a case to `test_scratch_alloc`, which forces the failure through every guarded
  entry point a host build compiles (not CUSTOM_MODES or DRED), fixed- and floating-point, and
  checks that alloca mode never allocates
- **Every external libopus symbol is renamed to `mopus_*`** - so the library links beside
  `esp_audio_codec`'s libopus. The public API is in `patches/opus_symbol_prefix.h`, which the staged
  `opus_types.h` includes (`opus_symbol_prefix.patch`), so consumers' calls follow; everything else is
  in `patches/opus_symbol_prefix_internal.h`, which only the generated `config.h`, `thread_local_stack.h`, `move_bytes.h`,
  `xtensa/mathops_lx7.h` and tests that name internals include. Keep internal names out of the public
  header: it reaches every consumer file that includes `opus.h`. A patch or submodule update that adds
  a non-static function, table or global needs a line; the `symbol_prefix_*` tests name what's missing
  in the host configurations, and CI's ESP-IDF jobs run `tests/check_symbol_prefix.cmake` on the
  target's library (Xtensa-only names such as `celt_float2int16_lx7`). A name floating-point builds
  define as a macro goes in the internal header's `FIXED_POINT` block
- **Thread safety** - Default THREADSAFE_PSEUDOSTACK is safe; NONTHREADSAFE is not
- **Xtensa optimizations** - Only for ESP32/ESP32-S3 (LX6/LX7 cores), not RISC-V chips
- **Partial output must stay byte-identical** to whole-buffer output: run `test_min_output_buffer`,
  `test_partial_output`, `test_decode_single_frame`, `ctest -L conformance`, and
  `host_examples/opus_to_wav/test_partial_output.py`. The one exception is float soft clipping,
  which runs per unit, so audio past full scale can differ
- **Never reintroduce allocation for partial output** - `test_min_output_buffer` arms the
  allocation hooks once the decoder state exists and fails if `decoder_buffer_alloc()` or the
  pseudostack allocates, including in `OggOpusDecoder`'s pre-skip, end-trim and rejected-packet
  paths. The hooks don't see plain `malloc`/`new` or stack buffers, so review for those too
- **Plain SILK frames skip floating point** - in floating-point builds `silk_int16_output.patch` has
  `silk_Decode()` write a frame's 16-bit samples straight to an `opus_int16` caller, which is only
  right if nothing else changes or reads them (CELT transitions, redundancy, gain, a soft clipping
  curve from the frame before). A patch that touches the samples after `silk_Decode()` must call
  `silk_int16_cancel()` first or rule the case out in `silk_int16_start()`;
  `test_silk_int16_output` compares it with the full path
- **The SILK resampler filters one phase at a time** - `silk_resampler_phases.patch` relies on every
  supported ratio repeating its interpolation positions after a few output samples, and must stay
  bit-exact with upstream: run `test_silk_resampler` and the QEMU firmware, which runs the same check
  with the MAC16 instructions of `resampler_lx7.h`. A new rate or a longer block than 10 ms needs the
  drift bound in the patch checked again
- **Only a 40/60 ms SILK frame splits below a frame** - libopus decodes it as 20 ms SILK frames,
  which `opus_decode_single_frame_part.patch` returns one per call; its CELT start/end steps
  (redundancy, transition fades) must keep upstream's order, and a frame after a non-SILK frame
  needs the redundancy bits before its first part is final. CELT and hybrid frames (20 ms at most)
  can't be split
