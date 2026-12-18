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
5. **Partial output** - A packet that doesn't fit the output buffer is decoded one Opus frame at a
   time with `opus_decode_single_frame()` (added by `opus_decode_single_frame.patch`), which takes
   the packet's TOC apart from the frame bytes, so the input is never written. A 40 or 60 ms SILK
   frame is split further into 20 ms parts with `opus_decode_single_frame_part()`
   (`opus_decode_single_frame_part.patch`), so the holding buffer never exceeds 20 ms. A call
   stops at the first unit that doesn't fit the room left; only a buffer smaller than the unit
   decodes it into the holding buffer (then filling every call but the packet's last, and for
   concealment with a shorter last unit, maybe the one before). The holding buffer grows only in a
   call that has written nothing, so its failure keeps the packet in flight for a retry
   (`should_stop_filling()` holds the rule; `OggOpusDecoder` checks it before each pull once the
   call has written visible audio). `OggOpusDecoder` drops an end-trimmed tail (past the first decode) undecoded.
   So a buffer of at least 20 ms never allocates the holding buffer, except to discard the rest of a
   packet the stream rejects (decoded to keep the history).
   Packets are never copied: `OpusPacketDecoder` callers pass the same packet again until
   `bytes_consumed` is nonzero, and `OggOpusDecoder` leaves a packet in flight unconsumed in the
   caller's input (or reads it from the demuxer's buffer, untouched until the next packet).
   Floating-point builds with a pseudostack below 69632, or in alloca mode, always take this path,
   even when the packet fits (`WHOLE_PACKET_DECODE_FITS_PSEUDOSTACK`). Multistream still needs a
   whole-packet buffer

## Configuration (Kconfig)

- **Allocation mode**: THREADSAFE_PSEUDOSTACK (default), NONTHREADSAFE_PSEUDOSTACK, USE_ALLOCA
- **Pseudostack size**: 16,384-240,000 bytes (24,576 minimum floating-point); default 57,344 fixed-point, 120,000 floating-point. Measured sizes per use are in the README's Pseudostack Sizing section
- **Memory placement**: Prefer PSRAM/internal, or strict PSRAM-only/internal-only
- **Floating-point**: Enabled by default for ESP32/ESP32-S3

## Common Tasks

### Adding a new patch

1. Create `.patch` file in `patches/diffs/`
2. Add to appropriate list in `cmake/staging.cmake` (core vs xtensa patches)
3. Re-run cmake to trigger re-staging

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
- **Thread safety** - Default THREADSAFE_PSEUDOSTACK is safe; NONTHREADSAFE is not
- **Xtensa optimizations** - Only for ESP32/ESP32-S3 (LX6/LX7 cores), not RISC-V chips
- **Partial output must stay byte-identical** to whole-buffer output: run `test_partial_output`,
  `test_holding_buffer`, `test_decode_single_frame`, `ctest -L conformance`, and
  `host_examples/opus_to_wav/test_partial_output.py`. The one exception is float soft clipping,
  which runs per unit, so audio past full scale can differ
- **Only a 40/60 ms SILK frame splits below a frame** - libopus decodes it as 20 ms SILK frames,
  which `opus_decode_single_frame_part.patch` returns one per call; its CELT start/end steps
  (redundancy, transition fades) must keep upstream's order, and a frame after a non-SILK frame
  needs the redundancy bits before its first part is final. CELT and hybrid frames (20 ms at most)
  can't be split
