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

// Checks opus_decode_single_frame() (patches/diffs/opus_decode_single_frame.patch) against
// opus_decode() on the equivalent code 0 packet: the TOC followed by the frame's bytes. Two
// decoders run side by side, one per function, and must agree on every return value, every PCM
// sample, and the decoder state after each call (final range and last packet duration). Covers
// SILK, hybrid and CELT frames of several durations, loud frames whose output goes past full
// scale (where floating point soft-clips), the TOC's frame-count bits being ignored,
// frames of 0 and 1 bytes (concealment), the 1275-byte limit, an output buffer too small for the
// frame, and bad arguments. Built against both the fixed-point and floating-point libraries.

#include "opus.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

constexpr opus_int32 SAMPLE_RATE = 48000;
constexpr int CHANNELS = 2;
constexpr int MAX_FRAME_SAMPLES = 2880;  // 60 ms, the longest Opus frame
constexpr double PI = 3.14159265358979323846;

int g_failures = 0;

void check(bool condition, const char* message) {
    if (!condition) {
        std::printf("  FAIL: %s\n", message);
        ++g_failures;
    }
}

struct Config {
    const char* name = "";
    int application = OPUS_APPLICATION_AUDIO;
    opus_int32 bitrate = 0;
    int frame_samples = 0;
    int gain_q8 = 0;         // Decoder output gain (OPUS_SET_GAIN), Q7.8 dB
    double amplitude = 1.0;  // Of the input, relative to the default level
};

// Code 0 packets (TOC + one frame) for a configuration, from a sine sweep
std::vector<std::vector<uint8_t>> encode(const Config& config, int count) {
    std::vector<std::vector<uint8_t>> packets;
    int err = 0;
    OpusEncoder* enc = opus_encoder_create(SAMPLE_RATE, CHANNELS, config.application, &err);
    if (enc == nullptr || err != OPUS_OK) {
        std::printf("  FAIL: opus_encoder_create returned %d\n", err);
        ++g_failures;
        return packets;
    }
    // OPUS_SET_BITRATE casts C-style inside the vendored libopus macro (opus_defines.h)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(config.bitrate));
    if (config.frame_samples > 960) {
        // Only SILK codes one frame longer than 20 ms; CELT and hybrid split it into 20 ms frames
        // in a code 3 packet. Hybrid needs super-wideband or wider, so cap the bandwidth.
        opus_encoder_ctl(enc, OPUS_SET_MAX_BANDWIDTH(OPUS_BANDWIDTH_WIDEBAND));
    }
#pragma GCC diagnostic pop
    std::vector<int16_t> pcm(static_cast<size_t>(config.frame_samples) * CHANNELS);
    std::vector<uint8_t> packet(1500);
    for (int p = 0; p < count; ++p) {
        for (int i = 0; i < config.frame_samples; ++i) {
            const double t = static_cast<double>(p * config.frame_samples + i) / SAMPLE_RATE;
            const double freq = 200.0 + 40.0 * static_cast<double>(p);
            pcm[static_cast<size_t>(i) * CHANNELS] =
                static_cast<int16_t>(config.amplitude * 9000.0 * std::sin(2.0 * PI * freq * t));
            pcm[static_cast<size_t>(i) * CHANNELS + 1] = static_cast<int16_t>(
                config.amplitude * 7000.0 * std::sin(2.0 * PI * freq * 1.5 * t));
        }
        const int len = opus_encode(enc, pcm.data(), config.frame_samples, packet.data(),
                                    static_cast<opus_int32>(packet.size()));
        if (len <= 0) {
            std::printf("  FAIL: opus_encode returned %d\n", len);
            ++g_failures;
            break;
        }
        // The test treats everything after the TOC as one frame, so the packet must be code 0
        // (one frame, no framing bytes) and that frame must last the whole encoded duration
        if ((packet[0] & 0x03U) != 0 || opus_packet_get_nb_frames(packet.data(), len) != 1 ||
            opus_packet_get_samples_per_frame(packet.data(), SAMPLE_RATE) != config.frame_samples) {
            std::printf("  FAIL: %s: packet %d is not one %d-sample code 0 frame (TOC 0x%02X)\n",
                        config.name, p, config.frame_samples, packet[0]);
            ++g_failures;
            break;
        }
        packets.emplace_back(packet.begin(), packet.begin() + len);
    }
    opus_encoder_destroy(enc);
    return packets;
}

