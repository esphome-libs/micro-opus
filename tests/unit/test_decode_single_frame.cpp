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

#include "micro_opus/opus_packet_decoder.h"
#include "opus.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>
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

// Whether libopus is a floating-point build, which soft-clips each 20 ms part on its own
bool float_build() {
    return std::strstr(opus_get_version_string(), "fixed") == nullptr;
}

// Three decoders: one decoding code 0 packets with opus_decode(), one decoding the same frames
// with opus_decode_single_frame(), and one with opus_decode_single_frame_part()
class Pair {
public:
    // channels is the decoders' output channel count; the stream is stereo, so mono output
    // exercises libopus's downmix (and, in floating point, conversion and soft clipping of it)
    // rate is the decoders' output rate (the stream is coded at 48 kHz)
    explicit Pair(int gain_q8 = 0, int channels = CHANNELS, opus_int32 rate = SAMPLE_RATE)
        // Loud output can differ per part where floating point soft-clips
        : channels_(static_cast<size_t>(channels)),
          rate_(rate),
          parts_may_clip_(gain_q8 > 0 && float_build()) {
        int err_a = 0;
        int err_b = 0;
        int err_c = 0;
        whole_ = opus_decoder_create(rate, channels, &err_a);
        single_ = opus_decoder_create(rate, channels, &err_b);
        parts_ = opus_decoder_create(rate, channels, &err_c);
        check(err_a == OPUS_OK && err_b == OPUS_OK && err_c == OPUS_OK, "decoders created");
        // OPUS_SET_GAIN casts C-style inside the vendored libopus macro (opus_defines.h)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
        opus_decoder_ctl(whole_, OPUS_SET_GAIN(gain_q8));
        opus_decoder_ctl(single_, OPUS_SET_GAIN(gain_q8));
        opus_decoder_ctl(parts_, OPUS_SET_GAIN(gain_q8));
#pragma GCC diagnostic pop
    }
    ~Pair() {
        opus_decoder_destroy(whole_);
        opus_decoder_destroy(single_);
        opus_decoder_destroy(parts_);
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
        if (whole >= 0) {
            // Same frame through opus_decode_single_frame_part(): 20 ms of room per part
            decode_parts(toc_for_single, frame, len, frame_size, whole, pcm_whole, label);
        }
        same_state(label);
        for (const int16_t sample : pcm_whole) {
            if (sample >= 32000 || sample <= -32000) {
                ++full_scale_samples_;
            }
        }
        return whole;
    }

    // Decode the frame in its parts (one call for a frame that isn't split) and compare with the
    // whole decode's result
    void decode_parts(uint8_t toc, const uint8_t* frame, opus_int32 len, int frame_size, int whole,
                      const std::vector<int16_t>& pcm_whole, const char* label) {
        const int parts = opus_decode_single_frame_parts(toc);
        std::vector<int16_t> pcm_parts(pcm_whole.size(), 0);
        int total = 0;
        for (int part = 0; part < parts; ++part) {
            const int room = (parts > 1) ? static_cast<int>(rate_ / 50) : frame_size;
            const int got = opus_decode_single_frame_part(
                parts_, toc, frame, len, part == 0 ? 1 : 0,
                pcm_parts.data() + static_cast<size_t>(total) * channels_, room);
            if (got < 0) {
                total = got;
                break;
            }
            total += got;
        }
        char message[160];
        std::snprintf(message, sizeof(message), "%s: parts return the frame (%d vs %d)", label,
                      total, whole);
        check(total == whole, message);
        if (!parts_may_clip_) {
            std::snprintf(message, sizeof(message), "%s: parts give the same PCM", label);
            check(pcm_parts == pcm_whole, message);
        }
        if (parts > 1) {
            ++split_frames_;
        }
    }

    // Skip the parts' PCM comparison in floating point, for output that may reach full scale
    void allow_part_clipping() {
        parts_may_clip_ = float_build();
    }

    // Frames decoded in more than one part so far
    size_t split_frames() const {
        return split_frames_;
    }

