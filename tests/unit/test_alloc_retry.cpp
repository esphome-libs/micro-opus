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

// Verifies an OggOpusDecoder multistream (channel mapping family 1) stream recovers from a failed
// decoder-state allocation: decode() returns OGG_OPUS_ALLOCATION_FAILED without consuming input,
// the next call retries, and the decoded PCM matches a decoder that never failed. Allocation
// failures are injected with the MICRO_OPUS_TEST_HOOKS hook (src/test_hooks.h), which only the
// host test build compiles in. This holds after reset() too, including when the decoder last
// decoded a mono/stereo stream and so kept that backend. A setup libopus rejects outright (an
// unsupported sample rate) must instead fail as OGG_OPUS_INPUT_INVALID, so a retrying caller can't
// spin.

#include "micro_opus/ogg_opus_decoder.h"
#include "ogg_mux.h"
#include "opus.h"
#include "opus_multistream.h"
#include "test_hooks.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

constexpr uint32_t SERIAL_NUMBER = 4242;
constexpr int FRAME_SIZE = 960;  // 20 ms @ 48 kHz
constexpr int NUM_PACKETS = 12;
constexpr uint8_t NUM_CHANNELS = 3;  // One coupled (L/R) stream plus one mono (C) stream
constexpr uint8_t STREAM_COUNT = 2;
constexpr uint8_t COUPLED_COUNT = 1;
constexpr uint16_t PRE_SKIP = 312;
constexpr uint64_t END_TRIM = 500;  // Samples the EOS granule position trims off the last packet
constexpr double PI = 3.14159265358979323846;  // M_PI is not standard C++

using micro_opus_test::make_ogg_page;
using micro_opus_test::make_opus_head_family0;
using micro_opus_test::make_opus_head_family1;
using micro_opus_test::make_opus_tags;
using micro_opus_test::OGG_FLAG_BOS;
using micro_opus_test::OGG_FLAG_EOS;

// Build a 3-channel family-1 Ogg Opus stream of distinct tones per channel, one packet per page,
// with pre-skip and end trimming. Returns empty on failure.
std::vector<uint8_t> make_multistream_stream() {
    const unsigned char mapping[NUM_CHANNELS] = {0, 1, 2};
    int err = 0;
    OpusMSEncoder* enc = opus_multistream_encoder_create(
        48000, NUM_CHANNELS, STREAM_COUNT, COUPLED_COUNT, mapping, OPUS_APPLICATION_AUDIO, &err);
    if (enc == nullptr || err != OPUS_OK) {
        return {};
    }

    std::vector<uint8_t> stream;
    auto append = [&stream](const std::vector<uint8_t>& page) {
        stream.insert(stream.end(), page.begin(), page.end());
    };
    append(make_ogg_page(
        OGG_FLAG_BOS, 0, SERIAL_NUMBER, 0,
        make_opus_head_family1(NUM_CHANNELS, STREAM_COUNT, COUPLED_COUNT, {0, 1, 2}, PRE_SKIP)));
    append(make_ogg_page(0x00, 0, SERIAL_NUMBER, 1, make_opus_tags()));

    const double freqs[NUM_CHANNELS] = {440.0, 660.0, 990.0};
    std::vector<int16_t> pcm(static_cast<size_t>(FRAME_SIZE) * NUM_CHANNELS);
    std::vector<uint8_t> packet(4000);
    uint64_t granule = 0;
    for (int p = 0; p < NUM_PACKETS; ++p) {
        for (int i = 0; i < FRAME_SIZE; ++i) {
            const double t = static_cast<double>(p * FRAME_SIZE + i) / 48000.0;
            for (size_t c = 0; c < NUM_CHANNELS; ++c) {
                pcm[static_cast<size_t>(i) * NUM_CHANNELS + c] =
                    static_cast<int16_t>(8000.0 * std::sin(2.0 * PI * freqs[c] * t));
            }
        }
        const int bytes = opus_multistream_encode(enc, pcm.data(), FRAME_SIZE, packet.data(),
                                                  static_cast<opus_int32>(packet.size()));
        if (bytes < 0) {
            opus_multistream_encoder_destroy(enc);
            return {};
        }
        granule += FRAME_SIZE;
        const bool last = (p == NUM_PACKETS - 1);
        append(make_ogg_page(last ? OGG_FLAG_EOS : 0x00, last ? granule - END_TRIM : granule,
                             SERIAL_NUMBER, static_cast<uint32_t>(p + 2),
                             std::vector<uint8_t>(packet.begin(), packet.begin() + bytes)));
    }
    opus_multistream_encoder_destroy(enc);
    return stream;
}

