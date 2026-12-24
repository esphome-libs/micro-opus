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

/* Checks silk_resampler_private_IIR_FIR(), which silk_resampler_phases.patch makes compute the
 * output one interpolation phase at a time, against upstream's loop over the output samples.
 *
 * The decoder uses it for every output rate above SILK's internal rate but twice that rate. The
 * conformance vectors decode at 48 kHz only, and they allow small differences. The host tests and
 * the QEMU firmware both run this: Xtensa builds use multiply-accumulate instructions of their own.
 */

#include "resampler_test.h"

/* Renames libopus's functions, so it goes ahead of the headers that declare them */
/* clang-format off */
#include "opus_symbol_prefix_internal.h"
/* clang-format on */

#include "SigProc_FIX.h"
#include "opus.h"
#include "resampler_private.h"
#include "resampler_rom.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define MAX_IN (16 * 20)       /* 20 ms at 16 kHz */
#define MAX_BATCH_IN (16 * 10) /* The resampler works in blocks of 10 ms */
#define MAX_OUT (48 * 20)
#define GUARD 8 /* Samples after the output that must stay as they are */

enum { NOISE, QUIET_NOISE, FULL_SCALE, IMPULSES, SIGNALS };

static uint32_t random_state = 1;

static uint32_t next_random(void) {
    random_state = random_state * 1664525U + 1013904223U;
    return random_state >> 8;
}

static void fill(int16_t* in, int n, int signal) {
    for (int i = 0; i < n; ++i) {
        const int value = (int)(next_random() & 0xFFFFU) - 0x8000;
        switch (signal) {
            case NOISE:
                in[i] = (int16_t)value;
                break;
            case QUIET_NOISE:
                in[i] = (int16_t)(value / 4096);
                break;
            case FULL_SCALE: /* Overshoots, so the filter saturates */
                in[i] = value < 0 ? INT16_MIN : INT16_MAX;
                break;
            default:
                in[i] = (int16_t)(next_random() % 16U == 0U ? value : 0);
                break;
        }
    }
}

/* Upstream's silk_resampler_private_IIR_FIR(), with a plain array for its scratch buffer */
static void reference(silk_resampler_state_struct* state, int16_t* out, const int16_t* in,
                      int length) {
    static int16_t buf[2 * MAX_BATCH_IN + RESAMPLER_ORDER_FIR_12];
    const size_t history = RESAMPLER_ORDER_FIR_12 * sizeof(int16_t);

    memcpy(buf, state->sFIR.i16, history);
    while (length > 0) {
        const int n = length < state->batchSize ? length : state->batchSize;
        silk_resampler_private_up2_HQ(state->sIIR, &buf[RESAMPLER_ORDER_FIR_12], in, n);
        for (int32_t index = 0; index < n * 0x20000; index += state->invRatio_Q16) {
            const int row = ((index & 0xFFFF) * 12) >> 16;
            const int16_t* x = &buf[index >> 16];
            int32_t sum = 0;
            for (int i = 0; i < 4; ++i) {
                sum += x[i] * silk_resampler_frac_FIR_12[row][i];
                sum += x[7 - i] * silk_resampler_frac_FIR_12[11 - row][i];
            }
            sum = silk_RSHIFT_ROUND(sum, 15);
            *out++ = (int16_t)(sum > INT16_MAX ? INT16_MAX : sum < INT16_MIN ? INT16_MIN : sum);
        }
        in += n;
        length -= n;
        memmove(buf, &buf[2 * (size_t)n], history);
    }
    memcpy(state->sFIR.i16, buf, history);
}

/* Resamples blocks of different lengths in a row, so that the state carries over */
static int check(int in_khz, int out_khz, int signal, int* cases) {
    /* The decoder passes 1 ms, then the rest of the frame */
    static const int BLOCK_MS[] = {1, 19, 1, 9, 20, 10, 2, 1, 1, 11, 5};
    static int16_t in[MAX_IN];
    static int16_t got[MAX_OUT + GUARD + 1];
    static int16_t expected[MAX_OUT + GUARD + 1];
    silk_resampler_state_struct state;
    silk_resampler_state_struct reference_state;
    int failures = 0;

    if (silk_resampler_init(&state, in_khz * 1000, out_khz * 1000, 0) != 0) {
        return 1;
    }
    reference_state = state;
    for (unsigned b = 0; b < sizeof(BLOCK_MS) / sizeof(BLOCK_MS[0]); ++b) {
        const int length = BLOCK_MS[b] * in_khz;
        const int offset = (int)(b & 1U); /* Both alignments an int16_t can have within a word */
        fill(in, length, signal);
        memset(got, 0x55, sizeof(got));
        memset(expected, 0x55, sizeof(expected));
        silk_resampler_private_IIR_FIR(&state, got + offset, in, length);
        reference(&reference_state, expected + offset, in, length);
        ++*cases;
        failures += memcmp(got, expected, sizeof(got)) != 0 ||
                    memcmp(state.sIIR, reference_state.sIIR, sizeof(state.sIIR)) != 0 ||
                    memcmp(state.sFIR.i16, reference_state.sFIR.i16, sizeof(state.sFIR.i16)) != 0;
    }
    return failures;
}

int resampler_test(void) {
    /* Every pair that needs interpolation: upsampling by anything but 2 */
    static const int RATES_KHZ[][2] = {{8, 12},  {8, 24},  {8, 48}, {12, 16},
                                       {12, 48}, {16, 24}, {16, 48}};
    int cases = 0;
    int failures = 0;

    /* The resampler's buffer is on the pseudostack, which libopus's entry points allocate */
    if (opus_ensure_pseudostack() != OPUS_OK) {
        printf("@@FAIL resampler: no memory for the pseudostack\n");
        return 1;
    }
    for (unsigned r = 0; r < sizeof(RATES_KHZ) / sizeof(RATES_KHZ[0]); ++r) {
        int failed = 0;
        for (int signal = 0; signal < SIGNALS; ++signal) {
            for (int repeat = 0; repeat < 8; ++repeat) {
                failed += check(RATES_KHZ[r][0], RATES_KHZ[r][1], signal, &cases);
            }
        }
        if (failed > 0) {
            printf("@@FAIL resampler %d to %d kHz: %d blocks differ from upstream's filter\n",
                   RATES_KHZ[r][0], RATES_KHZ[r][1], failed);
        }
        failures += failed;
    }
    printf("resampler cases=%d failures=%d\n", cases, failures);
    return failures;
}