    // Output samples at or near full scale so far, where floating point soft-clips
    size_t full_scale_samples() const {
        return full_scale_samples_;
    }

    // Final range and last packet duration agree
    void same_state(const char* label) {
        opus_uint32 range_whole = 0;
        opus_uint32 range_single = 0;
        opus_uint32 range_parts = 0;
        opus_int32 duration_whole = 0;
        opus_int32 duration_single = 0;
        opus_int32 duration_parts = 0;
        // OPUS_GET_* cast C-style inside the vendored libopus macros (opus_defines.h)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
        opus_decoder_ctl(whole_, OPUS_GET_FINAL_RANGE(&range_whole));
        opus_decoder_ctl(single_, OPUS_GET_FINAL_RANGE(&range_single));
        opus_decoder_ctl(whole_, OPUS_GET_LAST_PACKET_DURATION(&duration_whole));
        opus_decoder_ctl(single_, OPUS_GET_LAST_PACKET_DURATION(&duration_single));
        opus_decoder_ctl(parts_, OPUS_GET_FINAL_RANGE(&range_parts));
        opus_decoder_ctl(parts_, OPUS_GET_LAST_PACKET_DURATION(&duration_parts));
#pragma GCC diagnostic pop
        char message[160];
        std::snprintf(message, sizeof(message), "%s: same final range and last duration", label);
        check(range_whole == range_single && duration_whole == duration_single, message);
        std::snprintf(message, sizeof(message), "%s: parts: same final range and last duration",
                      label);
        check(range_whole == range_parts && duration_whole == duration_parts, message);
    }

