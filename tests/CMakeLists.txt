cmake_minimum_required(VERSION 3.16)
project(micro_opus_tests C CXX)

# ==============================================================================
# Host test suite for microOpus
#
# Builds the microOpus host library (fixed-point) plus a set of CTest-driven tests:
#   unit/        - focused tests of our own wrapper and parsing code
#   conformance/ - opus_compare-based validation of our patched libopus
#
# Run with:
#   cmake -B build tests
#   cmake --build build
#   ctest --test-dir build --output-on-failure
#
# For the RFC test-vector conformance test, first download the vectors:
#   tests/fetch_vectors.sh
# ==============================================================================

set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 99)

# Default to an optimized build when the caller hasn't picked a type and sanitizers are off.
# Without this the test executables compile at -O0; opus_compare's per-frame FFT then dominates the
# conformance run over the ~640 s of reference audio and is several times slower. (The Opus library
# itself is always -O2 via Opus's own build system, which otherwise hides this.) Sanitizer builds
# are left unoptimized on purpose so UBSan/ASan see un-elided code. CMAKE_CONFIGURATION_TYPES skips
# multi-config generators (Visual Studio, Xcode), where CMAKE_BUILD_TYPE is unused and forcing it
# would only add a misleading cache entry.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES AND NOT ENABLE_SANITIZERS)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
    message(STATUS "Tests: defaulting CMAKE_BUILD_TYPE to Release")
endif()

# Sanitizers (recommended for development; CI runs the suite with them on).
option(ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
if(ENABLE_SANITIZERS)
    # The flags below are GCC/Clang -fsanitize syntax. clang-cl reports "Clang" but consumes
    # MSVC-style flags, so exclude the MSVC frontend explicitly rather than emit flags it rejects.
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang"
       OR CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
        message(FATAL_ERROR
            "ENABLE_SANITIZERS supports GCC/Clang only, but the C++ compiler is "
            "'${CMAKE_CXX_COMPILER_ID}' (frontend '${CMAKE_CXX_COMPILER_FRONTEND_VARIANT}'). "
            "Disable ENABLE_SANITIZERS or configure with GCC/Clang.")
    endif()
    message(STATUS "Tests: building with AddressSanitizer + UndefinedBehaviorSanitizer")
    set(_san_flags "-fsanitize=address,undefined -fno-omit-frame-pointer -g")
    string(APPEND CMAKE_C_FLAGS " ${_san_flags}")
    string(APPEND CMAKE_CXX_FLAGS " ${_san_flags}")
    string(APPEND CMAKE_EXE_LINKER_FLAGS " ${_san_flags}")
endif()

set(MICRO_OPUS_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/..)

# Build the microOpus library (and its Ogg demuxer dependency) as a host static library. Flags set
# above propagate into these so the library is instrumented too.
if(NOT TARGET micro_ogg_demuxer)
    add_subdirectory(${MICRO_OPUS_ROOT}/lib/micro-ogg-demuxer
                     ${CMAKE_CURRENT_BINARY_DIR}/micro-ogg-demuxer)
endif()
# The root CMakeLists declares project(micro_opus); CMake supports this nested project() call.
add_subdirectory(${MICRO_OPUS_ROOT} ${CMAKE_CURRENT_BINARY_DIR}/micro-opus)

# The suite encodes and decodes multistream streams with this library, so it
# needs the README's "Encode anything" size. Small pseudostacks are covered by
# test_multistream_guard_small, which builds its own 16384-byte library.
if(NOT OPUS_ALLOCATION_MODE STREQUAL "USE_ALLOCA"
   AND OPUS_PSEUDOSTACK_SIZE LESS 57344)
    message(FATAL_ERROR
        "The test suite needs OPUS_PSEUDOSTACK_SIZE of at least 57344 (it encodes); got "
        "${OPUS_PSEUDOSTACK_SIZE}. test_multistream_guard_small covers small pseudostacks.")
endif()

enable_testing()

# Shared include paths for tests: the in-memory Ogg muxing helpers, and src/ for internal headers
# (opus_header.h) that the library compiles but does not export publicly.
add_library(test_support INTERFACE)
target_include_directories(test_support INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/support
    ${MICRO_OPUS_ROOT}/src
)

# Strict first-party warnings for our own test sources. Applied only to test code we write, never to
# the vendored opus_compare.c. Mirrors the wrapper/host-example set; ENABLE_WERROR (declared by the
# root project added above) makes them fatal in CI.
function(micro_opus_test_warnings target)
    target_compile_options(${target} PRIVATE
        -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion -Wdouble-promotion
        -Wformat=2 -Wimplicit-fallthrough
        # Any function not declared in a header must be static, so -Wunused-function can see it go
        # dead. Clang and GCC spell the C++ variant differently.
        $<$<CXX_COMPILER_ID:Clang,AppleClang>:-Wmissing-prototypes>
        $<$<CXX_COMPILER_ID:GNU>:-Wmissing-declarations>
        # Require static_cast/reinterpret_cast over C-style casts (C++ sources only).
        $<$<COMPILE_LANGUAGE:CXX>:-Wold-style-cast>
        $<$<BOOL:${ENABLE_WERROR}>:-Werror>
        # GCC's -Wmaybe-uninitialized is false-positive-prone under optimization; keep it non-fatal
        # under GCC (matching the wrapper sources). Clang lacks the warning and would reject the flag.
        $<$<AND:$<BOOL:${ENABLE_WERROR}>,$<CXX_COMPILER_ID:GNU>>:-Wno-error=maybe-uninitialized>
    )
endfunction()

# ==============================================================================
# Unit tests - exercise our own wrapper / parsing code
# ==============================================================================

function(micro_opus_add_unit_test name)
    add_executable(${name} unit/${name}.cpp)
    target_link_libraries(${name} PRIVATE micro_opus test_support)
    micro_opus_test_warnings(${name})
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES LABELS unit)
endfunction()

