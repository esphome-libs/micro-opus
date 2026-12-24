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

// Checks the floating-point build's shortcut for plain SILK frames
// (patches/diffs/silk_int16_output.patch): opus_decode(), opus_decode_single_frame() and
// opus_decode_single_frame_part() write SILK's 16-bit output to the caller without a trip through
// floating point, if nothing else can change it.
//
// The reference is the path the shortcut skips, put together from functions that never take it:
// opus_decode_float(), opus_pcm_soft_clip() with the test's own memory, and a conversion to 16
// bits. Every sample, return value, final range and packet duration must match. The streams switch
// between SILK, hybrid, CELT, mono and stereo every few packets and are loud enough to soft-clip.
// They are decoded at every rate, to mono and stereo, with packets lost, concealed, recovered from
// FEC or left out unnoticed, and with the output gain changing between packets.
//
// The library's test hook counts how often the shortcut is taken: never where the gain, the
// clipping curve, FEC or concealment rule it out, and always on a stream that is SILK throughout.
// Counters check that the streams contain the cases the shortcut has to stay away from. The hash
// that each function's output ends with is for comparing two versions of the library.

#include "opus.h"
#include "test_hooks.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <random>
#include <vector>

namespace {

constexpr opus_int32 ENCODER_RATE = 48000;
constexpr double PI = 3.14159265358979323846;

// From libopus's private header (src/opus_private.h), as its own tests use them
constexpr int SET_FORCE_MODE_REQUEST = 11002;
constexpr int MODE_SILK_ONLY = 1000;
constexpr int MODE_HYBRID = 1001;
constexpr int MODE_CELT_ONLY = 1002;

// Valgrind builds of the library never take the shortcut (silk_int16_start()). Define this for the
// C++ sources too, not just the C ones.
#ifdef ENABLE_VALGRIND
constexpr bool HAS_SHORTCUT = false;
#else
constexpr bool HAS_SHORTCUT = true;
#endif

int g_failures = 0;

void fail(const char* stream, const char* function, size_t packet, const char* what) {
    // One line per kind of failure is plenty; a broken decoder fails thousands of times
    if (++g_failures <= 20) {
        std::printf("  FAIL: %s, %s, packet %zu: %s\n", stream, function, packet, what);
    }
}

using Packet = std::vector<uint8_t>;

bool is_silk(uint8_t toc) {
    return (toc & 0x80U) == 0 && (toc & 0x60U) != 0x60U;
}

struct EncoderDeleter {
    void operator()(OpusEncoder* encoder) const {
        opus_encoder_destroy(encoder);
    }
};
struct DecoderDeleter {
    void operator()(OpusDecoder* decoder) const {
        opus_decoder_destroy(decoder);
    }
};
using Decoder = std::unique_ptr<OpusDecoder, DecoderDeleter>;

// ctl requests with an opus_int32 argument, without the C-style casts of libopus's macros
int set(OpusEncoder* encoder, int request, opus_int32 value) {
    return opus_encoder_ctl(encoder, request, value);
}

struct Stream {
    const char* name = "";
    int frame_samples = 0;       // Per packet, at 48 kHz
    std::array<int, 4> modes{};  // To pick from, for a few packets at a time
    double amplitude = 0.0;      // 1 is full scale; more is clipped before encoding
    double frequency = 0.0;      // Of the main tone; low ones stay on one side for a frame
    bool steady = false;         // Keep the first mode, bandwidth and channels: no redundancy
    std::vector<Packet> packets = {};
};

void encode(Stream& stream, uint32_t seed) {
    constexpr int PACKETS = 20;
    std::mt19937 random(seed);
    int err = 0;
    std::unique_ptr<OpusEncoder, EncoderDeleter> encoder(
        opus_encoder_create(ENCODER_RATE, 2, OPUS_APPLICATION_AUDIO, &err));
    if (err != OPUS_OK) {
        fail(stream.name, "encoder", 0, "not created");
        return;
    }
    set(encoder.get(), OPUS_SET_COMPLEXITY_REQUEST, 3);
    set(encoder.get(), OPUS_SET_INBAND_FEC_REQUEST, 1);
    set(encoder.get(), OPUS_SET_PACKET_LOSS_PERC_REQUEST, 25);

    std::vector<float> pcm(static_cast<size_t>(stream.frame_samples) * 2);
    Packet packet(4000);
    int left = 0;
    double gain_left = 1.0;
    double gain_right = 1.0;
    for (int p = 0; p < PACKETS; ++p) {
        if (stream.steady ? p == 0 : left-- == 0) {
            left = static_cast<int>(random() % 5);
            const int mode = stream.modes.at(random() % stream.modes.size());
            // One side quiet at times, so the channels don't always clip together
            const auto quiet = random() % 3;
            gain_left = stream.amplitude * (quiet == 0 ? 0.1 : 1.0);
            gain_right = stream.amplitude * (quiet == 1 ? 0.1 : 1.0);
            // The encoder makes SILK hybrid above wideband and hybrid SILK below it
            const int bandwidth = mode == MODE_SILK_ONLY
                                      ? OPUS_BANDWIDTH_NARROWBAND + static_cast<int>(random() % 3)
                                      : OPUS_BANDWIDTH_FULLBAND;
            set(encoder.get(), SET_FORCE_MODE_REQUEST, mode);
            set(encoder.get(), OPUS_SET_BANDWIDTH_REQUEST, bandwidth);
            set(encoder.get(), OPUS_SET_FORCE_CHANNELS_REQUEST, 1 + static_cast<int>(random() % 2));
            set(encoder.get(), OPUS_SET_BITRATE_REQUEST,
                24000 + 8000 * static_cast<int>(random() % 4));
        }
        for (int i = 0; i < stream.frame_samples; ++i) {
            const double t = static_cast<double>(p * stream.frame_samples + i) / ENCODER_RATE;
            const double tone = std::sin(2.0 * PI * stream.frequency * t);
            const double voice =
                0.2 * std::sin(2.0 * PI * 170.0 * t) * std::sin(2.0 * PI * 3.0 * t);
            const auto at = static_cast<size_t>(i) * 2;
            pcm[at] = static_cast<float>(std::max(-1.0, std::min(1.0, gain_left * (tone + voice))));
            pcm[at + 1] = static_cast<float>(
                std::max(-1.0, std::min(1.0, gain_right * (0.8 * tone - voice))));
        }
        const int len = opus_encode_float(encoder.get(), pcm.data(), stream.frame_samples,
                                          packet.data(), static_cast<opus_int32>(packet.size()));
        if (len <= 0) {
            fail(stream.name, "encoder", static_cast<size_t>(p), opus_strerror(len));
            return;
        }
        stream.packets.emplace_back(packet.begin(), packet.begin() + len);
    }
}

enum Function : uint8_t { DECODE, SINGLE_FRAME, FRAME_PART, MIXED_WITH_FLOAT, FUNCTIONS };
constexpr std::array<const char*, FUNCTIONS> FUNCTION_NAMES = {
    "opus_decode", "opus_decode_single_frame", "opus_decode_single_frame_part",
    "opus_decode mixed with opus_decode_float"};

enum Loss : uint8_t { NO_LOSS, CONCEALED, FEC, UNNOTICED, LOSSES };

struct Coverage {
    int silk = 0;            // Plain SILK frames after plain SILK frames
    int clip_continues = 0;  // The same, with a soft clipping curve left to continue
    int gain = 0;            // The same, with an output gain
    int clipped = 0;         // Packets that soft-clip
    int shortcut = 0;        // Times the shortcut was taken
};

uint64_t hash(uint64_t h, const void* data, size_t bytes) {
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < bytes; ++i) {
        h = (h ^ p[i]) * 1099511628211U;
    }
    return h;
}

