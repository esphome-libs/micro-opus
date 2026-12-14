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

// Verifies OggOpusDecoder's multistream pseudostack guard. Built twice, each compiled with its
// library's pseudostack settings so src/pseudostack_limits.h says whether multistream streams
// decode or are rejected:
// - test_multistream_guard: the host library (OPUS_PSEUDOSTACK_SIZE, 120000 by default).
// - test_multistream_guard_small: a 16384-byte pseudostack with libopus' PUSH bound check on
//   (ENABLE_HARDENING), so an overrun aborts instead of passing.
// Streams that need the multistream decoder (a 5.1 stream, and a stereo stream with mapping family
// 1) must be rejected at their OpusHead in the small build, decode nothing, and keep returning the
// same error without consuming input. Family-0 mono and stereo streams must decode in both.
//
// The audio packets come from the checked-in fixtures in tests/data, not from the encoder: encoding
// needs more pseudostack than the small build has.

#include "micro_opus/ogg_opus_decoder.h"
#include "ogg_mux.h"
#include "pseudostack_limits.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <ios>
#include <iterator>
#include <string>
#include <vector>

// tests/CMakeLists.txt sets this. The default (not #error) keeps the static analysers, which
// compile this file without it, working; a wrong data directory fails at run time.
#ifndef MICRO_OPUS_TEST_DATA_DIR
#define MICRO_OPUS_TEST_DATA_DIR "tests/data"
#endif

