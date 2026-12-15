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

// Fault-injection hooks for the host unit tests. The library defines them only when built with
// MICRO_OPUS_TEST_HOOKS, which tests/CMakeLists.txt sets on its host build; the ESP-IDF component
// and the host examples never set it, so a test linking these against those builds fails to link.

#ifndef MICRO_OPUS_TEST_HOOKS_H
#define MICRO_OPUS_TEST_HOOKS_H

namespace micro_opus {
namespace test_hooks {

// While positive, each decoder_buffer_alloc() call (src/decoder_memory.h: both decoders' libopus
// state and buffers) returns nullptr and decrements this count. A buffer that is already large
// enough is never reallocated, so a failure is injected only where a real allocation would happen,
// and after decoder_buffer_ensure() has freed the old buffer, as a real one would be.
extern int fail_decoder_allocations;

// While positive, decoder_buffer_alloc() lets that many allocations through (decrementing it)
// before fail_decoder_allocations applies, to fail a later allocation of a call
extern int skip_decoder_allocations;

}  // namespace test_hooks
}  // namespace micro_opus

#endif  // MICRO_OPUS_TEST_HOOKS_H
