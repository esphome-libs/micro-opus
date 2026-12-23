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

// Verifies opus_move_bytes(), which replaces memmove() in libopus on Xtensa (patches/move_bytes.c),
// against memmove() for every distance and alignment around its piece sizes, moving up and down.

#include "move_bytes.h"  // IWYU pragma: keep (opus_symbol_prefix_internal.h renames its function)

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

constexpr size_t GUARD = 16;
constexpr size_t SIZES[] = {0, 1, 3, 4, 63, 64, 65, 127, 128, 129, 200, 640, 1001, 4832};
constexpr size_t MAX_DISTANCE = 1300;

// Moves `size` bytes from offset `from` to offset `to` with both functions in equal buffers
bool matches_memmove(size_t from, size_t to, size_t size) {
    std::vector<unsigned char> expected(from + to + size + 2 * GUARD);
    std::vector<unsigned char> actual(expected.size());
    for (size_t i = 0; i < expected.size(); ++i) {
        expected[i] = static_cast<unsigned char>((i * 167U) ^ (i >> 8U));
        actual[i] = expected[i];
    }
    memmove(expected.data() + GUARD + to, expected.data() + GUARD + from, size);
    opus_move_bytes(actual.data() + GUARD + to, actual.data() + GUARD + from, size);
    return actual == expected;
}

}  // namespace

int main() {
    int failures = 0;
    int cases = 0;
    for (size_t size : SIZES) {
        for (size_t distance = 0; distance <= MAX_DISTANCE; ++distance) {
            for (size_t offset = 0; offset < 4; ++offset) {
                cases += 2;
                if (!matches_memmove(offset + distance, offset, size)) {
                    printf("FAIL: %zu bytes down by %zu, offset %zu\n", size, distance, offset);
                    ++failures;
                }
                if (!matches_memmove(offset, offset + distance, size)) {
                    printf("FAIL: %zu bytes up by %zu, offset %zu\n", size, distance, offset);
                    ++failures;
                }
            }
        }
    }
    printf("%d cases, %d failures\n", cases, failures);
    return failures == 0 ? 0 : 1;
}