    OpusDecoder* single() {
        return single_;
    }

private:
    size_t channels_ = CHANNELS;
    opus_int32 rate_ = SAMPLE_RATE;
    OpusDecoder* whole_ = nullptr;
    OpusDecoder* single_ = nullptr;
    OpusDecoder* parts_ = nullptr;
    size_t full_scale_samples_ = 0;
    size_t split_frames_ = 0;
    bool parts_may_clip_ = false;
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

// A stream that switches between CELT, hybrid and SILK with 40 and 60 ms SILK frames, so split
// SILK frames follow CELT and hybrid frames (CELT -> SILK redundancy and transitions, hybrid ->
// SILK fades), hand off to CELT (SILK -> CELT redundancy at the end), and change bandwidth inside
// SILK (redundancy decoded but not applied). Every frame of every packet goes through all three
// decoders; 60 ms frames are also lost (0 bytes) once in a while, which conceals in parts.
constexpr int FORCE_MODE = 11002;  // OPUS_SET_FORCE_MODE_REQUEST (opus_private.h)
constexpr int MODE_SILK = 1000;
constexpr int MODE_HYBRID = 1001;
constexpr int MODE_CELT = 1002;

// Mode of a packet from its TOC
int toc_mode(uint8_t toc) {
    const int config = toc >> 3;
    return (config < 12) ? MODE_SILK : (config < 16) ? MODE_HYBRID : MODE_CELT;
}

std::vector<std::vector<uint8_t>> encode_mode_switch_stream() {
    constexpr int SILK = MODE_SILK;
    constexpr int HYBRID = MODE_HYBRID;
    constexpr int CELT = MODE_CELT;
    struct Segment {
        int mode;
        int frame_samples;
        int count;
        opus_int32 bitrate;
        int bandwidth;
    };
    const Segment segments[] = {
        // SILK can't code above wideband: with OPUS_AUTO a forced SILK frame may become hybrid
        {CELT, 960, 3, 64000, OPUS_AUTO},
        {SILK, 2880, 3, 24000, OPUS_BANDWIDTH_WIDEBAND},
        {HYBRID, 960, 3, 40000, OPUS_BANDWIDTH_FULLBAND},
        {SILK, 2880, 2, 24000, OPUS_BANDWIDTH_WIDEBAND},
        {SILK, 1920, 2, 24000, OPUS_BANDWIDTH_WIDEBAND},
        {CELT, 2880, 2, 64000, OPUS_AUTO},  // The first is coded as SILK with SILK -> CELT
        {SILK, 1920, 2, 20000, OPUS_BANDWIDTH_NARROWBAND},
        {SILK, 2880, 2, 24000, OPUS_BANDWIDTH_WIDEBAND},  // SILK bandwidth switch
        {HYBRID, 960, 2, 40000, OPUS_BANDWIDTH_FULLBAND},
        {SILK, 1920, 2, 24000, OPUS_BANDWIDTH_WIDEBAND},
        {CELT, 960, 2, 64000, OPUS_AUTO},
        {SILK, 2880, 2, 24000, OPUS_BANDWIDTH_WIDEBAND},
        // Medium band (12 kHz SILK) split frames after CELT (two CELT packets each time: the first
        // is coded as SILK handing off to CELT)
        {CELT, 960, 2, 64000, OPUS_AUTO},
        {SILK, 2880, 1, 24000, OPUS_BANDWIDTH_MEDIUMBAND},
        {CELT, 960, 2, 64000, OPUS_AUTO},
        {SILK, 1920, 1, 24000, OPUS_BANDWIDTH_MEDIUMBAND},
    };

    int err = 0;
    OpusEncoder* enc = opus_encoder_create(SAMPLE_RATE, CHANNELS, OPUS_APPLICATION_AUDIO, &err);
    if (enc == nullptr || err != OPUS_OK) {
        check(false, "mode switches: encoder created");
        return {};
    }
    std::vector<std::vector<uint8_t>> packets;
    std::vector<int16_t> pcm;
    std::vector<uint8_t> packet(1500);
    int sample_pos = 0;
    for (const Segment& segment : segments) {
        // OPUS_SET_* cast C-style inside the vendored libopus macros (opus_defines.h)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
        opus_encoder_ctl(enc, OPUS_SET_BITRATE(segment.bitrate));
        opus_encoder_ctl(enc, OPUS_SET_BANDWIDTH(segment.bandwidth));
#pragma GCC diagnostic pop
        opus_encoder_ctl(enc, FORCE_MODE, segment.mode);
        for (int f = 0; f < segment.count; ++f) {
            pcm.assign(static_cast<size_t>(segment.frame_samples) * CHANNELS, 0);
            for (int i = 0; i < segment.frame_samples; ++i) {
                const double t = static_cast<double>(sample_pos + i) / SAMPLE_RATE;
                pcm[static_cast<size_t>(i) * CHANNELS] =
                    static_cast<int16_t>(8000.0 * std::sin(2.0 * PI * 330.0 * t) +
                                         2000.0 * std::sin(2.0 * PI * 2700.0 * t));
                pcm[static_cast<size_t>(i) * CHANNELS + 1] =
                    static_cast<int16_t>(6000.0 * std::sin(2.0 * PI * 495.0 * t));
            }
            sample_pos += segment.frame_samples;
            const int len = opus_encode(enc, pcm.data(), segment.frame_samples, packet.data(),
                                        static_cast<opus_int32>(packet.size()));
            if (len <= 0) {
                check(false, "mode switches: opus_encode");
                break;
            }
            packets.emplace_back(packet.begin(), packet.begin() + len);
        }
    }
    opus_encoder_destroy(enc);
    return packets;
}

// Decode the packets in the given order through the three decoders, every frame of each. With
// lose_every > 0, every lose_every-th split frame (at lose_phase) is lost: a 0-byte frame conceals
// its duration. Counts split SILK frames decoded (not lost) right after CELT or hybrid output, the
// case whose start the first part has to finish early.
struct SequenceCounts {
    int after_celt = 0;
    int after_hybrid = 0;
    size_t split_frames = 0;
};

SequenceCounts decode_sequence(const std::vector<std::vector<uint8_t>>& packets,
                               const std::vector<size_t>& order, int out_channels,
                               size_t lose_every, const char* label, opus_int32 rate) {
    SequenceCounts counts;
    Pair pair(0, out_channels, rate);
    int prev_mode = 0;
    for (size_t i = 0; i < order.size(); ++i) {
        const std::vector<uint8_t>& pkt = packets[order[i]];
        const unsigned char* frames[48];
        opus_int16 sizes[48];
        unsigned char toc = 0;
        const int count = opus_packet_parse(pkt.data(), static_cast<opus_int32>(pkt.size()), &toc,
                                            frames, sizes, nullptr);
        if (count <= 0) {
            check(false, "mode switches: packet parses");
            continue;
        }
        const int mode = toc_mode(toc);
        const bool split = opus_decode_single_frame_parts(toc) > 1;
        const bool lose = split && lose_every > 0 && i % lose_every == 3;
        if (split && !lose && prev_mode == MODE_CELT) {
            ++counts.after_celt;
        }
        if (split && !lose && prev_mode == MODE_HYBRID) {
            ++counts.after_hybrid;
        }
        for (int f = 0; f < count; ++f) {
            pair.decode(toc, toc, frames[f], lose ? 0 : sizes[f], MAX_FRAME_SAMPLES, label);
        }
        prev_mode = mode;
    }
    counts.split_frames = pair.split_frames();
    return counts;
}

// A stream that switches between CELT, hybrid and SILK with 40 and 60 ms SILK frames, so split
// SILK frames follow CELT and hybrid frames (CELT -> SILK redundancy, hybrid -> SILK fades), hand
// off to CELT (SILK -> CELT redundancy at the end), and change bandwidth inside SILK (redundancy
// decoded but not applied); 60 ms frames are also lost once in a while, which conceals in parts.
// Two spliced orders reach what the encoder never makes: CELT straight into a SILK frame without
// redundancy (the transition fade), and the SILK -> CELT hand-off frame straight into the next
// split SILK frame (a SILK frame after one that ended with redundancy).
void test_mode_switches(const std::vector<std::vector<uint8_t>>& packets, int out_channels,
                        opus_int32 rate) {
    std::printf("Mode switches with 40/60 ms SILK, %s output at %d Hz\n",
                out_channels == 1 ? "mono" : "stereo", static_cast<int>(rate));
    std::vector<size_t> all(packets.size());
    for (size_t i = 0; i < all.size(); ++i) {
        all[i] = i;
    }
    const SequenceCounts counts =
        decode_sequence(packets, all, out_channels, 7, "mode switches", rate);
    check(counts.after_celt > 0, "mode switches: a split SILK frame follows CELT");
    check(counts.after_hybrid > 0, "mode switches: a split SILK frame follows hybrid");
    check(counts.split_frames > 10, "mode switches: many frames split");
    std::printf("  %zu packets, %zu split frames, %d after CELT, %d after hybrid\n", packets.size(),
                counts.split_frames, counts.after_celt, counts.after_hybrid);

    // Splice: the first CELT packet, then a split SILK frame that follows another SILK frame in
    // the stream (so it carries no CELT -> SILK redundancy)
    auto split_silk = [&packets](size_t i) {
        return toc_mode(packets[i][0]) == MODE_SILK &&
               opus_decode_single_frame_parts(packets[i][0]) > 1;
    };
    size_t celt = packets.size();
    size_t steady = packets.size();
    for (size_t i = 0; i < packets.size(); ++i) {
        if (celt == packets.size() && toc_mode(packets[i][0]) == MODE_CELT) {
            celt = i;
        }
        if (steady == packets.size() && i > 0 && split_silk(i) && split_silk(i - 1)) {
            steady = i;
        }
    }
    check(celt < packets.size() && steady < packets.size(), "splice: packets found");
    if (celt < packets.size() && steady < packets.size()) {
        decode_sequence(packets, {celt, steady, steady + 1}, out_channels, 0,
                        "splice, CELT -> SILK without redundancy", rate);
    }

    // Splice: the SILK frame that hands off to CELT (split SILK followed by CELT), then the next
    // split SILK frame after the CELT run, skipping the CELT packets
    size_t handoff = packets.size();
    for (size_t i = 0; i + 1 < packets.size(); ++i) {
        if (split_silk(i) && toc_mode(packets[i + 1][0]) == MODE_CELT) {
            handoff = i;
            break;
        }
    }
    size_t next_silk = packets.size();
    for (size_t i = handoff + 1; i < packets.size(); ++i) {
        if (split_silk(i)) {
            next_silk = i;
            break;
        }
    }
    check(handoff < packets.size() && next_silk < packets.size(), "splice: hand-off found");
    if (handoff < packets.size() && next_silk < packets.size()) {
        decode_sequence(packets, {handoff, next_silk}, out_channels, 0,
                        "splice, SILK -> CELT hand-off then SILK", rate);
    }
}

// OpusPacketDecoder::decode() from a fresh copy of the packet, scrambled after the call and kept
// in retired (so no later copy reuses its address), so a decoder that kept a pointer into an
// earlier call's input would decode garbage
micro_opus::OpusPacketResult decode_from_copy(micro_opus::OpusPacketDecoder& decoder,
                                              const std::vector<uint8_t>& packet,
                                              std::vector<uint8_t>& out, size_t& written,
                                              size_t& consumed,
                                              std::vector<std::vector<uint8_t>>& retired) {
    std::vector<uint8_t> copy(packet);
    const micro_opus::OpusPacketResult result =
        decoder.decode(copy.data(), copy.size(), out.data(), out.size(), written, consumed);
    std::fill(copy.begin(), copy.end(), static_cast<uint8_t>(0xA5));
    retired.push_back(std::move(copy));
    return result;
}

// The mode-switch stream through OpusPacketDecoder with buffers smaller than a packet (so split
// SILK frames decode in 20 ms units, some through the holding buffer and across calls) must give
// the bytes a whole-packet buffer gives
void test_packet_decoder_parts(const std::vector<std::vector<uint8_t>>& packets,
                               uint8_t out_channels, opus_int32 rate) {
    std::printf("OpusPacketDecoder, mode switches, %s output at %d Hz\n",
                out_channels == 1 ? "mono" : "stereo", static_cast<int>(rate));
    const size_t frame_bytes = static_cast<size_t>(out_channels) * sizeof(int16_t);
    const size_t ms = static_cast<size_t>(rate) / 1000;  // Samples per millisecond
    auto run = [&](size_t buffer_bytes, std::vector<uint8_t>& pcm) {
        micro_opus::OpusPacketDecoder decoder(static_cast<uint32_t>(rate), out_channels);
        std::vector<uint8_t> out(buffer_bytes);
        std::vector<std::vector<uint8_t>> retired;
        for (const std::vector<uint8_t>& packet : packets) {
            size_t written = 0;
            size_t consumed = 0;
            if (decode_from_copy(decoder, packet, out, written, consumed, retired) !=
                micro_opus::OPUS_PACKET_DECODER_SUCCESS) {
                return false;
            }
            pcm.insert(pcm.end(), out.begin(), out.begin() + static_cast<std::ptrdiff_t>(written));
            for (int guard = 0; decoder.get_pending_bytes() > 0; ++guard) {
                // The same packet again, from a fresh copy (ignored once only held output is left)
                if (guard > 10000 ||
                    decode_from_copy(decoder, packet, out, written, consumed, retired) !=
                        micro_opus::OPUS_PACKET_DECODER_SUCCESS) {
                    return false;
                }
                pcm.insert(pcm.end(), out.begin(),
                           out.begin() + static_cast<std::ptrdiff_t>(written));
            }
        }
        return true;
    };
    std::vector<uint8_t> reference;
    check(run(120 * ms * frame_bytes, reference), "whole-packet buffer decodes");
    // 10 ms (smaller than a 20 ms unit), 25 ms (one 20 ms unit per call, the rest of the room
    // unused), one 20 ms unit, and 4 frames (smaller than any unit)
    const size_t sizes[] = {10 * ms * frame_bytes, 25 * ms * frame_bytes, 20 * ms * frame_bytes,
                            4 * frame_bytes};
    for (const size_t buffer_bytes : sizes) {
        std::vector<uint8_t> pcm;
        char message[120];
        std::snprintf(message, sizeof(message), "%zu-byte buffer matches a whole-packet buffer",
                      buffer_bytes);
        check(run(buffer_bytes, pcm) && pcm == reference, message);
    }
}

// Corrupted split SILK frames right after CELT, so the first part reads the corrupted rest ahead:
// stereo split frames from the mode-switch stream with bits flipped or bytes cut off. Corruption
// reaches parse paths real encodes rarely take (a side channel coming back after mid-only frames
// within the frame, coded without LTP scaling) and ends early inside the SILK data. Decoding must
// still match opus_decode() (floating point may soft-clip such output per part, so there only
// return values, final range and duration are compared).
void test_corrupt_split_frames(const std::vector<std::vector<uint8_t>>& packets) {
    std::printf("Corrupted split SILK frames after CELT\n");
    const std::vector<uint8_t>* celt = nullptr;
    std::vector<const std::vector<uint8_t>*> split;
    for (const std::vector<uint8_t>& packet : packets) {
        const uint8_t toc = packet[0];
        if (celt == nullptr && toc_mode(toc) == MODE_CELT && (toc & 3U) == 0) {
            celt = &packet;
        }
        if (toc_mode(toc) == MODE_SILK && (toc & 3U) == 0 && (toc & 4U) != 0 &&
            opus_decode_single_frame_parts(toc) > 1 && packet.size() > 8) {
            split.push_back(&packet);
        }
    }
    check(celt != nullptr && !split.empty(), "corrupted frames: CELT and stereo split frames");
    if (celt == nullptr || split.empty()) {
        return;
    }
    Pair pair;
    pair.allow_part_clipping();
    uint32_t rng = 12345;
    auto next = [&rng]() {
        rng = rng * 1664525U + 1013904223U;
        return rng >> 8;
    };
    for (int iteration = 0; iteration < 400; ++iteration) {
        pair.decode((*celt)[0], (*celt)[0], celt->data() + 1,
                    static_cast<opus_int32>(celt->size() - 1), MAX_FRAME_SAMPLES,
                    "corrupted frames, CELT before");
        const std::vector<uint8_t>& source = *split[next() % split.size()];
        std::vector<uint8_t> frame(source.begin(), source.end());
        const uint8_t toc = frame[0];
        frame.erase(frame.begin());
        if (iteration % 3 == 0) {
            frame.resize(2 + next() % (frame.size() - 2));
        } else {
            const uint32_t flips = 1 + next() % 4;
            for (uint32_t f = 0; f < flips; ++f) {
                frame[next() % frame.size()] ^= static_cast<uint8_t>(1U << (next() % 8));
            }
        }
        pair.decode(toc, toc, frame.data(), static_cast<opus_int32>(frame.size()),
                    MAX_FRAME_SAMPLES, "corrupted frames");
    }
}

// A single 60 ms SILK frame in a code 3 packet with padding, as CBR encoders make, through
// OpusPacketDecoder with buffers smaller than the frame: its parts span calls, each passing the
// packet again (a fresh copy, scrambled after the call). The output must match a whole-packet
// buffer.
void test_padded_single_frame(const std::vector<std::vector<uint8_t>>& packets,
                              uint8_t out_channels) {
    std::printf("Padded single-frame 60 ms SILK packets, %s output\n",
                out_channels == 1 ? "mono" : "stereo");
    std::vector<std::vector<uint8_t>> padded;
    for (const std::vector<uint8_t>& packet : packets) {
        const uint8_t toc = packet[0];
        if ((toc & 3U) != 0 || opus_decode_single_frame_parts(toc) != 3) {
            continue;
        }
        // Code 3: one frame (M = 1), padding flag set, 3000 bytes of padding (11 x 255, then 206)
        std::vector<uint8_t> out = {static_cast<uint8_t>(toc | 3U), 0x41};
        out.insert(out.end(), 11, 255);
        out.push_back(206);
        out.insert(out.end(), packet.begin() + 1, packet.end());
        out.insert(out.end(), 3000, 0);
        padded.push_back(out);
    }
    check(padded.size() >= 2, "padded: 60 ms SILK packets found");
    const size_t frame_bytes = static_cast<size_t>(out_channels) * sizeof(int16_t);
    auto run = [&](size_t buffer_bytes, std::vector<uint8_t>& pcm) {
        micro_opus::OpusPacketDecoder decoder(SAMPLE_RATE, out_channels);
        std::vector<uint8_t> out(buffer_bytes);
        std::vector<std::vector<uint8_t>> retired;
        for (const std::vector<uint8_t>& packet : padded) {
            size_t written = 0;
            size_t consumed = 0;
            if (decode_from_copy(decoder, packet, out, written, consumed, retired) !=
                micro_opus::OPUS_PACKET_DECODER_SUCCESS) {
                return false;
            }
            pcm.insert(pcm.end(), out.begin(), out.begin() + static_cast<std::ptrdiff_t>(written));
            for (int guard = 0; decoder.get_pending_bytes() > 0; ++guard) {
                // The same packet again, from a fresh copy (ignored once only held output is left)
                if (guard > 1000 ||
                    decode_from_copy(decoder, packet, out, written, consumed, retired) !=
                        micro_opus::OPUS_PACKET_DECODER_SUCCESS) {
                    return false;
                }
                pcm.insert(pcm.end(), out.begin(),
                           out.begin() + static_cast<std::ptrdiff_t>(written));
            }
        }
        return true;
    };
    std::vector<uint8_t> reference;
    check(run(static_cast<size_t>(5760) * frame_bytes, reference) &&
              reference.size() == padded.size() * 2880 * frame_bytes,
          "padded: whole-packet buffer decodes 60 ms per packet");
    const size_t buffer_samples[] = {480, 960, 1200};
    for (const size_t samples : buffer_samples) {
        std::vector<uint8_t> pcm;
        char message[120];
        std::snprintf(message, sizeof(message), "padded: %zu-sample buffer matches", samples);
        check(run(samples * frame_bytes, pcm) && pcm == reference, message);
    }
}

// opus_decode_single_frame_part() refuses calls out of order, leaving the decoder as it was
void test_part_errors() {
    std::printf("Part API errors\n");
    const Config config = {"SILK 60 ms", OPUS_APPLICATION_VOIP, 12000, 2880};
    const std::vector<std::vector<uint8_t>> packets = encode(config, 2);
    if (packets.size() < 2) {
        return;
    }
    const std::vector<uint8_t>& packet = packets[0];
    const uint8_t toc = packet[0];
    const uint8_t* frame = packet.data() + 1;
    const auto len = static_cast<opus_int32>(packet.size() - 1);
    check(opus_decode_single_frame_parts(toc) == 3, "60 ms SILK: 3 parts");
    int err = 0;
    OpusDecoder* dec = opus_decoder_create(SAMPLE_RATE, CHANNELS, &err);
    if (dec == nullptr) {
        check(false, "decoder created");
        return;
    }
    std::vector<int16_t> pcm(static_cast<size_t>(960) * CHANNELS);
    check(opus_decode_single_frame_part(dec, toc, frame, len, 0, pcm.data(), 960) == OPUS_BAD_ARG,
          "a later part with no frame begun: OPUS_BAD_ARG");
    check(opus_decode_single_frame_part(dec, toc, frame, len, 1, pcm.data(), 959) ==
              OPUS_BUFFER_TOO_SMALL,
          "less than 20 ms of room: OPUS_BUFFER_TOO_SMALL");
    check(opus_decode_single_frame_part(dec, toc, frame, len, 1, pcm.data(), 960) == 960,
          "first part: 20 ms");
    check(opus_decode_single_frame_part(dec, toc, frame, len, 1, pcm.data(), 960) == OPUS_BAD_ARG,
          "a first part while a split frame is in progress: OPUS_BAD_ARG");
    check(opus_decode_single_frame_part(dec, 0xFC, frame, len, 1, pcm.data(), 960) == OPUS_BAD_ARG,
          "an unsplit frame while a split frame is in progress: OPUS_BAD_ARG");
    check(
        opus_decode_single_frame_part(dec, toc, frame, len - 1, 0, pcm.data(), 960) == OPUS_BAD_ARG,
        "a later part with another length: OPUS_BAD_ARG");
    check(opus_decode_single_frame_part(dec, toc, frame, len, 0, pcm.data(), 959) ==
              OPUS_BUFFER_TOO_SMALL,
          "a later part with less than 20 ms of room: OPUS_BUFFER_TOO_SMALL");
    check(opus_decode_single_frame_part(dec, toc, frame, len, 0, pcm.data(), 960) == 960 &&
              opus_decode_single_frame_part(dec, toc, frame, len, 0, pcm.data(), 960) == 960,
          "second and third parts: 20 ms each, after the refused calls");
    check(opus_decode_single_frame_part(dec, toc, frame, len, 0, pcm.data(), 960) == OPUS_BAD_ARG,
          "a part after the last: OPUS_BAD_ARG");
    check(opus_decode_single_frame_part(dec, toc, frame, len, 1, pcm.data(), 960) == 960,
          "a new frame begins");
    // OPUS_RESET_STATE casts C-style inside the vendored libopus macro (opus_defines.h)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
    opus_decoder_ctl(dec, OPUS_RESET_STATE);
#pragma GCC diagnostic pop
    check(opus_decode_single_frame_part(dec, toc, frame, len, 0, pcm.data(), 960) == OPUS_BAD_ARG,
          "a later part after OPUS_RESET_STATE: OPUS_BAD_ARG");
    const uint8_t celt_toc = 0xFC;  // CELT FB 20 ms: not split
    check(opus_decode_single_frame_parts(celt_toc) == 1, "CELT 20 ms: 1 part");
    check(opus_decode_single_frame_part(dec, celt_toc, frame, len, 0, pcm.data(), 960) ==
              OPUS_BAD_ARG,
          "an unsplit frame with first_part 0: OPUS_BAD_ARG");
    opus_decoder_destroy(dec);
}

}  // namespace

