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

// On-target pseudostack probe. Runs the "device" case profile (see probe.cpp) on one worker task
// and prints one CSV line per case between PROBE_BEGIN and PROBE_DONE markers; capture.py on the
// host collects them.
//
// Besides the pseudostack, every measured libopus call also gets its native task-stack use
// measured: the worker's stack below the call site is painted right before the call and scanned
// right after.

#include "esp_chip_info.h"
#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "probe.h"
#include "sdkconfig.h"

#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <vector>

#ifndef PROBE_PROFILE
#define PROBE_PROFILE "device"
#endif

#ifdef CONFIG_OPUS_FLOATING_POINT
#define PROBE_ARITH "float"
#else
#define PROBE_ARITH "fixed"
#endif

extern "C" uint64_t probe_now_us(void) {
    return static_cast<uint64_t>(esp_timer_get_time());
}

namespace {

constexpr size_t WORKER_STACK = 32 * 1024;
// Sized from the host sweeps (fixed: 47 KB probe / 44 KB aux peak; float: 104 KB / 100 KB) with
// headroom, and small enough to fit internal RAM, where the codec runs much faster than in PSRAM.
#ifdef CONFIG_OPUS_FLOATING_POINT
constexpr size_t PROBE_WANT = 144 * 1024;
constexpr size_t AUX_WANT = 128 * 1024;
#else
constexpr size_t PROBE_WANT = 96 * 1024;
constexpr size_t AUX_WANT = 64 * 1024;
#endif
// Painting stops this far below the hook's own stack pointer, clear of the frames memset and the
// hook itself push; the measured depth is counted from the hook's stack pointer.
constexpr size_t PAINT_MARGIN = 512;
constexpr uint8_t STACK_PAINT = 0x5A;
// Left untouched at the bottom of the stack: FreeRTOS's 16-byte overflow canary (checked at every
// context switch) and the 32-byte region of the optional end-of-stack watchpoint.
constexpr size_t STACK_GUARD = 32;

uint8_t* g_stack_lo = nullptr;
uint8_t* g_paint_top = nullptr;
uintptr_t g_call_sp = 0;

void stack_pre(void) {
    g_call_sp = reinterpret_cast<uintptr_t>(esp_cpu_get_sp());
    g_paint_top = reinterpret_cast<uint8_t*>(g_call_sp - PAINT_MARGIN);
    memset(g_stack_lo, STACK_PAINT, static_cast<size_t>(g_paint_top - g_stack_lo));
}

uint32_t stack_post(void) {
    const uint8_t* p = g_stack_lo;
    while (p < g_paint_top && *p == STACK_PAINT) {
        ++p;
    }
    if (p == g_paint_top) {
        return 0;
    }
    return static_cast<uint32_t>(g_call_sp - reinterpret_cast<uintptr_t>(p));
}

// Allocate `want` bytes, preferring internal RAM when it leaves `reserve` free, then PSRAM, then
// whatever internal block is left.
char* alloc_buffer(size_t want, size_t reserve, size_t& got, const char*& where) {
    const size_t internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (internal >= want + reserve) {
        got = want;
        where = "internal";
        return static_cast<char*>(heap_caps_malloc(want, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    }
    if (heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) >= want) {
        got = want;
        where = "psram";
        return static_cast<char*>(heap_caps_malloc(want, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    got = (internal > reserve) ? internal - reserve : 0;
    got &= ~static_cast<size_t>(15);
    where = "internal(partial)";
    return got > 0
               ? static_cast<char*>(heap_caps_malloc(got, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT))
               : nullptr;
}

void worker(void* arg) {
    (void)arg;
    g_stack_lo = pxTaskGetStackStart(nullptr) + STACK_GUARD;

    char variant[48];
    snprintf(variant, sizeof(variant), "%s-%s", CONFIG_IDF_TARGET, PROBE_ARITH);

    // libopus state (heap) first, so the buffers below see what a real application leaves
    printf("free: internal=%u (largest %u) psram=%u (largest %u)\n",
           static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
           static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
           static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
           static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)));

    probe::Buffers buf = {};
    const char* probe_where = "";
    const char* aux_where = "";
    // Leave some internal RAM for small allocations; libopus state, the Ogg demuxer and other
    // large mallocs go to PSRAM (CONFIG_SPIRAM_USE_MALLOC)
    buf.probe = alloc_buffer(PROBE_WANT, 24 * 1024, buf.probe_size, probe_where);
    buf.aux = alloc_buffer(AUX_WANT, 24 * 1024, buf.aux_size, aux_where);
    printf("variant=%s profile=%s GLOBAL_STACK_SIZE=%u probe=%u(%s) aux=%u(%s)\n", variant,
           PROBE_PROFILE, static_cast<unsigned>(probe_global_stack_size()),
           static_cast<unsigned>(buf.probe_size), probe_where, static_cast<unsigned>(buf.aux_size),
           aux_where);
    printf("state: enc mono=%u stereo=%u, dec mono=%u stereo=%u\n",
           static_cast<unsigned>(probe::encoder_state_bytes(1)),
           static_cast<unsigned>(probe::encoder_state_bytes(2)),
           static_cast<unsigned>(probe::decoder_state_bytes(1)),
           static_cast<unsigned>(probe::decoder_state_bytes(2)));
    if (buf.probe == nullptr || buf.aux == nullptr) {
        printf("PROBE_FAILED buffer allocation\n");
        vTaskDelete(nullptr);
        return;
    }

    std::vector<probe::Case> cases;
    probe::build_cases(PROBE_PROFILE, cases);
    probe::Options opt;
#ifdef PROBE_SPEECH_S
    opt.speech_s = static_cast<float>(PROBE_SPEECH_S);
    opt.music_s = static_cast<float>(PROBE_MUSIC_S);
#endif
    opt.hooks.pre = stack_pre;
    opt.hooks.post = stack_post;

    printf("PROBE_BEGIN %u cases, %.2f s speech + %.2f s music\n",
           static_cast<unsigned>(cases.size()), static_cast<double>(opt.speech_s),
           static_cast<double>(opt.music_s));
    printf("%s\n", probe::csv_header());
    const int64_t t0 = esp_timer_get_time();
    char line[320];
    for (size_t i = 0; i < cases.size(); ++i) {
        const probe::Result r = probe::run_case(cases[i], buf, opt);
        probe::csv_line(line, sizeof(line), variant, cases[i], r);
        printf("%s\n", line);
        if ((i + 1) % 100 == 0) {
            printf("# progress %u/%u %" PRId64 " s, min free internal %u\n",
                   static_cast<unsigned>(i + 1), static_cast<unsigned>(cases.size()),
                   (esp_timer_get_time() - t0) / 1000000,
                   static_cast<unsigned>(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL)));
        }
    }
    printf("worker stack high-water: %u of %u bytes unused\n",
           static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)),
           static_cast<unsigned>(WORKER_STACK));
    printf("PROBE_DONE %" PRId64 " s\n", (esp_timer_get_time() - t0) / 1000000);
    vTaskDelete(nullptr);
}

}  // namespace

extern "C" void app_main(void) {
    esp_chip_info_t info;
    esp_chip_info(&info);
    printf("chip %s rev %u.%u, %u cores\n", CONFIG_IDF_TARGET, info.revision / 100,
           info.revision % 100, info.cores);
    xTaskCreatePinnedToCore(worker, "probe", WORKER_STACK, nullptr, 5, nullptr, 0);
}