// Build a short family-0 stereo Ogg Opus stream (a tone), one packet per page. Returns empty on
// failure.
std::vector<uint8_t> make_stereo_stream() {
    int err = 0;
    OpusEncoder* enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &err);
    if (enc == nullptr || err != OPUS_OK) {
        return {};
    }
    std::vector<uint8_t> stream;
    auto append = [&stream](const std::vector<uint8_t>& page) {
        stream.insert(stream.end(), page.begin(), page.end());
    };
    append(make_ogg_page(OGG_FLAG_BOS, 0, SERIAL_NUMBER, 0, make_opus_head_family0(2, PRE_SKIP)));
    append(make_ogg_page(0x00, 0, SERIAL_NUMBER, 1, make_opus_tags()));

    std::vector<int16_t> pcm(static_cast<size_t>(FRAME_SIZE) * 2);
    std::vector<uint8_t> packet(4000);
    constexpr int STEREO_PACKETS = 4;
    for (int p = 0; p < STEREO_PACKETS; ++p) {
        for (int i = 0; i < FRAME_SIZE; ++i) {
            const double t = static_cast<double>(p * FRAME_SIZE + i) / 48000.0;
            const auto sample = static_cast<int16_t>(8000.0 * std::sin(2.0 * PI * 550.0 * t));
            pcm[static_cast<size_t>(i) * 2] = sample;
            pcm[static_cast<size_t>(i) * 2 + 1] = sample;
        }
        const int bytes = opus_encode(enc, pcm.data(), FRAME_SIZE, packet.data(),
                                      static_cast<opus_int32>(packet.size()));
        if (bytes < 0) {
            opus_encoder_destroy(enc);
            return {};
        }
        const bool last = (p == STEREO_PACKETS - 1);
        append(make_ogg_page(last ? OGG_FLAG_EOS : 0x00, static_cast<uint64_t>(p + 1) * FRAME_SIZE,
                             SERIAL_NUMBER, static_cast<uint32_t>(p + 2),
                             std::vector<uint8_t>(packet.begin(), packet.begin() + bytes)));
    }
    opus_encoder_destroy(enc);
    return stream;
}

// Decode a whole stream with no failures injected; true if every call succeeded and it produced
// audio.
bool decode_cleanly(micro_opus::OggOpusDecoder& decoder, const std::vector<uint8_t>& stream) {
    std::vector<int16_t> out(static_cast<size_t>(FRAME_SIZE) * NUM_CHANNELS);
    size_t pos = 0;
    size_t total = 0;
    for (int guard = 0; guard < 10000 && pos < stream.size(); ++guard) {
        size_t consumed = 0;
        size_t samples = 0;
        if (decoder.decode(stream.data() + pos, stream.size() - pos,
                           reinterpret_cast<uint8_t*>(out.data()), out.size() * sizeof(int16_t),
                           consumed, samples) != micro_opus::OGG_OPUS_OK) {
            return false;
        }
        pos += consumed;
        total += samples;
    }
    return pos == stream.size() && total > 0;
}

struct DecodeRun {
    bool ok = false;
    int allocation_failures = 0;
    std::vector<int16_t> pcm;
};

