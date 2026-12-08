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
3. **Thread-safe pseudostack** - Uses C11 `_Thread_local` for per-thread 120KB working memory
4. **PSRAM preference** - Uses `heap_caps_malloc_prefer()` for flexible memory placement
5. **Partial output** - Both decoders accept an output buffer down to one frame (`channels * 2`
   bytes). A packet that does not fit is split on Opus frame boundaries by re-framing each frame as
   a code 0 packet (`toc & 0xFC` + frame bytes) through the public `opus_packet_parse()` /
   `opus_decode()` API, so no libopus patch is involved. A buffer that takes the whole packet keeps
   the original single-call path, with no copy and no extra allocation. Multistream (channel mapping
   family 1) is the exception and still needs a whole-packet buffer. See "Small Output Buffers" in
   README.md

## Configuration (Kconfig)

- **Allocation mode**: THREADSAFE_PSEUDOSTACK (default), NONTHREADSAFE_PSEUDOSTACK, USE_ALLOCA
- **Pseudostack size**: 60-240KB (default 120KB)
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
- **Pseudostack overflow** - If decode fails, may need to increase `CONFIG_OPUS_PSEUDOSTACK_SIZE`
- **Thread safety** - Default THREADSAFE_PSEUDOSTACK is safe; NONTHREADSAFE is not
- **Xtensa optimizations** - Only for ESP32/ESP32-S3 (LX6/LX7 cores), not RISC-V chips
- **Partial output equivalence** - Any change to the decode path must keep small-buffer output
  byte-identical to whole-buffer output: run `test_partial_output`,
  `ctest -L conformance` (which includes `conformance_vectors_partial`), and
  `host_examples/opus_to_wav/test_partial_output.py`
- **A frame cannot be split** - SILK and hybrid frames exist only in the caller's buffer (SILK
  resamples through pseudostack temporaries and its range decode cannot be re-run), so one Opus
  frame is the smallest unit the decoder can produce; sub-frame output comes from holding that
  frame, not from decoding less of it
