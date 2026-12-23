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

/* Checks libopus's fixed-point dual_inner_prod(), as this target compiles it, against a plain loop.
 *
 * Only the encoder's pitch search calls it (remove_doubling() in celt/pitch.c, complexity 5 and
 * up), so no decoder vector reaches it. A wrong sum still encodes to a valid packet: nothing else
 * in the test suites would notice.
 */

#include "inner_prod_test.h"

#include "sdkconfig.h"
#include <stdint.h>
#include <stdio.h>

#ifdef CONFIG_OPUS_FLOATING_POINT

int inner_prod_test(void) {
    printf("inner_prod cases=0 failures=0\n"); /* Plain C on every target */
    return 0;
}

#else

/* Match how the component builds libopus, so that pitch.h picks the same implementation */
#define FIXED_POINT 1
#define DISABLE_FLOAT_API
#ifdef CONFIG_OPUS_ENABLE_XTENSA_OPTIMIZATIONS
#define OPUS_XTENSA_LX7
#endif
#include "arch.h"
#include "pitch.h"

#define MAX_N 480 /* The longest the encoder uses: half of a 20 ms frame at 48 kHz */
#define MARGIN 8  /* Samples around each vector that must not reach the sums */
#define LENGTH (MAX_N + 2 * MARGIN + 2)

/* Signals. No sum of up to MAX_N products overflows 32 bits, as in the encoder. */
enum { RANDOM, ONE_SAMPLE, FULL_SCALE, SIGNALS };

static uint32_t random_state = 1;

static int16_t next_random(int bits) {
    random_state = random_state * 1664525U + 1013904223U;
    return (int16_t)((int32_t)random_state >> (32 - bits));
}

/* The margins always hold noise, so a sum that takes in a sample too many is wrong. In a ONE_SAMPLE
 * signal x is zero but for one sample, which shows what that sample is paired with. */
static void fill(int16_t* x, int16_t* y1, int16_t* y2, int n, int signal) {
    for (int i = -MARGIN; i < n + MARGIN; ++i) {
        const int inside = i >= 0 && i < n;
        x[i] = next_random(11);
        y1[i] = next_random(11);
        y2[i] = next_random(11);
        if (inside && signal == ONE_SAMPLE) {
            x[i] = 0;
        } else if (inside && signal == FULL_SCALE) {
            /* Products of about +-2^30 that cancel in pairs */
            x[i] = INT16_MIN;
            y1[i] = (i & 1) ? INT16_MAX : INT16_MIN;
            y2[i] = (i & 1) ? INT16_MIN : INT16_MAX;
        }
    }
    if (signal == ONE_SAMPLE && n > 0) {
        x[(random_state >> 8) % (uint32_t)n] = INT16_MAX;
    }
}

static int32_t reference(const int16_t* x, const int16_t* y, int n) {
    int64_t sum = 0;
    for (int i = 0; i < n; ++i) {
        sum += (int32_t)x[i] * y[i];
    }
    return (int32_t)sum;
}

static int check(int x_offset, int y1_offset, int y2_offset, int n, int signal) {
    static int16_t x_buffer[LENGTH] __attribute__((aligned(4)));
    static int16_t y1_buffer[LENGTH] __attribute__((aligned(4)));
    static int16_t y2_buffer[LENGTH] __attribute__((aligned(4)));
    int16_t* x = x_buffer + MARGIN + x_offset;
    int16_t* y1 = y1_buffer + MARGIN + y1_offset;
    int16_t* y2 = y2_buffer + MARGIN + y2_offset;
    opus_val32 sum1 = 0;
    opus_val32 sum2 = 0;

    fill(x, y1, y2, n, signal);
    dual_inner_prod(x, y1, y2, n, &sum1, &sum2, 0);
    return sum1 == reference(x, y1, n) && sum2 == reference(x, y2, n);
}

int inner_prod_test(void) {
    /* N / 2 for frames of 2.5, 5, 10, and 20 ms */
    static const int encoder_lengths[] = {60, 120, 240, 480};
    int cases = 0;
    int failures = 0;

    /* Each pointer at both alignments an int16_t can have within a 32-bit word */
    for (int offsets = 0; offsets < 8; ++offsets) {
        int failed = 0;
        for (int l = 0; l <= 64 + 4; ++l) {
            const int n = l <= 64 ? l : encoder_lengths[l - 65];
            for (int signal = 0; signal < SIGNALS; ++signal) {
                ++cases;
                failed += !check(offsets & 1, (offsets >> 1) & 1, offsets >> 2, n, signal);
            }
        }
        if (failed > 0) {
            printf("@@FAIL inner_prod x%%4=%d y1%%4=%d y2%%4=%d: %d sums differ from C\n",
                   2 * (offsets & 1), 2 * ((offsets >> 1) & 1), 2 * (offsets >> 2), failed);
        }
        failures += failed;
    }
    printf("inner_prod cases=%d failures=%d\n", cases, failures);
    return failures;
}

#endif
