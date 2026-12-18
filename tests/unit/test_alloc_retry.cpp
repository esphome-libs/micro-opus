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
// the next call retries, and the decoded PCM matches a decoder that never failed.
//
// Failures are injected in the decoders' allocator through the MICRO_OPUS_TEST_HOOKS hook
// (src/test_hooks.h), which only the host test build compiles in. It fails only real allocations,
// so it also checks that a reused decoder allocates nothing for a layout it already has room for,
// and that growing to a larger layout after reset() (which frees the old state first) recovers.
// The retry also holds after a stereo stream, whose backend reset() keeps. A setup libopus rejects
// outright (an unsupported sample rate) must instead fail as OGG_OPUS_INPUT_INVALID, so a retrying
// caller can't spin.
//
// The holding buffer of a packet split across calls, and its failures, are in test_holding_buffer.

#include "micro_opus/ogg_opus_decoder.h"
#include "micro_opus/opus_packet_decoder.h"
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
constexpr uint16_t PRE_SKIP = 312;
constexpr uint64_t END_TRIM = 500;  // Samples the EOS granule position trims off the last packet
constexpr double PI = 3.14159265358979323846;  // M_PI is not standard C++

using micro_opus_test::make_ogg_page;
using micro_opus_test::make_opus_head_family0;
using micro_opus_test::make_opus_head_family1;
using micro_opus_test::make_opus_tags;
using micro_opus_test::OGG_FLAG_BOS;
using micro_opus_test::OGG_FLAG_EOS;

// A family-1 channel layout: channels decoded from stream_count streams, coupled_count of them
// stereo, through mapping (one entry per channel)
struct Layout {
    const char* name;
    uint8_t channels;
    uint8_t stream_count;
    uint8_t coupled_count;
    std::vector<uint8_t> mapping;
};

// One coupled (L/R) stream plus one mono (C) stream
const Layout LAYOUT_3CH = {"3-channel", 3, 2, 1, {0, 1, 2}};
// Two coupled streams plus two mono streams: more state than LAYOUT_3CH
const Layout LAYOUT_51 = {"5.1", 6, 4, 2, {0, 1, 2, 3, 4, 5}};

// Build an Ogg Opus stream of the layout, a distinct tone per channel, one packet per page, with
// pre-skip and end trimming. Returns empty on failure.
std::vector<uint8_t> make_multistream_stream(const Layout& layout) {
    int err = 0;
    OpusMSEncoder* enc = opus_multistream_encoder_create(
        48000, layout.channels, layout.stream_count, layout.coupled_count, layout.mapping.data(),
        OPUS_APPLICATION_AUDIO, &err);
    if (enc == nullptr || err != OPUS_OK) {
        return {};
    }

    std::vector<uint8_t> stream;
    auto append = [&stream](const std::vector<uint8_t>& page) {
        stream.insert(stream.end(), page.begin(), page.end());
    };
    append(make_ogg_page(OGG_FLAG_BOS, 0, SERIAL_NUMBER, 0,
                         make_opus_head_family1(layout.channels, layout.stream_count,
                                                layout.coupled_count, layout.mapping, PRE_SKIP)));
    append(make_ogg_page(0x00, 0, SERIAL_NUMBER, 1, make_opus_tags()));

    const size_t channels = layout.channels;
    std::vector<int16_t> pcm(static_cast<size_t>(FRAME_SIZE) * channels);
    std::vector<uint8_t> packet(8000);
    uint64_t granule = 0;
    for (int p = 0; p < NUM_PACKETS; ++p) {
        for (int i = 0; i < FRAME_SIZE; ++i) {
            const double t = static_cast<double>(p * FRAME_SIZE + i) / 48000.0;
            for (size_t c = 0; c < channels; ++c) {
                const double freq = 440.0 * (1.0 + 0.5 * static_cast<double>(c));
                pcm[static_cast<size_t>(i) * channels + c] =
                    static_cast<int16_t>(8000.0 * std::sin(2.0 * PI * freq * t));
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
    std::vector<int16_t> out(static_cast<size_t>(FRAME_SIZE) * 8);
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
    int injections_left = 0;  // Injected failures no allocation reached
    std::vector<int16_t> pcm;
};

// Feed the stream in chunk-byte pieces with the next inject_failures decoder allocations failing.
// Each failure must consume no input and produce no samples, and must come after the headers.
DecodeRun decode_stream(micro_opus::OggOpusDecoder& decoder, const std::vector<uint8_t>& stream,
                        uint8_t channels, size_t chunk, int inject_failures) {
    DecodeRun run;
    micro_opus::test_hooks::fail_decoder_allocations = inject_failures;

    std::vector<int16_t> out(static_cast<size_t>(FRAME_SIZE) * channels);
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
                break;
            }
            if (decoder.get_channels() != channels || !decoder.is_initialized()) {
                std::printf("  ERROR: allocation failure before the headers were parsed\n");
                break;
            }
            continue;
        }
        if (result != micro_opus::OGG_OPUS_OK) {
            std::printf("  ERROR: decode() returned %d at byte %zu\n", result, pos);
            break;
        }
        pos += consumed;
        run.pcm.insert(run.pcm.end(), out.begin(),
                       out.begin() + static_cast<std::ptrdiff_t>(samples * channels));
    }
    if (!run.ok && pos < stream.size()) {
        std::printf("  ERROR: stream not fully decoded\n");
    }
    run.injections_left = micro_opus::test_hooks::fail_decoder_allocations;
    micro_opus::test_hooks::fail_decoder_allocations = 0;
    return run;
}

