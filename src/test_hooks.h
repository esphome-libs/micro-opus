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

// While positive, each OggOpusDecoder multistream decoder setup fails as if its allocation had
// failed (returning OGG_OPUS_ALLOCATION_FAILED) and decrements this count.
extern int fail_multistream_allocations;

}  // namespace test_hooks
}  // namespace micro_opus

#endif  // MICRO_OPUS_TEST_HOOKS_H
