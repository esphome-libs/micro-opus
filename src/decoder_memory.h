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

/* Decoder memory
 * Allocation for the decoders' libopus state and buffers, with the same Kconfig memory
 * preference (OPUS_STATE_*) that patches/custom_support.h gives libopus' own opus_alloc()
 */

#pragma once

#include <cstddef>

#ifdef ESP_PLATFORM
#include <cstdio>
// <cstdio> goes first: ESP-IDF's newlib stdio.h wrapper uses #include_next, which -Wpedantic
// rejects unless the wrapper is first entered from a system header (esp_err.h includes it too).
#include "esp_heap_caps.h"
#include "sdkconfig.h"
#else
#include <cstdlib>
#endif

#ifdef MICRO_OPUS_TEST_HOOKS
#include "test_hooks.h"
#endif

namespace micro_opus {

/// @brief Allocate decoder memory with the OPUS_STATE memory preference
inline void* decoder_buffer_alloc(size_t size) {
#ifdef MICRO_OPUS_TEST_HOOKS
    if (test_hooks::fail_decoder_allocations > 0 && test_hooks::skip_decoder_allocations > 0) {
        --test_hooks::skip_decoder_allocations;
    } else if (test_hooks::fail_decoder_allocations > 0) {
        --test_hooks::fail_decoder_allocations;
        return nullptr;
    }
#endif
#ifdef ESP_PLATFORM
#if defined(CONFIG_OPUS_STATE_PREFER_INTERNAL)
    return heap_caps_malloc_prefer(size, 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT,
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#elif defined(CONFIG_OPUS_STATE_PSRAM_ONLY)
    return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#elif defined(CONFIG_OPUS_STATE_INTERNAL_ONLY)
    return heap_caps_malloc(size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#else
    // CONFIG_OPUS_STATE_PREFER_PSRAM and the default
    return heap_caps_malloc_prefer(size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                   MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#endif
#else
    return malloc(size);
#endif
}

/// @brief Free memory from decoder_buffer_alloc() (nullptr is a no-op)
inline void decoder_buffer_free(void* ptr) {
#ifdef ESP_PLATFORM
    heap_caps_free(ptr);
#else
    free(ptr);
#endif
}

/// @brief Grow a buffer to at least needed bytes; contents are not kept
///
/// A buffer that is already large enough is left alone, so a decoder reused across streams
/// allocates only when a stream needs more than any before it. The old buffer is freed before the
/// new one is allocated, so growing never holds both at once.
/// @return false if the allocation failed (the buffer is then freed: nullptr, capacity 0)
inline bool decoder_buffer_ensure(void*& buffer, size_t& capacity, size_t needed) {
    if (capacity >= needed) {
        return true;
    }
    decoder_buffer_free(buffer);
    buffer = decoder_buffer_alloc(needed);
    capacity = (buffer != nullptr) ? needed : 0;
    return buffer != nullptr;
}

}  // namespace micro_opus