// Decodes a stream with one of the functions and with the reference
class Comparison {
public:
    Comparison(const Stream& stream, Function function, opus_int32 rate, int channels)
        : stream_(stream), function_(function), rate_(rate), channels_(channels) {
        int err_a = 0;
        int err_b = 0;
        tested_.reset(opus_decoder_create(rate, channels, &err_a));
        reference_.reset(opus_decoder_create(rate, channels, &err_b));
        if (err_a != OPUS_OK || err_b != OPUS_OK) {
            fail(stream.name, "decoder", 0, "not created");
        }
        got_.resize(static_cast<size_t>(max_samples()) * static_cast<size_t>(channels));
        expected_.resize(got_.size());
        float_.resize(got_.size());
        float_got_.resize(got_.size());
    }

    void run(Loss loss, bool change_gain, uint32_t seed, Coverage& coverage, uint64_t& h) {
        std::mt19937 random(seed);
        const int packet_samples = stream_.frame_samples / (ENCODER_RATE / rate_);
        for (index_ = 0; index_ < stream_.packets.size(); ++index_) {
            const Packet& packet = stream_.packets[index_];
            if (change_gain && random() % 4 == 0) {
                // About +12 dB, or none
                gain_ = gain_ == 0 ? 3000 : 0;
                opus_decoder_ctl(tested_.get(), OPUS_SET_GAIN_REQUEST, gain_);
                opus_decoder_ctl(reference_.get(), OPUS_SET_GAIN_REQUEST, gain_);
            }
            if (loss != NO_LOSS && random() % 4 == 0 && index_ + 1 < stream_.packets.size()) {
                if (loss == CONCEALED && random() % 2 == 0) {
                    // A packet without a frame's bytes, which libopus conceals too
                    const Packet empty(1, static_cast<uint8_t>(packet[0] & 0xFCU));
                    count(empty, coverage);
                    decode(empty, coverage, h);
                } else if (loss == CONCEALED) {
                    conceal(nullptr, packet_samples, h);
                } else if (loss == FEC) {
                    // Sometimes for a little more than the packet, which is concealed first
                    const int more = random() % 2 == 0 ? rate_ / 200 : 0;
                    conceal(&stream_.packets[index_ + 1], packet_samples + more, h);
                }
                continue;
            }
            count(packet, coverage);
            decode(packet, coverage, h);
        }
    }

private:
    int max_samples() const {
        return rate_ * 125 / 1000;  // 120 ms, and 5 more to conceal
    }