// Feed the stream in chunk-byte pieces, injecting inject_failures multistream allocation failures.
// Each failure must consume no input and produce no samples, and must come after the headers.
DecodeRun decode_stream(micro_opus::OggOpusDecoder& decoder, const std::vector<uint8_t>& stream,
                        size_t chunk, int inject_failures) {
    DecodeRun run;
    micro_opus::test_hooks::fail_multistream_allocations = inject_failures;

    std::vector<int16_t> out(static_cast<size_t>(FRAME_SIZE) * NUM_CHANNELS);
    size_t pos = 0;
    for (int guard = 0; guard < 100000; ++guard) {
        if (pos >= stream.size()) {
            run.ok = true;
            break;
        }
        const size_t len = std::min(chunk, stream.size() - pos);
        size_t consumed = 0;
        size_t samples = 0;
        const micro_opus::OggOpusResult result =
            decoder.decode(stream.data() + pos, len, reinterpret_cast<uint8_t*>(out.data()),
                           out.size() * sizeof(int16_t), consumed, samples);
        if (result == micro_opus::OGG_OPUS_ALLOCATION_FAILED) {
            ++run.allocation_failures;
            if (consumed != 0 || samples != 0) {
                std::printf(
                    "  ERROR: allocation failure consumed %zu bytes, produced %zu samples\n",
                    consumed, samples);
                return run;
            }
            if (decoder.get_channels() != NUM_CHANNELS || !decoder.is_initialized()) {
                std::printf("  ERROR: allocation failure before the headers were parsed\n");
                return run;
            }
            continue;
        }
        if (result != micro_opus::OGG_OPUS_OK) {
            std::printf("  ERROR: decode() returned %d at byte %zu\n", result, pos);
            return run;
        }
        pos += consumed;
        run.pcm.insert(run.pcm.end(), out.begin(),
                       out.begin() + static_cast<std::ptrdiff_t>(samples * NUM_CHANNELS));
    }
    if (!run.ok) {
        std::printf("  ERROR: decoder made no progress\n");
    }
    if (micro_opus::test_hooks::fail_multistream_allocations != 0) {
        std::printf("  ERROR: %d injected failures never reached\n",
                    micro_opus::test_hooks::fail_multistream_allocations);
        run.ok = false;
    }
    micro_opus::test_hooks::fail_multistream_allocations = 0;
    return run;
}

// Feed the whole stream to a decoder whose multistream setup libopus rejects. Retrying as the docs
// allow for OGG_OPUS_ALLOCATION_FAILED, it must end in OGG_OPUS_INPUT_INVALID, not spin.
bool expect_rejected(const char* name, micro_opus::OggOpusDecoder& decoder,
                     const std::vector<uint8_t>& stream) {
    std::printf("%s: ", name);
    std::vector<int16_t> out(static_cast<size_t>(FRAME_SIZE) * NUM_CHANNELS);
    size_t pos = 0;
    for (int call = 0; call < 1000; ++call) {
        size_t consumed = 0;
        size_t samples = 0;
        const micro_opus::OggOpusResult result = decoder.decode(
            stream.data() + pos, stream.size() - pos, reinterpret_cast<uint8_t*>(out.data()),
            out.size() * sizeof(int16_t), consumed, samples);
        pos += consumed;
        if (result == micro_opus::OGG_OPUS_INPUT_INVALID) {
            std::printf("rejected with OGG_OPUS_INPUT_INVALID after %d call(s)\n", call + 1);
            return true;
        }
        if (result != micro_opus::OGG_OPUS_OK && result != micro_opus::OGG_OPUS_ALLOCATION_FAILED) {
            std::printf("\n  ERROR: decode() returned %d, want OGG_OPUS_INPUT_INVALID\n", result);
            return false;
        }
        if (samples > 0 || pos >= stream.size()) {
            std::printf("\n  ERROR: stream was decoded instead of rejected\n");
            return false;
        }
    }
    std::printf("\n  ERROR: still not rejected after 1000 calls (retry loop never ends)\n");
    return false;
}

