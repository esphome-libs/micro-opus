# Custom ESP-IDF Integration Files

This folder contains custom implementations for ESP-IDF integration with the Opus library, including PSRAM-aware memory allocation, thread-safe pseudostack, and ESP32-S3 Xtensa LX7 optimizations.

> **Note:** These patches are designed and tested against the specific Opus commit in `lib/opus/`. If you update the submodule, patches may fail to apply or produce incorrect results. Test thoroughly after any submodule update.

## Files

### Memory Allocation

#### custom_support.h

Provides PSRAM-aware memory allocation overrides for ESP-IDF builds:

- **`opus_alloc()`**: Allocates encoder/decoder state and tables with configurable memory preference (PSRAM/internal)
- **`opus_alloc_scratch()`**: Allocates pseudostack buffer with configurable memory preference
- **`opus_free()`**: Uses `heap_caps_free()` for proper cleanup
- **`celt_fatal()`**: Error handler for pseudostack overflow conditions

Memory preferences are configured via Kconfig (menuconfig).

On Xtensa it also replaces `memmove()` in libopus with `opus_move_bytes()` (below), for `OPUS_MOVE()`.

#### move_bytes.h, move_bytes.c

`opus_move_bytes()`, a `memmove()` that copies with `memcpy()`. The ESP32 and ESP32-S3 ROM versions of `memmove()` copy one byte at a time, and libopus moves several history buffers every frame. `custom_support.h` uses it for `OPUS_MOVE()` and `diffs/silk_memmove.patch` for `silk_memmove()`, on Xtensa only: ESP-IDF gives the RISC-V chips a `memmove()` that copies words. `tests/unit/test_move_bytes.cpp` checks it against `memmove()`.

#### stack_alloc.h

**Direct replacement** of the original Opus `celt/stack_alloc.h` file. Implements three allocation modes selectable via Kconfig:

1. **THREADSAFE_PSEUDOSTACK** (default): Thread-safe using C11 `_Thread_local` variables
2. **NONTHREADSAFE_PSEUDOSTACK**: Original Opus implementation with global variables
3. **USE_ALLOCA**: Stack-based allocation using `alloca()`

This file patches the upstream `opus/celt/stack_alloc.h` during the build process.

#### opus_symbol_prefix.h and opus_symbol_prefix_internal.h

Rename every external symbol of the libopus build (upstream's, the patches', `thread_local_stack.c`'s, `move_bytes.c`'s and the Xtensa additions') to `mopus_*`, so microOpus links beside other libopus copies such as Espressif's `esp_audio_codec`. The sources keep upstream's names. Staging copies both to the staged `include/`.

- `opus_symbol_prefix.h` has the public API, the functions the headers in `include/` declare. `diffs/opus_symbol_prefix.patch` makes `opus_types.h` include it, so a consumer's calls are renamed too.
- `opus_symbol_prefix_internal.h` has everything else and includes the public one. The generated `config.h` includes it, ahead of every declaration in the libopus sources; `thread_local_stack.h`, `move_bytes.h` and `celt/xtensa/mathops_lx7.h` include it for sources without `config.h`. It never reaches a consumer's code.
- The few functions that floating-point builds define as macros instead (`celt_sqrt`, `frac_div32`, ...) are renamed only under `FIXED_POINT`.

A new non-static function, table or global variable, from a patch or a submodule update, needs a line in one of them: the `symbol_prefix_*` tests in `tests/` list any external symbol a C object defines without the prefix.

### Thread-Safe Pseudostack (THREADSAFE_PSEUDOSTACK mode)

#### thread_local_stack.h

API declarations for the thread-safe pseudostack:

- **`register_pseudostack_for_cleanup()`**: Registers buffer with pthread TLS for automatic cleanup
- **`_opus_alloc_and_register_pseudostack()`**: Allocates pseudostack and registers for cleanup; aborts if the allocation fails (ALLOC_STACK can't report it)
- **`opus_try_alloc_pseudostack()`**: The same, but returns NULL on failure. `PSEUDOSTACK_READY()` (added to `stack_alloc.h` by `diffs/pseudostack_alloc_check.patch`) calls it, and every public libopus entry point tests that first, returning `OPUS_ALLOC_FAIL`

#### thread_local_stack.c

Implementation providing:

- **`_Thread_local` variables**: `scratch_ptr` and `global_stack` for zero-overhead access
- **Lazy allocation**: Buffer allocated on first use (same pattern as NONTHREADSAFE mode)
- **pthread TLS cleanup**: Automatic buffer deallocation when threads exit

The implementation uses direct `_Thread_local` variable access for the hot path (PUSH, SAVE_STACK, RESTORE_STACK macros), matching NONTHREADSAFE mode performance. pthread TLS is used solely for registering the cleanup destructor.

### ESP32 Xtensa LX6/LX7 Optimizations

Follows the upstream convention to use the `OPUS_XTENSA_LX7` define, but all the assembly operations used are available on an ESP32 with an LX6 core.

#### celt/ folder

Contains custom CELT codec headers with Xtensa optimizations:

##### celt/mathops.h

Custom version with Xtensa LX7 optimizations for floating point operations.

##### celt/xtensa/ folder

- `fixed_lx7.h` - Optimized fixed point multiplication macros using MULSH instruction
- `mathops_lx7.h` - Optimized floating point operations. Includes a range check ahead of soft clipping that reports when no sample exceeds full scale, so libopus skips its own scan

#### silk/ folder

Contains custom SILK codec headers with Xtensa optimizations:

##### silk/xtensa/ folder

- `SigProc_FLP_lx7.h` - Optimized fixed point/floating point conversions
- `resampler_lx7.h` - MAC16 multiply-accumulate instructions for the resampler's FIR filter, included only by the file `diffs/silk_resampler_phases.patch` changes. That patch filters all output samples that share a row of the coefficient table in one loop, on every platform, so the coefficients stay in registers. `tests/qemu/main/resampler_test.c` checks it against upstream's loop, on the host and under QEMU

## Implementation Strategy

### Memory Allocation (ESP-IDF)

- **Configurable preferences**: State and pseudostack memory location configurable via Kconfig
- **PSRAM support**: Prefer PSRAM, prefer internal, PSRAM only, or internal only
- **Automatic fallback**: Uses `heap_caps_malloc_prefer()` for graceful degradation

### Thread Safety (THREADSAFE_PSEUDOSTACK)

- **Per-thread pseudostack**: Each thread gets its own buffer (configurable; default 57,344 bytes fixed-point, 120,000 floating-point)
- **Zero overhead**: Direct `_Thread_local` variable access, same as global variables
- **Lazy allocation**: Buffer allocated per thread by the first libopus call that needs it (`PSEUDOSTACK_READY()` at an entry point, or `ALLOC_STACK` as a fallback)
- **Automatic cleanup**: pthread TLS destructor frees buffer when threads exit
- **Requires**: `CONFIG_FREERTOS_TLSP_DELETION_CALLBACKS` (auto-selected by Kconfig)

### Host Platform Support

For non-ESP-IDF builds (Linux, macOS, Windows):

- Uses standard `malloc()`/`free()` instead of ESP-IDF heap functions
- Thread-safe pseudostack works via standard pthread and C11 `_Thread_local`
- No PSRAM-specific features

## Performance

- **THREADSAFE_PSEUDOSTACK**: Nearly matches NONTHREADSAFE mode performance (<0.1% difference)
- **ESP32 optimizations**: ~17-25% improvement for CELT operations
- **PSRAM allocation**: Conserves internal RAM with minimal performance impact on an ESP32-S3 with octal PSRAM at 80 MHz.
