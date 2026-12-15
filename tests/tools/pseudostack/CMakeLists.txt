# Host build of the pseudostack probe (measurement tool, not a test).
#
#   cmake -B tests/tools/pseudostack/build tests/tools/pseudostack
#   cmake --build tests/tools/pseudostack/build -j
#   tests/tools/pseudostack/build/pseudostack_probe_fixed --profile full > host-fixed.csv
#   tests/tools/pseudostack/build/pseudostack_probe_float --profile full > host-float.csv
#
# pseudostack_probe_fixed links the real host library (micro_opus: fixed-point, threadsafe
# pseudostack). pseudostack_probe_float builds the same staged sources as floating point, the
# configuration the ESP32-S3 defaults to, so float numbers can be swept on the host too.
#
# Both libraries are built with ENABLE_HARDENING (the PUSH bound check the probe moves around) and
# OVERRIDE_celt_fatal (probe_shim.c turns an overflow into a longjmp). Neither changes how much
# pseudostack libopus allocates.
cmake_minimum_required(VERSION 3.16)
project(pseudostack_probe C CXX)

set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(MICRO_OPUS_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../../..)
# Must match between the libraries and probe_shim.c. The probe never uses a buffer of this size;
# only the bound arithmetic, and the decisions src/pseudostack_limits.h makes from it, depend on it.
# -DPROBE_GSS=32768 measures OpusPacketDecoder as a floating-point build of that size runs it: one
# Opus frame at a time, whatever the output buffer.
set(PROBE_GSS 120000 CACHE STRING "GLOBAL_STACK_SIZE the probed libraries are compiled with")
set(PROBE_LIB_DEFS ENABLE_HARDENING OVERRIDE_celt_fatal GLOBAL_STACK_SIZE=${PROBE_GSS})

find_package(Threads REQUIRED)

# ---- fixed point: the real host library ----
set(OPUS_PSEUDOSTACK_SIZE ${PROBE_GSS} CACHE STRING "Pseudostack size in bytes" FORCE)
add_subdirectory(${MICRO_OPUS_ROOT} micro-opus)
target_compile_definitions(micro_opus PRIVATE ${PROBE_LIB_DEFS})

# ---- floating point: same staged sources, float configuration ----
set(STAGED ${CMAKE_BINARY_DIR}/micro-opus/opus-staged)
opus_get_sources(${STAGED})
set(FLOAT_SOURCES
    ${OPUS_BASE_SOURCES} ${OPUS_DECODER_SOURCES} ${OPUS_ENCODER_SOURCES} ${CELT_SOURCES}
    ${SILK_BASE_SOURCES} ${SILK_FLOAT_SOURCES})
# OGG_OPUS_SOURCES / THREAD_LOCAL_SOURCES are scoped to the micro-opus directory; list them here
foreach(src src/opus_header.cpp src/ogg_opus_decoder.cpp src/opus_packet_decoder.cpp
            patches/thread_local_stack.c)
    list(APPEND FLOAT_SOURCES ${MICRO_OPUS_ROOT}/${src})
endforeach()
add_library(micro_opus_float STATIC ${FLOAT_SOURCES})
target_include_directories(micro_opus_float PUBLIC ${STAGED}/include ${MICRO_OPUS_ROOT}/include)
target_include_directories(micro_opus_float PRIVATE
    ${STAGED} ${STAGED}/celt ${STAGED}/silk ${STAGED}/silk/float
    ${MICRO_OPUS_ROOT}/src ${CMAKE_BINARY_DIR}/micro-opus)
target_include_directories(micro_opus_float BEFORE PRIVATE ${MICRO_OPUS_ROOT}/patches)
opus_set_common_definitions(micro_opus_float)
opus_set_optimization_flags(micro_opus_float)
target_compile_definitions(micro_opus_float PRIVATE
    THREADSAFE_PSEUDOSTACK FLOATING_POINT OPUS_ENABLE_FLOAT_API FLOAT_APPROX ${PROBE_LIB_DEFS})
target_link_libraries(micro_opus_float PUBLIC micro_ogg_demuxer PRIVATE Threads::Threads m)

# ---- probe executables ----
foreach(variant fixed float)
    set(exe pseudostack_probe_${variant})
    add_executable(${exe} host_main.cpp probe.cpp probe_shim.c)
    target_include_directories(${exe} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${MICRO_OPUS_ROOT}/examples/decode_benchmark/main)
    target_compile_definitions(${exe} PRIVATE
        PROBE_GLOBAL_STACK_SIZE=${PROBE_GSS} PROBE_VARIANT="host-${variant}")
    target_link_libraries(${exe} PRIVATE Threads::Threads)
endforeach()
target_link_libraries(pseudostack_probe_fixed PRIVATE micro_opus)
target_link_libraries(pseudostack_probe_float PRIVATE micro_opus_float)