int main() {
    std::printf("Testing opus_decode_single_frame() against opus_decode()...\n\n");
    const Config configs[] = {
        {"SILK (VoIP, 12 kbit/s), 20 ms", OPUS_APPLICATION_VOIP, 12000, 960},
        {"SILK (VoIP, 12 kbit/s), 60 ms", OPUS_APPLICATION_VOIP, 12000, 2880},
        // Decoder gain below unity: applied to every part, with no clipping to hide a mistake
        {"SILK (VoIP, 12 kbit/s), 60 ms, -6 dB", OPUS_APPLICATION_VOIP, 12000, 2880, -6 * 256},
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
    const std::vector<std::vector<uint8_t>> switches = encode_mode_switch_stream();
    // Every output rate: the fades and SILK's resampling depend on it
    const opus_int32 rates[] = {48000, 24000, 16000, 12000, 8000};
    for (const opus_int32 rate : rates) {
        test_mode_switches(switches, 2, rate);
        test_mode_switches(switches, 1, rate);
        test_packet_decoder_parts(switches, 2, rate);
        test_packet_decoder_parts(switches, 1, rate);
    }
    test_corrupt_split_frames(switches);
    test_padded_single_frame(switches, 2);
    test_padded_single_frame(switches, 1);
    test_part_errors();
    test_limits();

    if (g_failures > 0) {
        std::printf("\nFAILED: %d check(s)\n", g_failures);
        return 1;
    }
    std::printf("\nAll opus_decode_single_frame checks passed\n");
    return 0;
}
