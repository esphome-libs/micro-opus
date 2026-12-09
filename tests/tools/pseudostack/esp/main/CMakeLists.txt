set(PROBE_DIR ${CMAKE_CURRENT_LIST_DIR}/../..)
idf_component_register(
    SRCS "main.cpp" "${PROBE_DIR}/probe.cpp" "${PROBE_DIR}/probe_shim.c"
    INCLUDE_DIRS "${PROBE_DIR}" "${PROBE_DIR}/../../../examples/decode_benchmark/main"
    REQUIRES micro-opus esp_timer)
if(DEFINED PROBE_PROFILE)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PROBE_PROFILE="${PROBE_PROFILE}")
endif()
if(DEFINED PROBE_SECONDS)
    # Seconds of speech and of music per case (default 1 + 1)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        PROBE_SPEECH_S=${PROBE_SECONDS}f PROBE_MUSIC_S=${PROBE_SECONDS}f)
endif()