namespace {

using micro_opus::OggOpusDecoder;
using micro_opus::OggOpusResult;
using micro_opus_test::make_ogg_page;
using micro_opus_test::make_opus_head_family1;
using micro_opus_test::make_opus_tags;
using micro_opus_test::OGG_FLAG_BOS;

constexpr uint32_t SERIAL = 0xBEEF;
constexpr uint32_t FRAME_SAMPLES = 960;  // 20 ms @ 48 kHz (the celt_stereo_20ms fixture)
constexpr size_t MAX_CALLS = 100000;

// What the library will do with a multistream stream, from the same header it uses
constexpr bool EXPECT_REJECTED = !micro_opus::MULTISTREAM_DECODE_FITS_PSEUDOSTACK;
#ifdef REQUIRE_MULTISTREAM_REJECTED
static_assert(EXPECT_REJECTED, "the small-pseudostack build must be too small for multistream");
#endif
// Output buffer: 120 ms at 48 kHz, up to 8 channels
constexpr size_t PCM_BUFFER_SAMPLES = static_cast<size_t>(5760) * 8;

using Bytes = std::vector<uint8_t>;

int g_failures = 0;

void check(bool condition, const char* message) {
    if (!condition) {
        std::printf("  FAIL: %s\n", message);
        ++g_failures;
    }
}

Bytes read_fixture(const char* name) {
    const std::string path = std::string(MICRO_OPUS_TEST_DATA_DIR) + "/" + name;
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        std::printf("  FAIL: cannot open %s\n", path.c_str());
        ++g_failures;
        return {};
    }
    return Bytes(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

// Split an Ogg file into its packets (single logical stream, no validation beyond bounds)
std::vector<Bytes> ogg_packets(const Bytes& file) {
    std::vector<Bytes> packets;
    Bytes current;
    size_t pos = 0;
    while (pos + 27 <= file.size()) {
        const size_t segments = file[pos + 26];
        const size_t table = pos + 27;
        size_t body = table + segments;
        if (body > file.size()) {
            break;
        }
        for (size_t i = 0; i < segments; ++i) {
            const size_t lacing = file[table + i];
            if (body + lacing > file.size()) {
                return packets;
            }
            current.insert(current.end(), file.begin() + static_cast<std::ptrdiff_t>(body),
                           file.begin() + static_cast<std::ptrdiff_t>(body + lacing));
            body += lacing;
            if (lacing < 255) {
                packets.push_back(current);
                current.clear();
            }
        }
        pos = body;
    }
    return packets;
}

// RFC 6716 Appendix B: self-delimited framing of a code 0 packet, for every stream but the last of
// a multistream packet
Bytes self_delimited(const Bytes& packet) {
    const size_t frame_len = packet.size() - 1;
    Bytes out{packet[0]};
    if (frame_len < 252) {
        out.push_back(static_cast<uint8_t>(frame_len));
    } else {
        const size_t first = 252 + (frame_len & 3);
        out.push_back(static_cast<uint8_t>(first));
        out.push_back(static_cast<uint8_t>((frame_len - first) >> 2));
    }
    out.insert(out.end(), packet.begin() + 1, packet.end());
    return out;
}

// A mapping-family-1 Ogg stream whose every stream carries the same stereo CELT packet
Bytes build_family1_stream(uint8_t channels, uint8_t streams, uint8_t coupled, const Bytes& mapping,
                           const std::vector<Bytes>& stereo_packets) {
    Bytes stream;
    auto append = [&stream](const Bytes& page) {
        stream.insert(stream.end(), page.begin(), page.end());
    };
    append(make_ogg_page(OGG_FLAG_BOS, 0, SERIAL, 0,
                         make_opus_head_family1(channels, streams, coupled, mapping)));
    append(make_ogg_page(0x00, 0, SERIAL, 1, make_opus_tags()));
    uint32_t sequence = 2;
    uint64_t granule = 0;
    for (const Bytes& packet : stereo_packets) {
        Bytes ms_packet;
        for (uint8_t s = 0; s + 1 < streams; ++s) {
            const Bytes framed = self_delimited(packet);
            ms_packet.insert(ms_packet.end(), framed.begin(), framed.end());
        }
        ms_packet.insert(ms_packet.end(), packet.begin(), packet.end());
        granule += FRAME_SAMPLES;
        append(make_ogg_page(0x00, granule, SERIAL, sequence++, ms_packet));
    }
    return stream;
}

struct DecodeOutcome {
    OggOpusResult result{micro_opus::OGG_OPUS_OK};  // First error, or OK if none
    size_t consumed{0};                             // Input consumed up to and with that call
    size_t samples{0};                              // Samples per channel decoded
};

// Feed a whole stream (as much as decode() takes per call) until it ends or errors
DecodeOutcome decode_stream(OggOpusDecoder& decoder, const Bytes& stream) {
    DecodeOutcome outcome;
    std::vector<int16_t> pcm(PCM_BUFFER_SAMPLES);
    for (size_t calls = 0; calls < MAX_CALLS; ++calls) {
        const size_t left = stream.size() - outcome.consumed;
        if (left == 0 && decoder.get_pending_samples() == 0) {
            return outcome;
        }
        size_t consumed = 0;
        size_t samples = 0;
        const OggOpusResult result =
            decoder.decode(left > 0 ? stream.data() + outcome.consumed : nullptr, left,
                           reinterpret_cast<uint8_t*>(pcm.data()), pcm.size() * sizeof(int16_t),
                           consumed, samples);
        outcome.consumed += consumed;
        outcome.samples += samples;
        if (result != micro_opus::OGG_OPUS_OK) {
            outcome.result = result;
            return outcome;
        }
        if (consumed == 0 && samples == 0) {
            outcome.result = micro_opus::OGG_OPUS_DECODE_ERROR;  // Stalled
            std::printf("  decoder stalled\n");
            return outcome;
        }
    }
    outcome.result = micro_opus::OGG_OPUS_DECODE_ERROR;
    return outcome;
}

// Family 0 streams take the raw-packet path and must decode with any pseudostack
void test_family0_fixtures(OggOpusDecoder& decoder) {
    const char* const fixtures[] = {"silk_mono_60ms.opus", "hybrid_mono_20ms.opus",
                                    "celt_stereo_20ms.opus", "celt_stereo_60ms.opus",
                                    "celt_stereo_120ms.opus"};
    for (const char* name : fixtures) {
        std::printf("Family 0: %s\n", name);
        const Bytes file = read_fixture(name);
        decoder.reset();
        const DecodeOutcome outcome = decode_stream(decoder, file);
        check(outcome.result == micro_opus::OGG_OPUS_OK, "family-0 stream decodes without error");
        check(outcome.consumed == file.size(), "family-0 stream consumed to the end");
        check(outcome.samples > 0, "family-0 stream produced audio");
    }
}

void test_multistream(OggOpusDecoder& decoder, const char* label, const Bytes& stream,
                      uint8_t channels) {
    std::printf("%s (%s expected)\n", label, EXPECT_REJECTED ? "rejection" : "decode");
    decoder.reset();
    const DecodeOutcome outcome = decode_stream(decoder, stream);
    if (!EXPECT_REJECTED) {
        check(outcome.result == micro_opus::OGG_OPUS_OK,
              "multistream stream decodes without error");
        check(outcome.consumed == stream.size(), "multistream stream consumed to the end");
        check(outcome.samples > 0, "multistream stream produced audio");
        check(decoder.get_channels() == channels, "channel count as declared");
        return;
    }

    check(outcome.result == micro_opus::OGG_OPUS_INPUT_INVALID,
          "rejected with OGG_OPUS_INPUT_INVALID");
    check(outcome.samples == 0, "no audio decoded");
    check(!decoder.is_initialized(), "rejected at OpusHead, before the headers complete");
    check(outcome.consumed < stream.size(), "rejected before reading the audio");

    // The rejection latches: the same error, and nothing consumed or decoded, however often the
    // caller retries
    constexpr int LATCH_RETRIES = 5;
    int16_t pcm[PCM_BUFFER_SAMPLES];
    for (int i = 0; i < LATCH_RETRIES; ++i) {
        size_t consumed = 1;
        size_t samples = 1;
        const OggOpusResult result =
            decoder.decode(stream.data() + outcome.consumed, stream.size() - outcome.consumed,
                           reinterpret_cast<uint8_t*>(pcm), sizeof(pcm), consumed, samples);
        check(result == micro_opus::OGG_OPUS_INPUT_INVALID, "retry returns the same error");
        check(consumed == 0, "retry consumes no input");
        check(samples == 0, "retry decodes nothing");
    }
}

}  // namespace

int main() {
    std::printf("Multistream pseudostack guard (multistream %s)\n\n",
                EXPECT_REJECTED ? "rejected" : "decodes");

    std::vector<Bytes> packets = ogg_packets(read_fixture("celt_stereo_20ms.opus"));
    if (packets.size() < 3) {
        std::printf("FAIL: celt_stereo_20ms.opus has no audio packets\n");
        return 1;
    }
    packets.erase(packets.begin(), packets.begin() + 2);  // Drop OpusHead and OpusTags
    for (const Bytes& packet : packets) {
        if (packet.empty() || (packet[0] & 0x03) != 0) {
            std::printf("FAIL: fixture packets must be single-frame (code 0)\n");
            return 1;
        }
    }

    // 5.1 in Vorbis order: FL+FR and RL+RR coupled, C and LFE mono
    const Bytes surround = build_family1_stream(6, 4, 2, {0, 4, 1, 2, 3, 5}, packets);
    // Plain stereo, but signalled with mapping family 1: still the multistream path
    const Bytes stereo_family1 = build_family1_stream(2, 1, 1, {0, 1}, packets);

    OggOpusDecoder decoder;
    test_family0_fixtures(decoder);
    test_multistream(decoder, "Family 1, 6 channels", surround, 6);
    test_multistream(decoder, "Family 1, 2 channels", stereo_family1, 2);

    // reset() clears a rejection: the same decoder goes on to decode a family-0 stream
    std::printf("Family 0 after a multistream stream\n");
    test_family0_fixtures(decoder);

    if (g_failures != 0) {
        std::printf("\n%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("\nPASS\n");
    return 0;
}
