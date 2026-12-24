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

// Storage for the hooks in test_hooks.h. Only the host test build compiles this
// file (tests/CMakeLists.txt), together with MICRO_OPUS_TEST_HOOKS, which makes the allocators read
// the hooks. Keeping it apart from the decoders means a test that links only libopus doesn't pull
// in the wrappers.

#include "test_hooks.h"

// Used by C: the pseudostack allocator in patches/custom_support.h and opus_decoder.c
extern "C" {
int micro_opus_fail_scratch_allocations = 0;
int micro_opus_silk_int16_outputs = 0;
}

namespace micro_opus {
namespace test_hooks {
int fail_decoder_allocations = 0;  // Read by decoder_buffer_alloc() (src/decoder_memory.h)
}  // namespace test_hooks
}  // namespace micro_opus