    void count(const Packet& packet, Coverage& coverage) {
        const bool silk = is_silk(packet[0]);
        if (silk && previous_silk_) {
            ++coverage.silk;
            if (memory_[0] != 0.0F || memory_[1] != 0.0F) {
                ++coverage.clip_continues;
            }
            if (gain_ != 0) {
                ++coverage.gain;
            }
        }
        previous_silk_ = silk;
    }

    // A lost packet, or the FEC copy of it in the next one. libopus doesn't soft-clip either.
    void conceal(const Packet* next, int samples, uint64_t& h) {
        const uint8_t* data = next != nullptr ? next->data() : nullptr;
        const auto len = static_cast<opus_int32>(next != nullptr ? next->size() : 0);
        const int fec = next != nullptr ? 1 : 0;
        const int shortcuts_before = micro_opus_silk_int16_outputs;
        const int ret = opus_decode(tested_.get(), data, len, got_.data(), samples, fec);
        if (micro_opus_silk_int16_outputs != shortcuts_before) {
            fail(stream_.name, name(), index_, "shortcut taken for a lost packet");
        }
        after_silk_ = after_silk_ || fec != 0;  // Only read for steady streams, whose FEC is SILK
        const int expected =
            opus_decode_float(reference_.get(), data, len, float_.data(), samples, fec);
        finish(ret, expected, h);
    }