// Two decoders, one decoding code 0 packets with opus_decode(), one decoding the same frames with
// opus_decode_single_frame()
class Pair {
public:
    // channels is the decoders' output channel count; the stream is stereo, so mono output
    // exercises libopus's downmix (and, in floating point, conversion and soft clipping of it)
    explicit Pair(int gain_q8 = 0, int channels = CHANNELS)
        : channels_(static_cast<size_t>(channels)) {
        int err_a = 0;
        int err_b = 0;
        whole_ = opus_decoder_create(SAMPLE_RATE, channels, &err_a);
        single_ = opus_decoder_create(SAMPLE_RATE, channels, &err_b);
        check(err_a == OPUS_OK && err_b == OPUS_OK, "decoders created");
        // OPUS_SET_GAIN casts C-style inside the vendored libopus macro (opus_defines.h)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
        opus_decoder_ctl(whole_, OPUS_SET_GAIN(gain_q8));
        opus_decoder_ctl(single_, OPUS_SET_GAIN(gain_q8));
#pragma GCC diagnostic pop
    }
    ~Pair() {
        opus_decoder_destroy(whole_);
        opus_decoder_destroy(single_);
    }
    Pair(const Pair&) = delete;
    Pair& operator=(const Pair&) = delete;

    // Decode the code 0 packet toc + frame[0..len) both ways into frame_size samples of room and
    // require the same result. toc_for_single is what opus_decode_single_frame() gets (it may
    // carry frame-count bits). Returns the shared result.
    int decode(uint8_t toc, uint8_t toc_for_single, const uint8_t* frame, opus_int32 len,
               int frame_size, const char* label) {
        std::vector<uint8_t> code0;
        code0.push_back(static_cast<uint8_t>(toc & 0xFCU));
        code0.insert(code0.end(), frame, frame + len);
        std::vector<int16_t> pcm_whole(static_cast<size_t>(MAX_FRAME_SAMPLES) * channels_, 0);
        std::vector<int16_t> pcm_single(pcm_whole.size(), 0);

        const int whole = opus_decode(whole_, code0.data(), static_cast<opus_int32>(code0.size()),
                                      pcm_whole.data(), frame_size, 0);
        const int single = opus_decode_single_frame(single_, toc_for_single, frame, len,
                                                    pcm_single.data(), frame_size);
        char message[160];
        std::snprintf(message, sizeof(message), "%s: same return value (%d vs %d)", label, whole,
                      single);
        check(whole == single, message);
        std::snprintf(message, sizeof(message), "%s: same PCM", label);
        check(pcm_whole == pcm_single, message);
        same_state(label);
        for (const int16_t sample : pcm_whole) {
            if (sample >= 32000 || sample <= -32000) {
                ++full_scale_samples_;
            }
        }
        return whole;
    }

    // Output samples at or near full scale so far, where floating point soft-clips
    size_t full_scale_samples() const {
        return full_scale_samples_;
    }

    // Final range and last packet duration agree
    void same_state(const char* label) {
        opus_uint32 range_whole = 0;
        opus_uint32 range_single = 0;
        opus_int32 duration_whole = 0;
        opus_int32 duration_single = 0;
        // OPUS_GET_* cast C-style inside the vendored libopus macros (opus_defines.h)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
        opus_decoder_ctl(whole_, OPUS_GET_FINAL_RANGE(&range_whole));
        opus_decoder_ctl(single_, OPUS_GET_FINAL_RANGE(&range_single));
        opus_decoder_ctl(whole_, OPUS_GET_LAST_PACKET_DURATION(&duration_whole));
        opus_decoder_ctl(single_, OPUS_GET_LAST_PACKET_DURATION(&duration_single));
#pragma GCC diagnostic pop
        char message[160];
        std::snprintf(message, sizeof(message), "%s: same final range and last duration", label);
        check(range_whole == range_single && duration_whole == duration_single, message);
    }

    OpusDecoder* single() {
        return single_;
    }

private:
    size_t channels_ = CHANNELS;
    OpusDecoder* whole_ = nullptr;
    OpusDecoder* single_ = nullptr;
    size_t full_scale_samples_ = 0;
};

