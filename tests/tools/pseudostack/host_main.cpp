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

// Host driver for the pseudostack probe. Runs a case profile across worker threads (each has its
// own probe and auxiliary pseudostack) and prints one CSV line per case.
//
//   pseudostack_probe_fixed --profile full --threads 8 > host-fixed.csv

#include "probe.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern "C" uint64_t probe_now_us(void) {
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
}

int main(int argc, char** argv) {
    std::string profile = "quick";
    std::string variant = PROBE_VARIANT;
    unsigned threads = std::thread::hardware_concurrency();
    size_t probe_size = 512 * 1024;
    size_t aux_size = 512 * 1024;
    probe::Options opt;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&](void) -> const char* {
            if (i + 1 >= argc) {
                fprintf(stderr, "missing value for %s\n", a.c_str());
                exit(2);
            }
            return argv[++i];
        };
        if (a == "--profile") {
            profile = next();
        } else if (a == "--threads") {
            threads = static_cast<unsigned>(atoi(next()));
        } else if (a == "--variant") {
            variant = next();
        } else if (a == "--speech") {
            opt.speech_s = static_cast<float>(atof(next()));
        } else if (a == "--music") {
            opt.music_s = static_cast<float>(atof(next()));
        } else if (a == "--no-verify") {
            opt.verify = false;
        } else if (a == "--probe-size") {
            probe_size = static_cast<size_t>(atol(next()));
        } else {
            fprintf(stderr,
                    "usage: %s [--profile full|encode|decode|device|quick] [--threads N]\n"
                    "          [--variant NAME] [--speech S] [--music S] [--no-verify]\n"
                    "          [--probe-size BYTES]\n",
                    argv[0]);
            return 2;
        }
    }
    if (threads == 0) {
        threads = 1;
    }

    std::vector<probe::Case> cases;
    probe::build_cases(profile.c_str(), cases);
    fprintf(stderr,
            "%s: %zu cases, %u threads, GLOBAL_STACK_SIZE=%zu, state enc=%zu/%zu dec=%zu/%zu\n",
            variant.c_str(), cases.size(), threads, probe_global_stack_size(),
            probe::encoder_state_bytes(1), probe::encoder_state_bytes(2),
            probe::decoder_state_bytes(1), probe::decoder_state_bytes(2));

    printf("%s\n", probe::csv_header());
    std::atomic<size_t> next_case{0};
    std::atomic<size_t> done{0};
    std::mutex out_mutex;
    const auto t0 = std::chrono::steady_clock::now();

    auto worker = [&]() {
        std::vector<char> probe_buf(probe_size + 16);
        std::vector<char> aux_buf(aux_size + 16);
        probe::Buffers buf = {probe_buf.data(), probe_size, aux_buf.data(), aux_size};
        char line[512];
        for (size_t i = next_case++; i < cases.size(); i = next_case++) {
            const probe::Result r = probe::run_case(cases[i], buf, opt);
            probe::csv_line(line, sizeof(line), variant.c_str(), cases[i], r);
            std::lock_guard<std::mutex> lock(out_mutex);
            printf("%s\n", line);
            const size_t n = ++done;
            if (n % 500 == 0 || n == cases.size()) {
                const double s =
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                fprintf(stderr, "  %zu/%zu (%.0f s)\n", n, cases.size(), s);
            }
        }
    };

    std::vector<std::thread> pool;
    for (unsigned t = 0; t < threads; ++t) {
        pool.emplace_back(worker);
    }
    for (auto& t : pool) {
        t.join();
    }
    return 0;
}