micro_opus_add_unit_test(test_opus_header)       # RFC 7845 OpusHead/OpusTags parsing
micro_opus_add_unit_test(test_raw_packet)        # OpusPacketDecoder round-trip + error paths
micro_opus_add_unit_test(test_silent_channels)   # OggOpusDecoder channel mapping family 1 (255)
micro_opus_add_unit_test(test_chunked)           # OggOpusDecoder 64-byte chunked buffering
micro_opus_add_unit_test(test_partial_output)    # Partial output equivalence, buffers of 20 ms up
micro_opus_add_unit_test(test_reset)             # Decoder reuse across reset() (memory kept)
micro_opus_add_unit_test(test_alloc_retry)       # Allocation failures are retryable
micro_opus_add_unit_test(test_multistream_guard) # Multistream fits the pseudostack (see below)
micro_opus_add_unit_test(test_large_output_buffer) # 120 ms packets into a whole-packet buffer
micro_opus_add_unit_test(test_decode_single_frame) # Patched opus_decode_single_frame()
micro_opus_add_unit_test(test_min_output_buffer)   # 20 ms output buffers: the whole contract
# memmove() replacement. Only Xtensa builds of the library have it, so the test compiles its own copy.
micro_opus_add_unit_test(test_move_bytes)
target_sources(test_move_bytes PRIVATE ${MICRO_OPUS_ROOT}/patches/move_bytes.c)
target_include_directories(test_move_bytes SYSTEM PRIVATE ${MICRO_OPUS_ROOT}/patches)
# SILK's interpolating resampler. The check is shared with the QEMU firmware and uses libopus's
# internal headers.
micro_opus_add_unit_test(test_silk_resampler)
target_sources(test_silk_resampler PRIVATE qemu/main/resampler_test.c)
target_include_directories(test_silk_resampler PRIVATE qemu/main)
target_include_directories(test_silk_resampler SYSTEM PRIVATE
    ${MICRO_OPUS_ROOT}/patches ${CMAKE_CURRENT_BINARY_DIR}/micro-opus/opus-staged/silk
    ${CMAKE_CURRENT_BINARY_DIR}/micro-opus/opus-staged/celt)
