# CMakeLists.txt for microOpus
# Supports both ESP-IDF component builds and standalone host builds
#
# This build system uses a staging approach:
# 1. Copies the opus submodule to the build directory
# 2. Applies patches using standard .patch files
# 3. Builds from the staged (patched) copy
#
# This keeps the original submodule pristine.
#
# Structure:
#   cmake/sources.cmake   - Source file definitions (function-based)
#   cmake/functions.cmake - Helper functions
#   cmake/staging.cmake   - Staging directory and patching system
#   cmake/config.h.in     - Config header template
#   cmake/esp-idf.cmake   - ESP-IDF specific configuration
#   cmake/host.cmake      - Host platform configuration
#   patches/diffs/        - Patch files (.patch format)

# ==============================================================================
# Build type detection
# ==============================================================================

if(DEFINED IDF_TARGET)
    set(ESP_IDF_BUILD TRUE)
else()
    set(ESP_IDF_BUILD FALSE)
endif()

# Set source directory variable for consistent use
if(ESP_IDF_BUILD)
    set(OPUS_COMPONENT_DIR ${COMPONENT_DIR})
else()
    set(OPUS_COMPONENT_DIR ${CMAKE_CURRENT_SOURCE_DIR})
endif()

# ==============================================================================
# Include CMake modules
# ==============================================================================

include(${OPUS_COMPONENT_DIR}/cmake/sources.cmake)
include(${OPUS_COMPONENT_DIR}/cmake/functions.cmake)
include(${OPUS_COMPONENT_DIR}/cmake/staging.cmake)

# ==============================================================================
# ESP-IDF Build
# ==============================================================================

if(ESP_IDF_BUILD)
    include(${OPUS_COMPONENT_DIR}/cmake/esp-idf.cmake)

    # Get IDF target
    idf_build_get_property(target IDF_TARGET)

    # Setup staged build directory with patches
    # Apply Xtensa patches if enabled via Kconfig (default on for ESP32/ESP32-S3)
    if(CONFIG_OPUS_ENABLE_XTENSA_OPTIMIZATIONS)
        opus_setup_staged_build(${COMPONENT_DIR} TRUE)
    else()
        opus_setup_staged_build(${COMPONENT_DIR} FALSE)
    endif()

    # Get sources using staged directory
    opus_get_sources(${OPUS_STAGED_DIR})

    # Collect all sources
    set(ESP_OPUS_SOURCES
        ${OPUS_BASE_SOURCES}
        ${OPUS_DECODER_SOURCES}
        ${OPUS_ENCODER_SOURCES}
        ${OGG_OPUS_SOURCES}
        ${CELT_SOURCES}
        ${SILK_BASE_SOURCES}
    )

    # Add thread-local storage if needed
    if(CONFIG_OPUS_THREADSAFE_PSEUDOSTACK)
        list(APPEND ESP_OPUS_SOURCES ${THREAD_LOCAL_SOURCES})
    endif()

    # Register the component
    idf_component_register(
        SRCS ${ESP_OPUS_SOURCES}
        INCLUDE_DIRS
            "${OPUS_STAGED_DIR}/include"
            "include"
            "${OPUS_STAGED_DIR}"
            "${OPUS_STAGED_DIR}/celt"
            "${OPUS_STAGED_DIR}/silk"
            "${OPUS_STAGED_DIR}/silk/float"
            "${OPUS_STAGED_DIR}/silk/fixed"
            "."
    )

    # Apply ESP-IDF configuration
    opus_configure_esp_idf(${COMPONENT_LIB} ${COMPONENT_DIR} ${OPUS_STAGED_DIR})

    # Strict warnings for our own wrapper sources, opt-in on ESP-IDF. ESP-IDF compiles every component
    # with a bare -Werror, so any warning added here is fatal in the consumer's build, whatever the
    # consumer asked for; a library's lint set must not ride along into it. micro-opus's own CI turns
    # it on (-DMICRO_OPUS_STRICT_WARNINGS=ON) for the examples/ builds, the only place the ESP-only
    # code paths (#ifdef ESP_PLATFORM branches) compile. Scoped per-source to src/, so the bundled
    # upstream Opus C is never put through it.
    #
    # -Wpedantic is left to the host build: ESP-IDF's include directories are plain -I, not -isystem,
    # so it fires inside IDF's own headers (IDF 6's esp_libc assert.h wrapper uses #include_next).
    option(MICRO_OPUS_STRICT_WARNINGS "Apply micro-opus's strict warning set to its own sources" OFF)
    if(MICRO_OPUS_STRICT_WARNINGS)
        opus_wrapper_warning_flags(MICRO_OPUS_ESP_WRAPPER_WARNINGS)
        list(REMOVE_ITEM MICRO_OPUS_ESP_WRAPPER_WARNINGS -Wpedantic)
        set_source_files_properties(${OGG_OPUS_SOURCES} PROPERTIES
            COMPILE_OPTIONS "${MICRO_OPUS_ESP_WRAPPER_WARNINGS}")
    endif()