bool check(const char* name, const DecodeRun& run, int expected_failures,
           const std::vector<int16_t>& reference) {
    std::printf("%s: %d allocation failure(s), %zu samples/channel\n", name,
                run.allocation_failures, run.pcm.size() / NUM_CHANNELS);
    if (!run.ok) {
        return false;
    }
    if (run.allocation_failures != expected_failures) {
        std::printf("  ERROR: expected %d allocation failure(s)\n", expected_failures);
        return false;
    }
    if (run.pcm != reference) {
        std::printf("  ERROR: PCM differs from the reference decode\n");
        return false;
    }
    return true;
}

}  // namespace

int main() {
    std::printf("Testing OggOpusDecoder multistream allocation retry...\n\n");

    const std::vector<uint8_t> stream = make_multistream_stream();
    if (stream.empty()) {
        std::printf("ERROR: failed to build the multistream test stream\n");
        return 1;
    }

    micro_opus::OggOpusDecoder reference_decoder;
    const DecodeRun reference = decode_stream(reference_decoder, stream, stream.size(), 0);
    const size_t expected_samples =
        static_cast<size_t>(NUM_PACKETS * FRAME_SIZE) - PRE_SKIP - END_TRIM;
    if (!reference.ok || reference.allocation_failures != 0 ||
        reference.pcm.size() != expected_samples * NUM_CHANNELS) {
        std::printf("ERROR: reference decode failed or produced %zu samples/channel (want %zu)\n",
                    reference.pcm.size() / NUM_CHANNELS, expected_samples);
        return 1;
    }
    if (std::all_of(reference.pcm.begin(), reference.pcm.end(), [](int16_t s) { return s == 0; })) {
        std::printf("ERROR: reference decode is all silence\n");
        return 1;
    }

    bool pass = true;
    {
        micro_opus::OggOpusDecoder decoder;
        pass &= check("One failure, whole input", decode_stream(decoder, stream, stream.size(), 1),
                      1, reference.pcm);
    }
    {
        micro_opus::OggOpusDecoder decoder;
        pass &= check("Three failures, 37-byte chunks", decode_stream(decoder, stream, 37, 3), 3,
                      reference.pcm);
    }
    {
        // After reset() the state is rebuilt for the next stream; a failure there recovers too
        micro_opus::OggOpusDecoder decoder;
        pass &= check("First stream before reset", decode_stream(decoder, stream, stream.size(), 0),
                      0, reference.pcm);
        decoder.reset();
        pass &= check("One failure after reset", decode_stream(decoder, stream, 64, 1), 1,
                      reference.pcm);
    }

    {
        // libopus rejects multistream decoding at 44.1 kHz; that is not an allocation failure
        micro_opus::OggOpusDecoder decoder(false, 44100);
        pass &= expect_rejected("Unsupported sample rate", decoder, stream);
    }
    {
        // reset() keeps the mono/stereo backend; the multistream stream after it must still set
        // up (and retry) its own state rather than reuse the idle stereo one
        const std::vector<uint8_t> stereo = make_stereo_stream();
        micro_opus::OggOpusDecoder decoder;
        const bool stereo_ok = !stereo.empty() && decode_cleanly(decoder, stereo);
        std::printf("Stereo stream before reset: %s\n", stereo_ok ? "decoded" : "FAILED");
        pass &= stereo_ok;
        decoder.reset();
        pass &= check("One failure after reset from stereo", decode_stream(decoder, stream, 64, 1),
                      1, reference.pcm);
    }

    if (!pass) {
        std::printf("\nFAIL\n");
        return 1;
    }
    std::printf("\nPASS: multistream allocation failures are retried with no lost audio\n");
    return 0;
}