# The test reads src/pseudostack_limits.h with the library's settings to know whether multistream
# streams decode or are rejected, so it follows OPUS_ALLOCATION_MODE and OPUS_PSEUDOSTACK_SIZE.
set(MICRO_OPUS_GUARD_TEST_DEFS FIXED_POINT=1 MICRO_OPUS_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
if(NOT OPUS_ALLOCATION_MODE STREQUAL "USE_ALLOCA")
    list(APPEND MICRO_OPUS_GUARD_TEST_DEFS
        ${OPUS_ALLOCATION_MODE} GLOBAL_STACK_SIZE=${OPUS_PSEUDOSTACK_SIZE})
endif()
target_compile_definitions(test_multistream_guard PRIVATE ${MICRO_OPUS_GUARD_TEST_DEFS})
target_compile_definitions(test_large_output_buffer PRIVATE ${MICRO_OPUS_GUARD_TEST_DEFS})

# A failed pseudostack allocation is a retryable error (pseudostack_alloc_check.patch). The test
# needs the allocation mode to know where a pseudostack lives, and threads for THREADSAFE's
# per-thread one. The floating-point library below runs it too.
micro_opus_add_unit_test(test_scratch_alloc)
target_compile_definitions(test_scratch_alloc PRIVATE ${MICRO_OPUS_GUARD_TEST_DEFS})
find_package(Threads REQUIRED)
target_link_libraries(test_scratch_alloc PRIVATE Threads::Threads)

# Compile the fault-injection hooks (src/test_hooks.h, defined in src/test_hooks.cpp) into this host
# build only; test_alloc_retry and test_scratch_alloc use them. The ESP-IDF component and the host
# examples have neither.
target_compile_definitions(micro_opus PRIVATE MICRO_OPUS_TEST_HOOKS)
target_sources(micro_opus PRIVATE ${MICRO_OPUS_ROOT}/src/test_hooks.cpp)

# ==============================================================================
# Floating-point library for the partial-output test
#
# The host library is fixed point only, but the ESP32-S3 defaults to floating point, where
# opus_decode() converts through a float copy and soft-clips. test_partial_output also runs against
# this floating-point build of the same staged sources, so the float partial-output and
# concealment paths stay byte-identical too.
# ==============================================================================

set(MICRO_OPUS_STAGED ${CMAKE_CURRENT_BINARY_DIR}/micro-opus/opus-staged)
opus_get_sources(${MICRO_OPUS_STAGED})
set(MICRO_OPUS_FLOAT_SOURCES
    ${OPUS_BASE_SOURCES} ${OPUS_DECODER_SOURCES} ${OPUS_ENCODER_SOURCES} ${CELT_SOURCES}
    ${SILK_BASE_SOURCES} ${SILK_FLOAT_SOURCES}
    ${MICRO_OPUS_ROOT}/src/opus_header.cpp
    ${MICRO_OPUS_ROOT}/src/ogg_opus_decoder.cpp
    ${MICRO_OPUS_ROOT}/src/opus_packet_decoder.cpp
    ${MICRO_OPUS_ROOT}/src/test_hooks.cpp)
if(OPUS_ALLOCATION_MODE STREQUAL "THREADSAFE_PSEUDOSTACK")
    list(APPEND MICRO_OPUS_FLOAT_SOURCES ${MICRO_OPUS_ROOT}/patches/thread_local_stack.c)
endif()
add_library(micro_opus_float STATIC ${MICRO_OPUS_FLOAT_SOURCES})
target_include_directories(micro_opus_float PUBLIC
    ${MICRO_OPUS_STAGED}/include ${MICRO_OPUS_ROOT}/include)
target_include_directories(micro_opus_float PRIVATE
    ${MICRO_OPUS_STAGED} ${MICRO_OPUS_STAGED}/celt ${MICRO_OPUS_STAGED}/silk
    ${MICRO_OPUS_STAGED}/silk/float ${MICRO_OPUS_ROOT}/src ${CMAKE_CURRENT_BINARY_DIR}/micro-opus)
target_include_directories(micro_opus_float BEFORE PRIVATE ${MICRO_OPUS_ROOT}/patches)
opus_set_common_definitions(micro_opus_float)
opus_set_optimization_flags(micro_opus_float)
_opus_configure_host_allocation(micro_opus_float)
# The 1 s concealment reference in test_partial_output is one opus_decode(NULL) call, whose float
# copy alone is 384 KB at 48 kHz stereo. Tests that read src/pseudostack_limits.h for this library
# compile with the same size.
set(MICRO_OPUS_FLOAT_STACK_SIZE 524288)
# The fault-injection hooks too, for test_scratch_alloc_float; the other tests leave them unset
target_compile_definitions(micro_opus_float PRIVATE
    FLOATING_POINT OPUS_ENABLE_FLOAT_API FLOAT_APPROX
    GLOBAL_STACK_SIZE=${MICRO_OPUS_FLOAT_STACK_SIZE} MICRO_OPUS_TEST_HOOKS)
find_package(Threads REQUIRED)
target_link_libraries(micro_opus_float PUBLIC micro_ogg_demuxer PRIVATE Threads::Threads m)

add_executable(test_partial_output_float unit/test_partial_output.cpp)
target_link_libraries(test_partial_output_float PRIVATE micro_opus_float test_support)
micro_opus_test_warnings(test_partial_output_float)
add_test(NAME test_partial_output_float COMMAND test_partial_output_float)
set_tests_properties(test_partial_output_float PROPERTIES LABELS unit)

# The float library's own libopus variants (opus_decode() and opus_encode() through a float copy,
# the float API) under a failed pseudostack allocation. MICRO_OPUS_TEST_FLOAT_API: the library has
# opus_decode_float() and opus_encode_float(), which the fixed-point one leaves out.
add_executable(test_scratch_alloc_float unit/test_scratch_alloc.cpp)
target_link_libraries(test_scratch_alloc_float PRIVATE micro_opus_float test_support Threads::Threads)
micro_opus_test_warnings(test_scratch_alloc_float)
target_compile_definitions(test_scratch_alloc_float PRIVATE MICRO_OPUS_TEST_FLOAT_API)
if(NOT OPUS_ALLOCATION_MODE STREQUAL "USE_ALLOCA")
    target_compile_definitions(test_scratch_alloc_float PRIVATE ${OPUS_ALLOCATION_MODE})
endif()
add_test(NAME test_scratch_alloc_float COMMAND test_scratch_alloc_float)
set_tests_properties(test_scratch_alloc_float PROPERTIES LABELS unit)

# The 20 ms output buffer contract in floating point, whose fast path converts through a float
# copy; the allocation hooks are compiled into this library too
add_executable(test_min_output_buffer_float unit/test_min_output_buffer.cpp)
target_link_libraries(test_min_output_buffer_float PRIVATE micro_opus_float test_support)
micro_opus_test_warnings(test_min_output_buffer_float)
add_test(NAME test_min_output_buffer_float COMMAND test_min_output_buffer_float)
set_tests_properties(test_min_output_buffer_float PROPERTIES LABELS unit)

add_executable(test_decode_single_frame_float unit/test_decode_single_frame.cpp)
target_link_libraries(test_decode_single_frame_float PRIVATE micro_opus_float test_support)
micro_opus_test_warnings(test_decode_single_frame_float)
add_test(NAME test_decode_single_frame_float COMMAND test_decode_single_frame_float)
set_tests_properties(test_decode_single_frame_float PROPERTIES LABELS unit)

# Plain SILK frames reach a 16-bit caller without a trip through floating point
# (silk_int16_output.patch). The reference uses the float API, which the fixed-point library lacks.
add_executable(test_silk_int16_output unit/test_silk_int16_output.cpp)
target_link_libraries(test_silk_int16_output PRIVATE micro_opus_float test_support)
micro_opus_test_warnings(test_silk_int16_output)
add_test(NAME test_silk_int16_output COMMAND test_silk_int16_output)
set_tests_properties(test_silk_int16_output PROPERTIES LABELS unit)

# The float library is far above the whole-packet size, so it keeps the fast path, and its output
# must stay what one opus_decode() per packet gives. Under alloca there is no pseudostack and
# floating point always decodes one frame at a time, which the test then checks instead.
add_executable(test_large_output_buffer_float unit/test_large_output_buffer.cpp)
target_link_libraries(test_large_output_buffer_float PRIVATE micro_opus_float test_support)
micro_opus_test_warnings(test_large_output_buffer_float)
set(MICRO_OPUS_FLOAT_TEST_DEFS MICRO_OPUS_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
if(NOT OPUS_ALLOCATION_MODE STREQUAL "USE_ALLOCA")
    list(APPEND MICRO_OPUS_FLOAT_TEST_DEFS REQUIRE_WHOLE_PACKET
        ${OPUS_ALLOCATION_MODE} GLOBAL_STACK_SIZE=${MICRO_OPUS_FLOAT_STACK_SIZE})
endif()
target_compile_definitions(test_large_output_buffer_float PRIVATE ${MICRO_OPUS_FLOAT_TEST_DEFS})
add_test(NAME test_large_output_buffer_float COMMAND test_large_output_buffer_float)
set_tests_properties(test_large_output_buffer_float PROPERTIES LABELS unit)

# ==============================================================================
# Small-pseudostack library for the multistream guard test
#
# Fixed point with a 16384-byte pseudostack, enough for mono/stereo decoding but not for the
# multistream decoder (40960), so OggOpusDecoder must reject streams that would use it.
# ENABLE_HARDENING turns on libopus' PUSH bound check, so a pseudostack overrun aborts the test
# instead of corrupting memory unnoticed. Always a threadsafe pseudostack, whatever
# OPUS_ALLOCATION_MODE says: under alloca there is nothing to guard.
# ==============================================================================

# The test never encodes, but OPUS_ENCODER_SOURCES also holds opus_multistream.c, which the
# multistream decoder needs.
set(MICRO_OPUS_SMALL_STACK_SOURCES
    ${OPUS_BASE_SOURCES} ${OPUS_DECODER_SOURCES} ${OPUS_ENCODER_SOURCES} ${CELT_SOURCES}
    ${SILK_BASE_SOURCES} ${SILK_FIXED_SOURCES}
    ${MICRO_OPUS_ROOT}/src/opus_header.cpp
    ${MICRO_OPUS_ROOT}/src/ogg_opus_decoder.cpp
    ${MICRO_OPUS_ROOT}/src/opus_packet_decoder.cpp
    ${MICRO_OPUS_ROOT}/patches/thread_local_stack.c)
add_library(micro_opus_small_stack STATIC ${MICRO_OPUS_SMALL_STACK_SOURCES})
target_include_directories(micro_opus_small_stack PUBLIC
    ${MICRO_OPUS_STAGED}/include ${MICRO_OPUS_ROOT}/include)
target_include_directories(micro_opus_small_stack PRIVATE
    ${MICRO_OPUS_STAGED} ${MICRO_OPUS_STAGED}/celt ${MICRO_OPUS_STAGED}/silk
    ${MICRO_OPUS_STAGED}/silk/fixed ${MICRO_OPUS_ROOT}/src ${CMAKE_CURRENT_BINARY_DIR}/micro-opus)
target_include_directories(micro_opus_small_stack BEFORE PRIVATE ${MICRO_OPUS_ROOT}/patches)
opus_set_common_definitions(micro_opus_small_stack)
opus_set_optimization_flags(micro_opus_small_stack)
target_compile_definitions(micro_opus_small_stack PRIVATE
    FIXED_POINT=1 DISABLE_FLOAT_API THREADSAFE_PSEUDOSTACK GLOBAL_STACK_SIZE=16384
    ENABLE_HARDENING)
target_link_libraries(micro_opus_small_stack PUBLIC micro_ogg_demuxer PRIVATE Threads::Threads)

add_executable(test_multistream_guard_small unit/test_multistream_guard.cpp)
target_link_libraries(test_multistream_guard_small PRIVATE micro_opus_small_stack test_support)
micro_opus_test_warnings(test_multistream_guard_small)
# The library's settings, plus REQUIRE_MULTISTREAM_REJECTED so the test fails to compile if they
# ever stop meaning "too small" (it would otherwise just expect decoding and pass)
target_compile_definitions(test_multistream_guard_small PRIVATE
    FIXED_POINT=1 THREADSAFE_PSEUDOSTACK GLOBAL_STACK_SIZE=16384 REQUIRE_MULTISTREAM_REJECTED
    MICRO_OPUS_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
add_test(NAME test_multistream_guard_small COMMAND test_multistream_guard_small)
set_tests_properties(test_multistream_guard_small PROPERTIES LABELS unit)

# ==============================================================================
# Small floating-point pseudostack libraries for the large-output-buffer test
#
# Floating point below the 69632 a whole 120 ms packet needs in one opus_decode() call, so
# OpusPacketDecoder must decode one unit (at most 20 ms) at a time even into a buffer that holds
# the whole packet. Two sizes from the README's Pseudostack Sizing table:
# - 28672, "Decode to mono or stereo output": every case.
# - 24576, "Decode to mono output" (the Kconfig minimum): mono output only (MONO_OUTPUT_ONLY).
# ENABLE_HARDENING turns an overrun into an abort, as for the multistream guard library above.
# Always a threadsafe pseudostack, whatever OPUS_ALLOCATION_MODE says.
# ==============================================================================

set(MICRO_OPUS_FLOAT_SMALL_STACK_SOURCES
    ${OPUS_BASE_SOURCES} ${OPUS_DECODER_SOURCES} ${OPUS_ENCODER_SOURCES} ${CELT_SOURCES}
    ${SILK_BASE_SOURCES} ${SILK_FLOAT_SOURCES}
    ${MICRO_OPUS_ROOT}/src/opus_header.cpp
    ${MICRO_OPUS_ROOT}/src/ogg_opus_decoder.cpp
    ${MICRO_OPUS_ROOT}/src/opus_packet_decoder.cpp
    ${MICRO_OPUS_ROOT}/patches/thread_local_stack.c)

# A hardened floating-point library with a stack_size-byte threadsafe pseudostack
function(micro_opus_add_hardened_float_library name stack_size)
    add_library(${name} STATIC ${MICRO_OPUS_FLOAT_SMALL_STACK_SOURCES})
    target_include_directories(${name} PUBLIC
        ${MICRO_OPUS_STAGED}/include ${MICRO_OPUS_ROOT}/include)
    target_include_directories(${name} PRIVATE
        ${MICRO_OPUS_STAGED} ${MICRO_OPUS_STAGED}/celt ${MICRO_OPUS_STAGED}/silk
        ${MICRO_OPUS_STAGED}/silk/float ${MICRO_OPUS_ROOT}/src
        ${CMAKE_CURRENT_BINARY_DIR}/micro-opus)
    target_include_directories(${name} BEFORE PRIVATE ${MICRO_OPUS_ROOT}/patches)
    opus_set_common_definitions(${name})
    opus_set_optimization_flags(${name})
    target_compile_definitions(${name} PRIVATE
        FLOATING_POINT OPUS_ENABLE_FLOAT_API FLOAT_APPROX THREADSAFE_PSEUDOSTACK
        GLOBAL_STACK_SIZE=${stack_size} ENABLE_HARDENING)
    target_link_libraries(${name} PUBLIC micro_ogg_demuxer PRIVATE Threads::Threads m)
endfunction()

# test_large_output_buffer against such a library. REQUIRE_FRAME_AT_A_TIME makes the test fail to
# compile if the settings ever stop meaning "too small for a whole-packet decode" (it would
# otherwise compare against the fast path and pass). Extra arguments are added definitions.
function(micro_opus_add_large_output_test name library stack_size)
    add_executable(${name} unit/test_large_output_buffer.cpp)
    target_link_libraries(${name} PRIVATE ${library} test_support)
    micro_opus_test_warnings(${name})
    target_compile_definitions(${name} PRIVATE
        THREADSAFE_PSEUDOSTACK GLOBAL_STACK_SIZE=${stack_size} REQUIRE_FRAME_AT_A_TIME
        MICRO_OPUS_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data" ${ARGN})
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES LABELS unit)
endfunction()

micro_opus_add_hardened_float_library(micro_opus_float_small_stack 28672)
micro_opus_add_large_output_test(test_large_output_buffer_float_small
    micro_opus_float_small_stack 28672)

micro_opus_add_hardened_float_library(micro_opus_float_mono_stack 24576)
micro_opus_add_large_output_test(test_large_output_buffer_float_mono
    micro_opus_float_mono_stack 24576 MONO_OUTPUT_ONLY)

# ==============================================================================
# Symbol prefix
#
# Every external symbol the C objects define must carry the mopus_ prefix from
# patches/opus_symbol_prefix.h, so the library links beside other libopus copies (Espressif's
# esp_audio_codec has one). Fixed and floating point export different names, and the hardened
# libraries also define celt_fatal(). The check reads the libraries with nm, so it needs one:
# MSVC toolchains have none (CMAKE_NM is empty there) and skip it.
# ==============================================================================

if(CMAKE_NM)
    foreach(library micro_opus micro_opus_float micro_opus_small_stack
                    micro_opus_float_small_stack)
        add_test(NAME symbol_prefix_${library}
                 COMMAND ${CMAKE_COMMAND} -DNM=${CMAKE_NM} -DLIBRARY=$<TARGET_FILE:${library}>
                         -P ${CMAKE_CURRENT_SOURCE_DIR}/check_symbol_prefix.cmake)
        set_tests_properties(symbol_prefix_${library} PROPERTIES LABELS unit)
    endforeach()
else()
    message(STATUS "Tests: no nm found; skipping the symbol_prefix tests")
endif()

# ==============================================================================
# Conformance tests - opus_compare validation of our patched libopus
#
# These use shell drivers, so they are gated to non-Windows hosts. The unit tests above run
# everywhere.
# ==============================================================================

if(NOT WIN32)
    # opus_compare: pristine standalone comparator from upstream (no opus library dependency).
    add_executable(opus_compare ${MICRO_OPUS_ROOT}/lib/opus/src/opus_compare.c)
    target_link_libraries(opus_compare PRIVATE m)

    # Our test-vector decoder (decodes the .bit framing with OpusPacketDecoder).
    add_executable(decode_vectors conformance/decode_vectors.cpp)
    target_link_libraries(decode_vectors PRIVATE micro_opus)
    micro_opus_test_warnings(decode_vectors)

    # RFC 8251 test-vector conformance. Skips (CTest "Skipped") until the vectors are
    # downloaded into OPUS_VECTOR_DIR via tests/fetch_vectors.sh.
    set(OPUS_VECTOR_DIR ${CMAKE_CURRENT_SOURCE_DIR}/vectors
        CACHE PATH "Directory holding testvector*.bit/.dec files")
    add_test(NAME conformance_vectors
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/conformance/run_vectors.sh
                $<TARGET_FILE:decode_vectors> $<TARGET_FILE:opus_compare>
                ${OPUS_VECTOR_DIR} ${CMAKE_CURRENT_BINARY_DIR})
    set_tests_properties(conformance_vectors PROPERTIES SKIP_RETURN_CODE 77 LABELS conformance)

    # The same vectors through exactly 20 ms of output (the smallest buffer decode() takes),
    # byte-compared with a whole-packet decode.
    add_test(NAME conformance_vectors_partial
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/conformance/run_vectors.sh
                $<TARGET_FILE:decode_vectors> $<TARGET_FILE:opus_compare>
                ${OPUS_VECTOR_DIR} ${CMAKE_CURRENT_BINARY_DIR} 48000 min)
    set_tests_properties(conformance_vectors_partial
        PROPERTIES SKIP_RETURN_CODE 77 LABELS conformance)

    # Floating point at 28672 bytes, hardened: decode_vectors' output buffer holds a whole 120 ms
    # packet, so this is the unit-at-a-time path conforming where the fast path would overflow.
    add_executable(decode_vectors_float_small conformance/decode_vectors.cpp)
    target_link_libraries(decode_vectors_float_small PRIVATE micro_opus_float_small_stack)
    micro_opus_test_warnings(decode_vectors_float_small)
    add_test(NAME conformance_vectors_float_small
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/conformance/run_vectors.sh
                $<TARGET_FILE:decode_vectors_float_small> $<TARGET_FILE:opus_compare>
                ${OPUS_VECTOR_DIR} ${CMAKE_CURRENT_BINARY_DIR}/float_small)
    set_tests_properties(conformance_vectors_float_small
        PROPERTIES SKIP_RETURN_CODE 77 LABELS conformance)
endif()

# ==============================================================================
# Measurement tools (not tests) - opt in with -DBUILD_MEASURE_TOOLS=ON
#
# measure_zerocopy needs the Ogg demuxer's debug stats, which requires building the library with
# MICRO_OGG_DEMUXER_DEBUG, so it is kept out of the default build.
# ==============================================================================

option(BUILD_MEASURE_TOOLS "Build measurement tools (rebuilds the library with debug stats)" OFF)
if(BUILD_MEASURE_TOOLS AND NOT WIN32)
    # MICRO_OGG_DEMUXER_DEBUG must be PUBLIC because the zero-copy stats it gates live inside the
    # micro_opus / micro_ogg_demuxer libraries, not in the tool. The trade-off is that it also
    # instruments the library the unit/conformance tests link in THIS build, so prefer a dedicated
    # build directory for the tool rather than mixing it with a canonical test run.
    message(WARNING
        "BUILD_MEASURE_TOOLS rebuilds micro_opus/micro_ogg_demuxer with MICRO_OGG_DEMUXER_DEBUG; "
        "use a separate build dir for measurement tools so the test suite runs against the "
        "uninstrumented library.")
    add_executable(measure_zerocopy tools/measure_zerocopy.cpp)
    target_link_libraries(measure_zerocopy PRIVATE micro_opus)
    micro_opus_test_warnings(measure_zerocopy)
    target_compile_definitions(measure_zerocopy PRIVATE MICRO_OGG_DEMUXER_DEBUG)
    target_compile_definitions(micro_opus PUBLIC MICRO_OGG_DEMUXER_DEBUG)
    target_compile_definitions(micro_ogg_demuxer PUBLIC MICRO_OGG_DEMUXER_DEBUG)
endif()