# ==============================================================================
# Host Build
# ==============================================================================

else()
    cmake_minimum_required(VERSION 3.16)
    project(micro_opus VERSION 0.5.2 LANGUAGES C CXX)

    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/host.cmake)

    # Treat warnings as errors (off by default; CI sets -DENABLE_WERROR=ON). Applied only to our own
    # wrapper sources and the host example, never to the bundled upstream Opus C.
    option(ENABLE_WERROR "Treat warnings as errors" OFF)

    # Option for memory allocation mode
    set(OPUS_ALLOCATION_MODE "THREADSAFE_PSEUDOSTACK" CACHE STRING "Memory allocation mode")
    set_property(CACHE OPUS_ALLOCATION_MODE PROPERTY STRINGS
        "THREADSAFE_PSEUDOSTACK"
        "NONTHREADSAFE_PSEUDOSTACK"
        "USE_ALLOCA"
    )

    # Pseudostack size (GLOBAL_STACK_SIZE) for the two pseudostack modes; the host counterpart of
    # CONFIG_OPUS_PSEUDOSTACK_SIZE. 120000 is libopus' own default. OggOpusDecoder rejects streams
    # that need the multistream decoder when this is below what it needs (src/pseudostack_limits.h).
    set(OPUS_PSEUDOSTACK_SIZE "120000" CACHE STRING "Pseudostack size in bytes (pseudostack modes)")
    # The guard covers only multistream; below 16384 even mono/stereo decoding overruns the buffer.
    # Same range as the Kconfig option (the host build is fixed point). No leading zero: the value
    # reaches C as-is, where 020000 would be octal (8192).
    if(NOT OPUS_ALLOCATION_MODE STREQUAL "USE_ALLOCA" AND
       (NOT OPUS_PSEUDOSTACK_SIZE MATCHES "^[1-9][0-9]*$" OR
        OPUS_PSEUDOSTACK_SIZE LESS 16384 OR OPUS_PSEUDOSTACK_SIZE GREATER 240000))
        message(FATAL_ERROR
            "OPUS_PSEUDOSTACK_SIZE must be a whole number of bytes from 16384 to 240000, "
            "without leading zeros, "
            "got '${OPUS_PSEUDOSTACK_SIZE}'")
    endif()

    # Setup staged build directory (no Xtensa patches for host)
    opus_setup_staged_build(${CMAKE_CURRENT_SOURCE_DIR} FALSE)

    # Get sources using staged directory
    opus_get_sources(${OPUS_STAGED_DIR})

    # Collect all sources
    set(HOST_OPUS_SOURCES
        ${OPUS_BASE_SOURCES}
        ${OPUS_DECODER_SOURCES}
        ${OPUS_ENCODER_SOURCES}
        ${OGG_OPUS_SOURCES}
        ${CELT_SOURCES}
        ${SILK_BASE_SOURCES}
        ${SILK_FIXED_SOURCES}
    )

    # Add thread-local storage if needed
    if(OPUS_ALLOCATION_MODE STREQUAL "THREADSAFE_PSEUDOSTACK")
        list(APPEND HOST_OPUS_SOURCES ${THREAD_LOCAL_SOURCES})
    endif()

    # Create the library
    add_library(micro_opus STATIC ${HOST_OPUS_SOURCES})

    # Apply host configuration
    opus_configure_host(micro_opus ${CMAKE_CURRENT_SOURCE_DIR} ${OPUS_STAGED_DIR})

    # Strict warnings for our own wrapper sources only. The bundled upstream Opus C is not clean
    # under this set and is never edited here, so it keeps the relaxed flags from
    # opus_set_optimization_flags(); scoping these per-source confines them to src/. ENABLE_WERROR
    # makes them fatal in CI. Mirrors the warning set used across the micro-* libraries (shared with
    # the ESP-IDF build via opus_wrapper_warning_flags()).
    opus_wrapper_warning_flags(MICRO_OPUS_WRAPPER_WARNINGS)
    if(ENABLE_WERROR)
        list(APPEND MICRO_OPUS_WRAPPER_WARNINGS -Werror)
        # These sources build at -O2 (above), where GCC's -Wmaybe-uninitialized is
        # false-positive-prone, so keep it non-fatal under GCC (matching opus_set_optimization_flags);
        # a definite -Wuninitialized still errors. Clang has no such warning and would reject the
        # flag under -Werror, so gate it on GCC.
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            list(APPEND MICRO_OPUS_WRAPPER_WARNINGS -Wno-error=maybe-uninitialized)
        endif()
    endif()
    set_source_files_properties(${OGG_OPUS_SOURCES} PROPERTIES
        COMPILE_OPTIONS "${MICRO_OPUS_WRAPPER_WARNINGS}")

endif()