bool check(const char* name, const DecodeRun& run, uint8_t channels, int expected_failures,
           const std::vector<int16_t>& reference) {
    std::printf("%s: %d allocation failure(s), %zu samples/channel\n", name,
                run.allocation_failures, run.pcm.size() / channels);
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

// Every injected failure must have been reached by an allocation, unless the stream is expected
// to allocate nothing
bool check_injections_used(const DecodeRun& run, int expected_left) {
    if (run.injections_left != expected_left) {
        std::printf("  ERROR: %d injected failure(s) left unreached, expected %d\n",
                    run.injections_left, expected_left);
        return false;
    }
    return true;
}

// Feed the whole stream to a decoder whose multistream setup libopus rejects. Retrying as the docs
// allow for OGG_OPUS_ALLOCATION_FAILED, it must end in OGG_OPUS_INPUT_INVALID, not spin.
bool expect_rejected(const char* name, micro_opus::OggOpusDecoder& decoder,
                     const std::vector<uint8_t>& stream, uint8_t channels) {
    std::printf("%s: ", name);
    std::vector<int16_t> out(static_cast<size_t>(FRAME_SIZE) * channels);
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

// Decode a layout's stream on a new decoder with no failures, checking it is the expected length
// and not silent. Returns empty on failure.
std::vector<int16_t> reference_decode(const Layout& layout, const std::vector<uint8_t>& stream) {
    micro_opus::OggOpusDecoder decoder;
    const DecodeRun run = decode_stream(decoder, stream, layout.channels, stream.size(), 0);
    const size_t expected_samples =
        static_cast<size_t>(NUM_PACKETS * FRAME_SIZE) - PRE_SKIP - END_TRIM;
    if (!run.ok || run.allocation_failures != 0 ||
        run.pcm.size() != expected_samples * layout.channels) {
        std::printf(
            "ERROR: %s reference decode failed or produced %zu samples/channel (want %zu)\n",
            layout.name, run.pcm.size() / layout.channels, expected_samples);
        return {};
    }
    if (std::all_of(run.pcm.begin(), run.pcm.end(), [](int16_t s) { return s == 0; })) {
        std::printf("ERROR: %s reference decode is all silence\n", layout.name);
        return {};
    }
    return run.pcm;
}

}  // namespace

int main() {
    std::printf("Testing OggOpusDecoder multistream allocation retry...\n\n");

    const std::vector<uint8_t> stream = make_multistream_stream(LAYOUT_3CH);
    const std::vector<uint8_t> stream_51 = make_multistream_stream(LAYOUT_51);
    if (stream.empty() || stream_51.empty()) {
        std::printf("ERROR: failed to build the multistream test streams\n");
        return 1;
    }
    const std::vector<int16_t> reference = reference_decode(LAYOUT_3CH, stream);
    const std::vector<int16_t> reference_51 = reference_decode(LAYOUT_51, stream_51);
    if (reference.empty() || reference_51.empty()) {
        return 1;
    }
    const uint8_t ch3 = LAYOUT_3CH.channels;
    const uint8_t ch6 = LAYOUT_51.channels;

    bool pass = true;
    {
        micro_opus::OggOpusDecoder decoder;
        const DecodeRun run = decode_stream(decoder, stream, ch3, stream.size(), 1);
        pass &= check("One failure, whole input", run, ch3, 1, reference);
        pass &= check_injections_used(run, 0);
    }
    {
        // Each failed attempt frees the state, so every retry allocates (and fails) again
        micro_opus::OggOpusDecoder decoder;
        const DecodeRun run = decode_stream(decoder, stream, ch3, 37, 3);
        pass &= check("Three failures, 37-byte chunks", run, ch3, 3, reference);
        pass &= check_injections_used(run, 0);
    }
    {
        // reset() keeps the state, so the same layout again allocates nothing: the injected
        // failure is never reached
        micro_opus::OggOpusDecoder decoder;
        pass &= check("Same layout before reset",
                      decode_stream(decoder, stream, ch3, stream.size(), 0), ch3, 0, reference);
        decoder.reset();
        const DecodeRun run = decode_stream(decoder, stream, ch3, 64, 1);
        pass &= check("Same layout after reset allocates nothing", run, ch3, 0, reference);
        pass &= check_injections_used(run, 1);
    }
    {
        // A larger layout after reset() grows the state: the old one is freed, the allocation
        // fails, and the retry allocates it fresh
        micro_opus::OggOpusDecoder decoder;
        pass &= check("3-channel before reset",
                      decode_stream(decoder, stream, ch3, stream.size(), 0), ch3, 0, reference);
        decoder.reset();
        const DecodeRun run = decode_stream(decoder, stream_51, ch6, 64, 1);
        pass &= check("One failure growing to 5.1 after reset", run, ch6, 1, reference_51);
        pass &= check_injections_used(run, 0);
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
        const DecodeRun run = decode_stream(decoder, stream, ch3, 64, 1);
        pass &= check("One failure after reset from stereo", run, ch3, 1, reference);
        pass &= check_injections_used(run, 0);
    }
    {
        // libopus rejects multistream decoding at 44.1 kHz; that is not an allocation failure
        micro_opus::OggOpusDecoder decoder(false, 44100);
        pass &= expect_rejected("Unsupported sample rate", decoder, stream, ch3);
    }

    if (!pass) {
        std::printf("\nFAIL\n");
        return 1;
    }
    std::printf("\nPASS: allocation failures are retried with no lost audio\n");
    return 0;
}
