# Fails if an object of the libopus build in the library (libopus, patches/thread_local_stack.c
# or the Xtensa additions) defines an external symbol without the mopus_ prefix (see
# patches/opus_symbol_prefix.h and patches/opus_symbol_prefix_internal.h). The C++ wrapper's
# objects (src/) are skipped: its names are in the micro_opus namespace or start with micro_opus_.
#
# Usage: cmake -DNM=<nm> -DLIBRARY=<libmicro_opus.a> -P check_symbol_prefix.cmake

execute_process(COMMAND ${NM} -g ${LIBRARY}
                OUTPUT_VARIABLE nm_output
                RESULT_VARIABLE nm_result)
if(NOT nm_result EQUAL 0)
    message(FATAL_ERROR "${NM} failed on ${LIBRARY}")
endif()

# Defined external symbols ("U" is left out) of every object but the wrapper's. The wrapper is
# picked out by source name, since the object suffix depends on the generator: opus.c.o with
# Ninja or Make, opus.o with Xcode, opus.c.obj with ESP-IDF.
set(wrapper_objects "ogg_opus_decoder|opus_packet_decoder|opus_header|test_hooks")
string(REPLACE "\n" ";" lines "${nm_output}")
set(in_opus_object FALSE)
set(names "")
foreach(line IN LISTS lines)
    if(line MATCHES ":$")
        # Member header: "lib.a(name.o):" or "name.o:"
        if(line MATCHES "(^|[(/])(${wrapper_objects})\\.(cpp\\.)?o(bj)?\\)?:$")
            set(in_opus_object FALSE)
        else()
            set(in_opus_object TRUE)
        endif()
    elseif(in_opus_object AND line MATCHES " [A-TV-Z] ([^ ]+)$")
        list(APPEND names "${CMAKE_MATCH_1}")
    endif()
endforeach()
if(NOT names)
    message(FATAL_ERROR "Found no libopus symbols in ${LIBRARY}; the check is not reading it")
endif()

# Mach-O puts an underscore before every C name; ELF doesn't, so there a leading underscore is
# part of the name (_celt_autocorr). Tell them apart by the object, not by the host, since a Mac
# can check an ESP-IDF library.
set(mach_o TRUE)
foreach(name IN LISTS names)
    if(NOT name MATCHES "^_")
        set(mach_o FALSE)
        break()
    endif()
endforeach()

set(prefixed 0)
set(unprefixed "")
foreach(name IN LISTS names)
    if(mach_o)
        string(REGEX REPLACE "^_" "" name "${name}")
        # Mach-O's twin for each thread-local
        string(REGEX REPLACE "\\$tlv\\$init$" "" name "${name}")
    endif()
    if(name MATCHES "^mopus_")
        math(EXPR prefixed "${prefixed} + 1")
    elseif(NOT name MATCHES "^_*(asan|ubsan|odr_asan)[._]")
        # Sanitizer instrumentation is the compiler's, not the library's
        list(APPEND unprefixed "${name}")
    endif()
endforeach()

if(unprefixed)
    list(REMOVE_DUPLICATES unprefixed)
    message(FATAL_ERROR "Add to patches/opus_symbol_prefix.h (public API) or "
                        "patches/opus_symbol_prefix_internal.h: ${unprefixed}")
endif()
message(STATUS "${prefixed} libopus symbols, all prefixed")
