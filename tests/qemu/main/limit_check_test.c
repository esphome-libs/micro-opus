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

/* Checks opus_limit2_checkwithin1_lx7(), the range check ahead of soft clipping, against libopus's
 * C version.
 *
 * It must leave the same samples and may return 1 only if every sample is within [-1, 1]; it must
 * do so then, or soft clipping scans the samples for nothing. The vectors rarely go past full scale
 * and never hold NaN or infinity, so they don't test its edges.
 */

#include "limit_check_test.h"

#include "sdkconfig.h"
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#if !defined(CONFIG_OPUS_FLOATING_POINT) || !defined(CONFIG_OPUS_ENABLE_XTENSA_OPTIMIZATIONS)

int limit_check_test(void) {
    printf("limit_check cases=0 failures=0\n"); /* Not in this build */
    return 0;
}

#else

#include "opus_symbol_prefix_internal.h"

int opus_limit2_checkwithin1_c(float* samples, int cnt);
int opus_limit2_checkwithin1_lx7(float* samples, int cnt);

#define MAX_N 67

/* Magnitudes as float bits; each is tried with both signs */
static const uint32_t magnitudes[] = {
    0x00000000U, /* 0 */
    0x00000001U, /* Smallest denormal */
    0x3F7FFFFFU, /* Largest below 1 */
    0x3F800000U, /* 1 */
    0x3F800001U, /* Smallest above 1 */
    0x3FFFFFFFU, /* Largest below 2 */
    0x40000000U, /* 2 */
    0x40000001U, /* Smallest above 2 */
    0x7F7FFFFFU, /* Largest finite */
    0x7F800000U, /* Infinity */
    0x7F800001U, /* Signaling NaN */
    0x7FC00000U, /* Quiet NaN */
};
#define MAGNITUDES ((int)(sizeof(magnitudes) / sizeof(magnitudes[0])))

static uint32_t random_state = 1;

/* A sample within (-1, 1) */
static uint32_t next_random(void) {
    random_state = random_state * 1664525U + 1013904223U;
    return (random_state & 0x80000000U) | (0x3F7FFFFFU - ((random_state >> 4) & 0x07FFFFFFU) / 4U);
}

/* n quiet samples, with the given one at position (none if position is n) */
static int check(int n, int position, uint32_t sample) {
    static uint32_t bits[MAX_N + 1];
    static float got[MAX_N + 1];
    static float expected[MAX_N + 1];
    const size_t size = sizeof(bits[0]) * (size_t)(n + 1);
    int within = 1;
    for (int i = 0; i < n; ++i) {
        bits[i] = i == position ? sample : next_random();
        within &= (bits[i] & 0x7FFFFFFFU) <= 0x3F800000U;
    }
    bits[n] = 0x41200000U; /* 10: past the end, so it must neither count nor change */
    memcpy(got, bits, size);
    memcpy(expected, bits, size);
    opus_limit2_checkwithin1_c(expected, n);
    return opus_limit2_checkwithin1_lx7(got, n) == within && memcmp(got, expected, size) == 0;
}

int limit_check_test(void) {
    int cases = 0;
    int failures = 0;

    for (int n = 0; n <= MAX_N; ++n) {
        int failed = 0;
        for (int position = 0; position <= n; ++position) {
            for (int m = 0; m < 2 * MAGNITUDES; ++m) {
                const uint32_t sign = (m & 1) != 0 ? 0x80000000U : 0U;
                ++cases;
                failed += !check(n, position, magnitudes[m / 2] | sign);
            }
        }
        if (failed > 0) {
            printf("@@FAIL limit_check n=%d: %d results differ from C\n", n, failed);
        }
        failures += failed;
    }
    printf("limit_check cases=%d failures=%d\n", cases, failures);
    return failures;
}

#endif