void test_config(const Config& config, int out_channels) {
    std::printf("%s, %s output\n", config.name, out_channels == 1 ? "mono" : "stereo");
    const std::vector<std::vector<uint8_t>> packets = encode(config, 12);
    if (packets.empty()) {
        return;
    }
    Pair pair(config.gain_q8, out_channels);
    for (size_t p = 0; p < packets.size(); ++p) {
        const std::vector<uint8_t>& packet = packets[p];
        const uint8_t toc = packet[0];
        // Every other frame is passed with the TOC's frame-count bits set (code 3), which the
        // function must ignore
        const uint8_t toc_for_single =
            (p % 2 == 0) ? toc : static_cast<uint8_t>((toc & 0xFCU) | 0x03U);
        const int frame_samples = opus_packet_get_samples_per_frame(packet.data(), SAMPLE_RATE);

        // Room for exactly one frame, then more than enough
        const int room = (p % 3 == 0) ? frame_samples : MAX_FRAME_SAMPLES;
        const int decoded = pair.decode(toc, toc_for_single, packet.data() + 1,
                                        static_cast<opus_int32>(packet.size() - 1), room, "frame");
        check(decoded == frame_samples, "frame: decodes the TOC's frame duration");

        if (p == 4) {
            // Room for half the frame (at least 60 samples, so never 0, which would be a bad
            // argument instead): both refuse with OPUS_BUFFER_TOO_SMALL, leaving the state as it
            // was, which the frames after it check
            check(pair.decode(toc, toc_for_single, packet.data() + 1,
                              static_cast<opus_int32>(packet.size() - 1), frame_samples / 2,
                              "too-small output") == OPUS_BUFFER_TOO_SMALL,
                  "too-small output: OPUS_BUFFER_TOO_SMALL");
        }
        if (p == 6) {
            // A 0-byte and a 1-byte frame: concealment for the TOC's duration
            check(pair.decode(toc, toc_for_single, packet.data() + 1, 0, MAX_FRAME_SAMPLES,
                              "0-byte frame") == frame_samples,
                  "0-byte frame: conceals the TOC's frame duration");
            check(pair.decode(toc, toc_for_single, packet.data() + 1, 1, MAX_FRAME_SAMPLES,
                              "1-byte frame") == frame_samples,
                  "1-byte frame: conceals the TOC's frame duration");
        }
    }
    if (config.gain_q8 > 0) {
        // The loud cases are there to drive output past full scale, where floating point
        // soft-clips each frame (keeping its memory across frames) as opus_decode() does
        check(pair.full_scale_samples() > 0, "loud: output reaches full scale");
    }
}

void test_limits() {
    std::printf("Limits and bad arguments\n");
    Pair pair;
    const uint8_t toc = 0xFC;  // CELT FB 20 ms, stereo
    std::vector<uint8_t> big(1276, 0x55);
    std::vector<int16_t> pcm(static_cast<size_t>(MAX_FRAME_SAMPLES) * CHANNELS);

    // A code 0 packet holds at most 1275 frame bytes: one more is an invalid packet either way
    check(pair.decode(toc, toc, big.data(), 1276, MAX_FRAME_SAMPLES, "1276-byte frame") ==
              OPUS_INVALID_PACKET,
          "1276-byte frame: OPUS_INVALID_PACKET");

    OpusDecoder* dec = pair.single();
    check(opus_decode_single_frame(dec, toc, big.data(), 10, pcm.data(), 0) == OPUS_BAD_ARG,
          "frame_size 0: OPUS_BAD_ARG");
    check(opus_decode_single_frame(dec, toc, big.data(), -1, pcm.data(), MAX_FRAME_SAMPLES) ==
              OPUS_BAD_ARG,
          "negative length: OPUS_BAD_ARG");
    check(opus_decode_single_frame(dec, toc, nullptr, 10, pcm.data(), MAX_FRAME_SAMPLES) ==
              OPUS_BAD_ARG,
          "null frame with bytes: OPUS_BAD_ARG");
}

}  // namespace

int main() {
    std::printf("Testing opus_decode_single_frame() against opus_decode()...\n\n");
    const Config configs[] = {
        {"SILK (VoIP, 12 kbit/s), 20 ms", OPUS_APPLICATION_VOIP, 12000, 960},
        {"SILK (VoIP, 12 kbit/s), 60 ms", OPUS_APPLICATION_VOIP, 12000, 2880},
        {"Hybrid (VoIP, 32 kbit/s), 20 ms", OPUS_APPLICATION_VOIP, 32000, 960},
        {"CELT (low delay, 96 kbit/s), 20 ms", OPUS_APPLICATION_RESTRICTED_LOWDELAY, 96000, 960},
        {"CELT (low delay, 64 kbit/s), 2.5 ms", OPUS_APPLICATION_RESTRICTED_LOWDELAY, 64000, 120},
        {"CELT (low delay, 64 kbit/s), 10 ms", OPUS_APPLICATION_RESTRICTED_LOWDELAY, 64000, 480},
        // Full-scale input and +6 dB of decoder gain, so the output goes past full scale
        {"Loud CELT (low delay, 96 kbit/s), 20 ms, +6 dB", OPUS_APPLICATION_RESTRICTED_LOWDELAY,
         96000, 960, 6 * 256, 3.6},
        {"Loud SILK (VoIP, 12 kbit/s), 60 ms, +6 dB", OPUS_APPLICATION_VOIP, 12000, 2880, 6 * 256,
         3.6},
    };
    for (const Config& config : configs) {
        test_config(config, 2);
        test_config(config, 1);
    }
    test_limits();

    if (g_failures > 0) {
        std::printf("\nFAILED: %d check(s)\n", g_failures);
        return 1;
    }
    std::printf("\nAll opus_decode_single_frame checks passed\n");
    return 0;
}
