# On-target pseudostack probe (measurement tool). See ../README.md.
cmake_minimum_required(VERSION 3.16)

# The micro-opus component is the repository root (the checkout must be named micro-opus)
list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../../..")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(pseudostack_probe)

# The probe moves the PUSH bound check around at run time (ENABLE_HARDENING) and catches an
# overflow with its own celt_fatal (OVERRIDE_celt_fatal); see ../probe_shim.h. Neither changes how
# much pseudostack libopus allocates.
idf_component_get_property(opus_lib micro-opus COMPONENT_LIB)
target_compile_definitions(${opus_lib} PRIVATE ENABLE_HARDENING OVERRIDE_celt_fatal)