    void decode(const Packet& packet, Coverage& coverage, uint64_t& h) {
        const auto len = static_cast<opus_int32>(packet.size());
        // The single-frame functions take a code 0 packet apart; CELT and hybrid packets over 20 ms
        // are never code 0
        const Function function = (packet[0] & 0x03U) == 0 ? function_ : DECODE;
        const int expected = opus_decode_float(reference_.get(), packet.data(), len, float_.data(),
                                               max_samples(), 0);
        if (expected <= 0) {
            fail(stream_.name, name(), index_, "reference failed");
            return;
        }
        if (function_ == MIXED_WITH_FLOAT && index_ % 3 == 0) {
            const int ret = opus_decode_float(tested_.get(), packet.data(), len, float_got_.data(),
                                              max_samples(), 0);
            memory_ = {};  // opus_decode_float() clears it
            after_silk_ = after_silk_ || packet.size() > 1;
            const auto n = static_cast<size_t>(expected) * static_cast<size_t>(channels_);
            if (ret != expected ||
                !std::equal(float_.begin(), float_.begin() + static_cast<std::ptrdiff_t>(n),
                            float_got_.begin())) {
                fail(stream_.name, name(), index_, "float output differs");
            }
            h = hash(h, float_got_.data(), n * sizeof(float));
            return;
        }

        // Soft clipping takes the output of one call at a time
        const int parts = function == FRAME_PART ? opus_decode_single_frame_parts(packet[0]) : 1;
        const int step = expected / parts;
        // Whether the shortcut may be taken for each part, as far as the test can tell
        const bool alone =
            is_silk(packet[0]) && (packet[0] & 0x03U) == 0 && packet.size() > 2 && gain_ == 0;
        int allowed = 0;
        for (int part = 0; part < parts; ++part) {
            float* pcm = float_.data() + static_cast<ptrdiff_t>(part) * step * channels_;
            if (std::any_of(pcm, pcm + static_cast<ptrdiff_t>(step) * channels_,
                            [](float x) { return std::fabs(x) > 1.0F; })) {
                ++coverage.clipped;
            }
            if (HAS_SHORTCUT && alone && memory_[0] == 0.0F && memory_[1] == 0.0F) {
                ++allowed;
            }
            opus_pcm_soft_clip(pcm, step, channels_, memory_.data());
        }

        const int shortcuts_before = micro_opus_silk_int16_outputs;
        int ret = 0;
        if (function == DECODE || function == MIXED_WITH_FLOAT) {
            ret = opus_decode(tested_.get(), packet.data(), len, got_.data(), max_samples(), 0);
        } else {
            for (int part = 0; part < parts && ret >= 0; ++part) {
                int16_t* pcm = got_.data() + static_cast<ptrdiff_t>(ret) * channels_;
                const int n =
                    function == FRAME_PART
                        ? opus_decode_single_frame_part(tested_.get(), packet[0], packet.data() + 1,
                                                        len - 1, part == 0 ? 1 : 0, pcm, step)
                        : opus_decode_single_frame(tested_.get(), packet[0], packet.data() + 1,
                                                   len - 1, pcm, step);
                ret = n < 0 ? n : ret + n;
            }
        }
        const int shortcuts = micro_opus_silk_int16_outputs - shortcuts_before;
        coverage.shortcut += shortcuts;
        if (shortcuts > allowed) {
            fail(stream_.name, name(), index_, "shortcut taken where it may change the output");
        }
        if (stream_.steady && after_silk_ && shortcuts != allowed) {
            fail(stream_.name, name(), index_, "shortcut not taken");
        }
        after_silk_ = after_silk_ || packet.size() > 1;
        finish(ret, expected, h);
    }

    void finish(int ret, int expected, uint64_t& h) {
        if (ret != expected) {
            fail(stream_.name, name(), index_, "return value differs");
            return;
        }
        const auto n = static_cast<size_t>(std::max(ret, 0)) * static_cast<size_t>(channels_);
        for (size_t i = 0; i < n; ++i) {
            const float x = std::max(-32768.0F, std::min(32767.0F, float_[i] * 32768.0F));
            expected_[i] = static_cast<int16_t>(std::lrintf(x));
        }
        if (!std::equal(expected_.begin(), expected_.begin() + static_cast<std::ptrdiff_t>(n),
                        got_.begin())) {
            fail(stream_.name, name(), index_, "output differs");
        }
        h = hash(h, got_.data(), n * sizeof(int16_t));

        opus_uint32 range_a = 0;
        opus_uint32 range_b = 0;
        opus_int32 duration_a = 0;
        opus_int32 duration_b = 0;
        opus_decoder_ctl(tested_.get(), OPUS_GET_FINAL_RANGE_REQUEST, &range_a);
        opus_decoder_ctl(reference_.get(), OPUS_GET_FINAL_RANGE_REQUEST, &range_b);
        opus_decoder_ctl(tested_.get(), OPUS_GET_LAST_PACKET_DURATION_REQUEST, &duration_a);
        opus_decoder_ctl(reference_.get(), OPUS_GET_LAST_PACKET_DURATION_REQUEST, &duration_b);
        if (range_a != range_b || duration_a != duration_b) {
            fail(stream_.name, name(), index_, "decoder state differs");
        }
    }

