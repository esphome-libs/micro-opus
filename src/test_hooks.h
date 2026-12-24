// Copyright 2026 Kevin Ahrendt
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// Fault-injection hooks and a counter for the host unit tests, defined in src/test_hooks.cpp.
// tests/CMakeLists.txt compiles that file into its host builds and sets MICRO_OPUS_TEST_HOOKS
// there; the ESP-IDF component and the host examples have neither, so a test linking these against
// those builds fails to link.

#ifndef MICRO_OPUS_TEST_HOOKS_H
#define MICRO_OPUS_TEST_HOOKS_H

// While positive, each libopus pseudostack allocation (opus_alloc_scratch(), overridden in
// patches/custom_support.h for this build: the thread-local pseudostack in THREADSAFE_PSEUDOSTACK
// mode, the global one in NONTHREADSAFE_PSEUDOSTACK mode) returns NULL and decrements this count.
// A pseudostack is allocated once per thread (once per process when not threadsafe) and then kept,
// so only the first libopus call that needs one reaches this. C linkage: the C allocator reads it.
//
// Both failure counts are plain ints: set them only while no other thread is in the library (the
// tests set them, then start or join the thread that decodes).
extern "C" int micro_opus_fail_scratch_allocations;

// How many frames, or 20 ms parts of one, a floating-point build has written straight from SILK to
// a 16-bit caller (silk_int16_output.patch). Decoders on any thread add to it atomically; read it
// while no other thread decodes.
extern "C" int micro_opus_silk_int16_outputs;

namespace micro_opus {
namespace test_hooks {

// While positive, each decoder_buffer_alloc() call (src/decoder_memory.h: both decoders' libopus
// state and buffers) returns nullptr and decrements this count. A buffer that is already large
// enough is never reallocated, so a failure is injected only where a real allocation would happen,
// and after decoder_buffer_ensure() has freed the old buffer, as a real one would be.
extern int fail_decoder_allocations;

}  // namespace test_hooks
}  // namespace micro_opus

#endif  // MICRO_OPUS_TEST_HOOKS_H