    const char* name() const {
        return FUNCTION_NAMES.at(function_);
    }

    const Stream& stream_;
    Function function_;
    opus_int32 rate_;
    int channels_;
    Decoder tested_;
    Decoder reference_;
    std::vector<int16_t> got_;
    std::vector<int16_t> expected_;
    std::vector<float> float_;
    std::vector<float> float_got_;
    std::array<float, 2> memory_{};  // The reference's soft clipping state
    opus_int32 gain_ = 0;
    bool previous_silk_ = false;
    bool after_silk_ = false;  // A frame has been decoded; in a steady stream it was SILK
    size_t index_ = 0;
};

}  // namespace

int main() {
    constexpr int S = MODE_SILK_ONLY;
    constexpr int H = MODE_HYBRID;
    constexpr int C = MODE_CELT_ONLY;
    std::vector<Stream> streams = {
        {"steady SILK 20 ms", 960, {S, S, S, S}, 0.5, 220.0, true},
        {"steady SILK 60 ms", 2880, {S, S, S, S}, 0.5, 220.0, true},
        {"SILK 20 ms", 960, {S, S, S, S}, 0.5, 220.0},
        {"SILK 60 ms", 2880, {S, S, S, S}, 0.5, 220.0},
        {"SILK 120 ms", 5760, {S, S, S, S}, 2.0, 60.0},
        {"SILK and CELT 10 ms", 480, {S, S, S, C}, 3.0, 25.0},
        {"SILK and CELT 20 ms", 960, {S, S, S, C}, 3.0, 25.0},
        {"SILK and CELT 40 ms", 1920, {S, S, S, C}, 3.0, 25.0},
        {"SILK and CELT 60 ms", 2880, {S, S, S, C}, 3.0, 60.0},
        {"SILK and CELT 120 ms", 5760, {S, S, S, C}, 3.0, 25.0},
        {"all modes 10 ms", 480, {S, S, H, C}, 2.0, 30.0},
        {"all modes 20 ms", 960, {S, S, H, C}, 2.0, 110.0},
        {"all modes 60 ms", 2880, {S, S, H, C}, 2.0, 110.0},
        {"hybrid and CELT 20 ms", 960, {H, H, C, C}, 2.0, 220.0},
    };
    uint32_t seed = 1;
    for (Stream& stream : streams) {
        encode(stream, seed++);
    }

    for (int f = 0; f < FUNCTIONS; ++f) {
        const auto function = static_cast<Function>(f);
        Coverage coverage;
        uint64_t h = 14695981039346656037U;
        for (const Stream& stream : streams) {
            for (const opus_int32 rate : {8000, 12000, 16000, 24000, 48000}) {
                for (const int channels : {1, 2}) {
                    // The rate only changes the resampler, so losses are tried at two of them
                    const int losses = rate == 16000 || rate == 48000 ? LOSSES : 1;
                    for (int loss = 0; loss < losses; ++loss) {
                        for (const bool change_gain : {false, true}) {
                            Comparison comparison(stream, function, rate, channels);
                            comparison.run(static_cast<Loss>(loss), change_gain, seed++, coverage,
                                           h);
                        }
                    }
                }
            }
        }
        std::printf("%s: %d SILK packets after SILK, %d of them after a clip that continues, %d "
                    "with gain; %d packets clip; %d times shortcut; hash %016llx\n",
                    FUNCTION_NAMES.at(function), coverage.silk, coverage.clip_continues,
                    coverage.gain, coverage.clipped, coverage.shortcut,
                    static_cast<unsigned long long>(h));
        if (coverage.silk == 0 || coverage.clip_continues == 0 || coverage.gain == 0 ||
            coverage.clipped == 0 || (HAS_SHORTCUT && coverage.shortcut == 0)) {
            fail("all", FUNCTION_NAMES.at(function), 0, "a case is not covered");
        }
    }

    std::printf(g_failures == 0 ? "PASS\n" : "FAILED: %d\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
