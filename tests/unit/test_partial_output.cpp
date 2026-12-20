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

// Partial output: decoding into a buffer smaller than a packet (but at least 20 ms, the minimum)
// must produce exactly the same PCM as a whole-packet buffer. Covers single- and multi-frame
// packets in Ogg streams and raw, plus concealment, buffers below 20 ms, end trimming and corrupt
// packets. test_min_output_buffer covers the 20 ms contract across rates and frame sizes.

#include "micro_opus/ogg_opus_decoder.h"
#include "micro_opus/opus_packet_decoder.h"
#include "ogg_mux.h"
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

constexpr uint32_t SAMPLE_RATE = 48000;
constexpr uint8_t CHANNELS = 2;
constexpr int FRAME_SAMPLES = 960;  // 20 ms @ 48 kHz, per channel
constexpr uint16_t PRE_SKIP = 312;  // Standard Opus pre-skip
constexpr uint32_t SERIAL = 0xBEEF;
constexpr size_t MAX_PACKET_BYTES = 4000;
constexpr size_t MAX_ITERATIONS = 1000000;

int g_failures = 0;

void check(bool condition, const char* message) {
    if (!condition) {
        std::printf("  FAIL: %s\n", message);
        ++g_failures;
    }
}

// One 20 ms stereo sine frame, phase-continuous across calls
void fill_sine(std::vector<int16_t>& pcm, int packet_index) {
    pcm.resize(static_cast<size_t>(FRAME_SAMPLES) * CHANNELS);
    for (int i = 0; i < FRAME_SAMPLES; ++i) {
        const double t = static_cast<double>(packet_index * FRAME_SAMPLES + i) / SAMPLE_RATE;
        const double left = std::sin(2.0 * 3.14159265358979 * 440.0 * t);
        const double right = std::sin(2.0 * 3.14159265358979 * 660.0 * t);
        pcm[static_cast<size_t>(i) * CHANNELS] = static_cast<int16_t>(left * 12000.0);
        pcm[static_cast<size_t>(i) * CHANNELS + 1] = static_cast<int16_t>(right * 12000.0);
    }
}

// Encode `count` 20 ms packets of sine audio.
std::vector<std::vector<uint8_t>> encode_frames(int count) {
    std::vector<std::vector<uint8_t>> frames;
    int err = 0;
    OpusEncoder* enc = opus_encoder_create(static_cast<opus_int32>(SAMPLE_RATE), CHANNELS,
                                           OPUS_APPLICATION_AUDIO, &err);
    if (enc == nullptr || err != OPUS_OK) {
        std::printf("  FAIL: opus_encoder_create returned %d\n", err);
        ++g_failures;
        return frames;
    }
    // CBR at a fixed bandwidth keeps every frame's configuration identical, as the repacketizer
    // requires. (The floating-point encoder's tonality analysis would otherwise narrow this sine
    // to super-wideband partway through.)
    // OPUS_SET_* expand to libopus control macros that cast C-style internally (opus_defines.h);
    // silence -Wold-style-cast for these vendored-macro calls.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(96000));
    opus_encoder_ctl(enc, OPUS_SET_VBR(0));
    opus_encoder_ctl(enc, OPUS_SET_BANDWIDTH(OPUS_BANDWIDTH_FULLBAND));
#pragma GCC diagnostic pop

    std::vector<int16_t> pcm;
    std::vector<uint8_t> encoded(MAX_PACKET_BYTES);
    for (int i = 0; i < count; ++i) {
        fill_sine(pcm, i);
        int len = opus_encode(enc, pcm.data(), FRAME_SAMPLES, encoded.data(),
                              static_cast<opus_int32>(encoded.size()));
        if (len <= 0) {
            std::printf("  FAIL: opus_encode returned %d\n", len);
            ++g_failures;
            break;
        }
        frames.emplace_back(encoded.begin(), encoded.begin() + len);
    }
    opus_encoder_destroy(enc);
    return frames;
}

// Merge `group` consecutive frames into one multi-frame packet (group == 1: unchanged)
std::vector<std::vector<uint8_t>> group_frames(const std::vector<std::vector<uint8_t>>& frames,
                                               int group) {
    if (group <= 1) {
        return frames;
    }
    std::vector<std::vector<uint8_t>> packets;
    OpusRepacketizer* rp = opus_repacketizer_create();
    if (rp == nullptr) {
        std::printf("  FAIL: opus_repacketizer_create returned null\n");
        ++g_failures;
        return packets;
    }
    std::vector<uint8_t> merged(MAX_PACKET_BYTES);
    for (size_t i = 0; i + static_cast<size_t>(group) <= frames.size();
         i += static_cast<size_t>(group)) {
        opus_repacketizer_init(rp);
        bool ok = true;
        for (int j = 0; j < group; ++j) {
            const std::vector<uint8_t>& frame = frames[i + static_cast<size_t>(j)];
            if (opus_repacketizer_cat(rp, frame.data(), static_cast<opus_int32>(frame.size())) !=
                OPUS_OK) {
                ok = false;
                break;
            }
        }
        if (!ok) {
            std::printf("  FAIL: opus_repacketizer_cat rejected a frame\n");
            ++g_failures;
            break;
        }
        int len = opus_repacketizer_out(rp, merged.data(), static_cast<opus_int32>(merged.size()));
        if (len <= 0) {
            std::printf("  FAIL: opus_repacketizer_out returned %d\n", len);
            ++g_failures;
            break;
        }
        packets.emplace_back(merged.begin(), merged.begin() + len);
    }
    opus_repacketizer_destroy(rp);
    return packets;
}

// Mux packets into an Ogg Opus stream, one per page, with `end_trim` samples of end trimming
std::vector<uint8_t> build_ogg_stream(const std::vector<std::vector<uint8_t>>& packets,
                                      int samples_per_packet, uint64_t end_trim) {
    using namespace micro_opus_test;
    std::vector<uint8_t> stream;
    uint32_t seq = 0;

    std::vector<uint8_t> head = make_opus_head_family0(CHANNELS, PRE_SKIP);
    std::vector<uint8_t> head_page = make_ogg_page(OGG_FLAG_BOS, 0, SERIAL, seq++, {head});
    stream.insert(stream.end(), head_page.begin(), head_page.end());

    std::vector<uint8_t> tags = make_opus_tags();
    std::vector<uint8_t> tags_page = make_ogg_page(0, 0, SERIAL, seq++, {tags});
    stream.insert(stream.end(), tags_page.begin(), tags_page.end());

    uint64_t granule = PRE_SKIP;
    for (size_t i = 0; i < packets.size(); ++i) {
        granule += static_cast<uint64_t>(samples_per_packet);
        const bool last = (i + 1 == packets.size());
        const uint64_t page_granule = last ? (granule - end_trim) : granule;
        std::vector<uint8_t> page =
            make_ogg_page(last ? OGG_FLAG_EOS : 0, page_granule, SERIAL, seq++, {packets[i]});
        stream.insert(stream.end(), page.begin(), page.end());
    }
    return stream;
}

// Decode a whole stream with a `buffer_bytes` output buffer, returning the PCM
std::vector<int16_t> decode_stream(const std::vector<uint8_t>& stream, size_t buffer_bytes,
                                   size_t input_chunk, const char* label) {
    micro_opus::OggOpusDecoder decoder;
    std::vector<uint8_t> out(buffer_bytes);
    std::vector<int16_t> pcm;
    size_t pos = 0;
    size_t iterations = 0;

    // Stop once input is used up and nothing is pending (a further call hits the EOS guard)
    while (pos < stream.size() || decoder.get_pending_samples() > 0) {
        if (++iterations > MAX_ITERATIONS) {
            std::printf("  FAIL: %s exceeded the iteration limit\n", label);
            ++g_failures;
            break;
        }
        const size_t available = stream.size() - pos;
        const size_t feed = (input_chunk == 0) ? available : std::min(input_chunk, available);
        size_t consumed = 0;
        size_t samples = 0;
        micro_opus::OggOpusResult result =
            decoder.decode(feed > 0 ? stream.data() + pos : nullptr, feed, out.data(), out.size(),
                           consumed, samples);
        if (result != micro_opus::OGG_OPUS_OK) {
            std::printf("  FAIL: %s returned %d at pos %zu/%zu iter %zu\n", label,
                        static_cast<int>(result), pos, stream.size(), iterations);
            ++g_failures;
            break;
        }
        pos += consumed;
        if (samples > 0) {
            const int16_t* samples16 = reinterpret_cast<const int16_t*>(out.data());
            pcm.insert(pcm.end(), samples16, samples16 + samples * CHANNELS);
        }
        if (consumed == 0 && samples == 0) {
            std::printf("  FAIL: %s made no progress at pos %zu/%zu\n", label, pos, stream.size());
            ++g_failures;
            break;
        }
    }
    return pcm;
}

// Append `byte_count` bytes of decoded PCM from `out` to `pcm`
void append_pcm(std::vector<int16_t>& pcm, const std::vector<uint8_t>& out, size_t byte_count) {
    const int16_t* first = reinterpret_cast<const int16_t*>(out.data());
    const size_t sample_count = byte_count / sizeof(int16_t);
    pcm.insert(pcm.end(), first, first + sample_count);
}

bool same_pcm(const std::vector<int16_t>& a, const std::vector<int16_t>& b, const char* label) {
    if (a.size() != b.size()) {
        std::printf("  FAIL: %s produced %zu samples, expected %zu\n", label, b.size(), a.size());
        ++g_failures;
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i] != b[i]) {
            std::printf("  FAIL: %s differs at sample %zu (%d vs %d)\n", label, i,
                        static_cast<int>(b[i]), static_cast<int>(a[i]));
            ++g_failures;
            return false;
        }
    }
    return true;
}

// From 20 ms of stereo (3840 bytes, the minimum) up, including non-whole-frame sizes: one byte
// and one frame over 20 ms, 1.5 frames, 2, 2.5 (a 3-frame packet's last frame waits for the next
// call) and just over 3
const size_t BUFFER_SIZES[] = {3840, 3841, 3844, 5760, 7680, 9600, 11524};

void test_stream(const char* name, int group, uint64_t end_trim) {
    std::printf("%s\n", name);
    const int packets_wanted = 12 * group;
    std::vector<std::vector<uint8_t>> frames = encode_frames(packets_wanted);
    std::vector<std::vector<uint8_t>> packets = group_frames(frames, group);
    if (packets.empty()) {
        check(false, "stream has packets");
        return;
    }
    const int samples_per_packet = FRAME_SAMPLES * group;
    std::vector<uint8_t> stream = build_ogg_stream(packets, samples_per_packet, end_trim);

    // Reference: whole-packet buffer
    const size_t whole_packet_bytes =
        static_cast<size_t>(samples_per_packet) * CHANNELS * sizeof(int16_t);
    std::vector<int16_t> reference = decode_stream(stream, whole_packet_bytes, 0, "reference");
    check(!reference.empty(), "reference decode produced audio");

    const size_t expected_samples =
        static_cast<size_t>(packets.size()) * static_cast<size_t>(samples_per_packet) - PRE_SKIP -
        end_trim;
    check(reference.size() == expected_samples * CHANNELS,
          "reference sample count matches pre-skip and end trimming");

    for (size_t buffer_bytes : BUFFER_SIZES) {
        char label[96];
        std::snprintf(label, sizeof(label), "%s with a %zu-byte output buffer", name, buffer_bytes);
        std::vector<int16_t> pcm = decode_stream(stream, buffer_bytes, 0, label);
        same_pcm(reference, pcm, label);
    }

    // 20 ms of output and small input chunks together: the demuxer must wait while a packet is in
    // flight
    {
        char label[96];
        std::snprintf(label, sizeof(label), "%s with a 3840-byte buffer and 64-byte input", name);
        std::vector<int16_t> pcm = decode_stream(stream, 3840, 64, label);
        same_pcm(reference, pcm, label);
    }
}

// OpusPacketDecoder directly: small buffers must match the whole-packet decode
void test_raw_packets(int group) {
    std::printf("OpusPacketDecoder, %d frame(s) per packet\n", group);
    std::vector<std::vector<uint8_t>> frames = encode_frames(6 * group);
    std::vector<std::vector<uint8_t>> packets = group_frames(frames, group);
    if (packets.empty()) {
        check(false, "packets built");
        return;
    }
    const size_t packet_bytes = static_cast<size_t>(FRAME_SAMPLES) * static_cast<size_t>(group) *
                                CHANNELS * sizeof(int16_t);

    std::vector<int16_t> reference;
    {
        micro_opus::OpusPacketDecoder decoder(SAMPLE_RATE, CHANNELS);
        std::vector<uint8_t> out(packet_bytes);
        for (const std::vector<uint8_t>& packet : packets) {
            size_t written = 0;
            size_t packet_consumed = 0;
            auto result = decoder.decode(packet.data(), packet.size(), out.data(), out.size(),
                                         written, packet_consumed);
            check(result == micro_opus::OPUS_PACKET_DECODER_SUCCESS,
                  "whole-packet decode succeeds");
            check(written == packet_bytes, "whole-packet decode fills the packet");
            check(decoder.get_pending_bytes() == 0, "whole-packet decode leaves nothing pending");
            append_pcm(reference, out, written);
        }
    }

    for (size_t buffer_bytes : BUFFER_SIZES) {
        micro_opus::OpusPacketDecoder decoder(SAMPLE_RATE, CHANNELS);
        std::vector<uint8_t> out(buffer_bytes);
        std::vector<int16_t> pcm;
        for (const std::vector<uint8_t>& packet : packets) {
            size_t written = 0;
            size_t packet_consumed = 0;
            auto result = decoder.decode(packet.data(), packet.size(), out.data(), out.size(),
                                         written, packet_consumed);
            if (result != micro_opus::OPUS_PACKET_DECODER_SUCCESS) {
                check(false, "partial decode succeeds");
                break;
            }
            append_pcm(pcm, out, written);
            size_t guard = 0;
            while (decoder.get_pending_bytes() > 0) {
                if (++guard > MAX_ITERATIONS) {
                    check(false, "draining terminates");
                    break;
                }
                // The same packet again, until its output is done
                result = decoder.decode(packet.data(), packet.size(), out.data(), out.size(),
                                        written, packet_consumed);
                if (result != micro_opus::OPUS_PACKET_DECODER_SUCCESS || written == 0) {
                    check(false, "pending decode makes progress");
                    break;
                }
                append_pcm(pcm, out, written);
            }
        }
        char label[96];
        std::snprintf(label, sizeof(label), "OpusPacketDecoder group %d, %zu-byte buffer", group,
                      buffer_bytes);
        same_pcm(reference, pcm, label);
    }
}

// Packet-loss concealment follows the same contract as decode(): 60 ms concealed through 20 ms
// takes three calls, the last two draining with decode(nullptr, 0, ...).
void test_conceal_partial() {
    std::printf("Packet-loss concealment with a 20 ms buffer\n");
    std::vector<std::vector<uint8_t>> frames = encode_frames(3);
    if (frames.size() < 3) {
        return;
    }
    const size_t frame_bytes = static_cast<size_t>(FRAME_SAMPLES) * CHANNELS * sizeof(int16_t);
    constexpr size_t SPAN = static_cast<size_t>(FRAME_SAMPLES) * 3;

    std::vector<int16_t> reference;
    {
        micro_opus::OpusPacketDecoder decoder(SAMPLE_RATE, CHANNELS);
        std::vector<uint8_t> out(frame_bytes * 3);
        size_t written = 0;
        size_t packet_consumed = 0;
        auto result = decoder.decode(frames[0].data(), frames[0].size(), out.data(), out.size(),
                                     written, packet_consumed);
        check(result == micro_opus::OPUS_PACKET_DECODER_SUCCESS, "priming decode succeeds");
        result = decoder.conceal_loss(out.data(), out.size(), SPAN, written);
        check(result == micro_opus::OPUS_PACKET_DECODER_SUCCESS, "whole-buffer conceal succeeds");
        check(written == frame_bytes * 3, "conceal fills three frames");
        reference.clear();
        append_pcm(reference, out, written);
    }

    micro_opus::OpusPacketDecoder decoder(SAMPLE_RATE, CHANNELS);
    std::vector<uint8_t> big(frame_bytes);
    size_t written = 0;
    size_t packet_consumed = 0;
    auto result = decoder.decode(frames[0].data(), frames[0].size(), big.data(), big.size(),
                                 written, packet_consumed);
    check(result == micro_opus::OPUS_PACKET_DECODER_SUCCESS, "priming decode succeeds");

    std::vector<uint8_t> out(frame_bytes);
    std::vector<int16_t> pcm;
    result = decoder.conceal_loss(out.data(), out.size(), SPAN, written);
    check(result == micro_opus::OPUS_PACKET_DECODER_SUCCESS, "partial conceal succeeds");
    check(written == frame_bytes && decoder.get_pending_bytes() == frame_bytes * 2,
          "partial conceal writes 20 ms, leaving 40 ms");
    append_pcm(pcm, out, written);
    size_t guard = 0;
    while (decoder.get_pending_bytes() > 0) {
        if (++guard > MAX_ITERATIONS) {
            check(false, "conceal draining terminates");
            break;
        }
        result = decoder.decode(nullptr, 0, out.data(), out.size(), written, packet_consumed);
        if (result != micro_opus::OPUS_PACKET_DECODER_SUCCESS || written == 0) {
            check(false, "pending conceal output makes progress");
            break;
        }
        append_pcm(pcm, out, written);
    }
    same_pcm(reference, pcm, "partial conceal_loss");

    // conceal_loss() is refused while a packet is in flight
    std::vector<std::vector<uint8_t>> grouped = group_frames(frames, 3);
    if (grouped.empty()) {
        check(false, "3-frame packet built");
        return;
    }
    micro_opus::OpusPacketDecoder busy(SAMPLE_RATE, CHANNELS);
    result = busy.decode(grouped[0].data(), grouped[0].size(), out.data(), out.size(), written,
                         packet_consumed);
    check(result == micro_opus::OPUS_PACKET_DECODER_SUCCESS, "partial decode succeeds");
    check(busy.get_pending_bytes() > 0, "partial decode leaves the packet in flight");
    result = busy.conceal_loss(out.data(), out.size(), FRAME_SAMPLES, written);
    check(result == micro_opus::OPUS_PACKET_DECODER_ERROR_INPUT_INVALID,
          "conceal_loss while pending => INPUT_INVALID");
    check(written == 0, "rejected conceal_loss clears bytes_written");
}

// Encode `count` packets of `packet_samples` sine audio, SILK-only (VoIP, 16 kbps) or CELT-only,
// so concealment runs after each codec and frame size.
std::vector<std::vector<uint8_t>> encode_packets(int count, int packet_samples, bool silk) {
    std::vector<std::vector<uint8_t>> packets;
    int err = 0;
    OpusEncoder* enc = opus_encoder_create(
        static_cast<opus_int32>(SAMPLE_RATE), CHANNELS,
        silk ? OPUS_APPLICATION_VOIP : OPUS_APPLICATION_RESTRICTED_LOWDELAY, &err);
    if (enc == nullptr || err != OPUS_OK) {
        std::printf("  FAIL: opus_encoder_create returned %d\n", err);
        ++g_failures;
        return packets;
    }
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(silk ? 16000 : 96000));
    if (silk) {
        opus_encoder_ctl(enc, OPUS_SET_BANDWIDTH(OPUS_BANDWIDTH_WIDEBAND));
    }
#pragma GCC diagnostic pop
    // Enough 20 ms sine frames for every packet, sliced into packet_samples pieces
    const size_t total = static_cast<size_t>(count) * static_cast<size_t>(packet_samples);
    std::vector<int16_t> audio;
    std::vector<int16_t> frame;
    for (int f = 0; audio.size() < total * CHANNELS; ++f) {
        fill_sine(frame, f);
        audio.insert(audio.end(), frame.begin(), frame.end());
    }
    std::vector<uint8_t> encoded(MAX_PACKET_BYTES);
    for (int p = 0; p < count; ++p) {
        const int16_t* pcm = audio.data() + static_cast<size_t>(p * packet_samples) * CHANNELS;
        int len = opus_encode(enc, pcm, packet_samples, encoded.data(),
                              static_cast<opus_int32>(encoded.size()));
        if (len <= 0) {
            std::printf("  FAIL: opus_encode returned %d\n", len);
            ++g_failures;
            break;
        }
        packets.emplace_back(encoded.begin(), encoded.begin() + len);
    }
    opus_encoder_destroy(enc);
    return packets;
}

// conceal_loss() conceals a span longer than 20 ms in 20 ms units, with any remainder as a shorter
// last unit (to bound libopus's scratch). The PCM must match one opus_decode(NULL) call over the
// whole span, at every buffer size, including the packet decoded after the loss.
void test_conceal_chunked() {
    std::printf("Long concealment spans match one libopus PLC call\n");
    constexpr int MS = SAMPLE_RATE / 1000;  // samples per ms at 48 kHz
    struct Scenario {
        const char* label;
        bool silk;
        int packet_samples;  // of the packets around the loss (sets libopus's frame size)
        int span;            // samples concealed
    };
    const Scenario scenarios[] = {
        {"CELT 20 ms, conceal 7.5 ms", false, 20 * MS, 15 * MS / 2},
        {"CELT 20 ms, conceal 40 ms", false, 20 * MS, 40 * MS},
        {"CELT 20 ms, conceal 120 ms", false, 20 * MS, 120 * MS},
        {"CELT 20 ms, conceal 130 ms", false, 20 * MS, 130 * MS},
        {"CELT 10 ms, conceal 50 ms", false, 10 * MS, 50 * MS},
        {"SILK 60 ms, conceal 30 ms", true, 60 * MS, 30 * MS},
        {"SILK 60 ms, conceal 60 ms", true, 60 * MS, 60 * MS},
        {"SILK 60 ms, conceal 120 ms", true, 60 * MS, 120 * MS},
        {"SILK 20 ms, conceal 100 ms", true, 20 * MS, 100 * MS},
        {"SILK 20 ms, conceal 1 s", true, 20 * MS, 1000 * MS},
    };
    // 0: the whole span; then 20 ms, 20 ms and a frame, and 40 ms
    const size_t frame_bytes = static_cast<size_t>(FRAME_SAMPLES) * CHANNELS * sizeof(int16_t);
    const size_t buffer_sizes[] = {0, frame_bytes, frame_bytes + CHANNELS * sizeof(int16_t),
                                   frame_bytes * 2};

    for (const Scenario& s : scenarios) {
        std::vector<std::vector<uint8_t>> packets = encode_packets(4, s.packet_samples, s.silk);
        if (packets.size() != 4) {
            return;
        }
        const size_t max_samples =
            static_cast<size_t>(std::max(s.packet_samples, s.span)) * CHANNELS;

        // Reference: raw libopus, packets 0-1, one PLC call for the span, then packet 3
        std::vector<int16_t> reference;
        {
            int err = 0;
            OpusDecoder* dec =
                opus_decoder_create(static_cast<opus_int32>(SAMPLE_RATE), CHANNELS, &err);
            std::vector<int16_t> out(max_samples);
            for (int p : {0, 1, -1, 3}) {
                int n = (p < 0)
                            ? opus_decode(dec, nullptr, 0, out.data(), s.span, 0)
                            : opus_decode(
                                  dec, packets[static_cast<size_t>(p)].data(),
                                  static_cast<opus_int32>(packets[static_cast<size_t>(p)].size()),
                                  out.data(), s.packet_samples, 0);
                check(n > 0, "reference decode succeeds");
                if (n > 0) {
                    reference.insert(reference.end(), out.begin(),
                                     out.begin() + static_cast<std::ptrdiff_t>(n) * CHANNELS);
                }
            }
            opus_decoder_destroy(dec);
        }

        for (size_t buffer_bytes : buffer_sizes) {
            // 0: a buffer that holds the whole span (and every packet) in one call
            const size_t size = (buffer_bytes == 0) ? max_samples * sizeof(int16_t) : buffer_bytes;
            micro_opus::OpusPacketDecoder decoder(SAMPLE_RATE, CHANNELS);
            std::vector<uint8_t> out(size);
            std::vector<int16_t> pcm;
            for (int p : {0, 1, -1, 3}) {
                size_t written = 0;
                size_t packet_consumed = 0;
                auto result =
                    (p < 0) ? decoder.conceal_loss(out.data(), out.size(),
                                                   static_cast<size_t>(s.span), written)
                            : decoder.decode(packets[static_cast<size_t>(p)].data(),
                                             packets[static_cast<size_t>(p)].size(), out.data(),
                                             out.size(), written, packet_consumed);
                check(result == micro_opus::OPUS_PACKET_DECODER_SUCCESS, "wrapper call succeeds");
                if (p < 0) {
                    check(written + decoder.get_pending_bytes() ==
                              static_cast<size_t>(s.span) * CHANNELS * sizeof(int16_t),
                          "conceal_loss reports the whole span as written + pending");
                }
                append_pcm(pcm, out, written);
                size_t guard = 0;
                while (decoder.get_pending_bytes() > 0 && ++guard < MAX_ITERATIONS) {
                    const size_t before = decoder.get_pending_bytes();
                    // The packet again, or nothing while concealment is left
                    const uint8_t* again =
                        (p < 0) ? nullptr : packets[static_cast<size_t>(p)].data();
                    const size_t again_len = (p < 0) ? 0 : packets[static_cast<size_t>(p)].size();
                    result = decoder.decode(again, again_len, out.data(), out.size(), written,
                                            packet_consumed);
                    if (result != micro_opus::OPUS_PACKET_DECODER_SUCCESS || written == 0) {
                        check(false, "pending output makes progress");
                        break;
                    }
                    check(decoder.get_pending_bytes() == before - written,
                          "pending bytes drop by exactly what was written");
                    append_pcm(pcm, out, written);
                }
            }
            char label[96];
            std::snprintf(label, sizeof(label), "%s, %zu-byte buffer", s.label, size);
            same_pcm(reference, pcm, label);
        }
    }

    // A span that is not a multiple of 2.5 ms is refused before any audio is output
    std::vector<std::vector<uint8_t>> packets = encode_packets(1, FRAME_SAMPLES, false);
    if (packets.empty()) {
        return;
    }
    micro_opus::OpusPacketDecoder decoder(SAMPLE_RATE, CHANNELS);
    std::vector<uint8_t> out(static_cast<size_t>(FRAME_SAMPLES) * CHANNELS * sizeof(int16_t) * 4);
    size_t written = 0;
    size_t packet_consumed = 0;
    auto result = decoder.decode(packets[0].data(), packets[0].size(), out.data(), out.size(),
                                 written, packet_consumed);
    check(result == micro_opus::OPUS_PACKET_DECODER_SUCCESS, "priming decode succeeds");
    result = decoder.conceal_loss(out.data(), out.size(), 2000, written);
    check(result == micro_opus::OPUS_PACKET_DECODER_ERROR_INPUT_INVALID,
          "conceal_loss of a non-2.5 ms span => INPUT_INVALID");
    check(written == 0 && decoder.get_pending_bytes() == 0,
          "refused conceal_loss outputs nothing and leaves nothing pending");

    // A span so long that rounding it up to 20 ms units would wrap size_t is refused too
    const size_t quantum = SAMPLE_RATE / 400;  // 2.5 ms
    const size_t huge = (SIZE_MAX / quantum) * quantum;
    result = decoder.conceal_loss(out.data(), out.size(), huge, written);
    check(result == micro_opus::OPUS_PACKET_DECODER_ERROR_INPUT_INVALID,
          "conceal_loss of a span near SIZE_MAX => INPUT_INVALID");
    check(written == 0 && decoder.get_pending_bytes() == 0,
          "refused huge conceal_loss outputs nothing and leaves nothing pending");
}

// OpusPacketDecoder keeps no copy: a packet whose output doesn't fit is passed again until it is
// consumed. It may move between calls; a different packet, or none, is refused without touching
// the packet in flight, and the output still matches a whole-packet buffer.
void test_packet_passed_again() {
    std::printf("OpusPacketDecoder: a packet passed again until it is consumed\n");
    std::vector<std::vector<uint8_t>> packets = group_frames(encode_frames(6), 3);
    if (packets.size() < 2) {
        check(false, "packets built");
        return;
    }
    const std::vector<uint8_t>& packet = packets[1];
    const size_t frame_bytes = static_cast<size_t>(FRAME_SAMPLES) * CHANNELS * sizeof(int16_t);

    std::vector<int16_t> reference;
    {
        micro_opus::OpusPacketDecoder decoder(SAMPLE_RATE, CHANNELS);
        std::vector<uint8_t> out(frame_bytes * 3);
        size_t written = 0;
        size_t consumed = 0;
        for (const std::vector<uint8_t>& p : packets) {
            check(decoder.decode(p.data(), p.size(), out.data(), out.size(), written, consumed) ==
                          micro_opus::OPUS_PACKET_DECODER_SUCCESS &&
                      consumed == p.size(),
                  "whole-buffer decode consumes each packet");
            append_pcm(reference, out, written);
        }
    }

    micro_opus::OpusPacketDecoder decoder(SAMPLE_RATE, CHANNELS);
    std::vector<uint8_t> out(frame_bytes);  // One 20 ms frame per call
    std::vector<int16_t> pcm;
    size_t written = 0;
    size_t consumed = 0;
    check(decoder.decode(packets[0].data(), packets[0].size(), out.data(), out.size(), written,
                         consumed) == micro_opus::OPUS_PACKET_DECODER_SUCCESS &&
              consumed == 0,
          "a packet that doesn't fit is not consumed");
    append_pcm(pcm, out, written);
    for (int guard = 0; consumed == 0 && guard < 10; ++guard) {
        check(decoder.decode(packets[0].data(), packets[0].size(), out.data(), out.size(), written,
                             consumed) == micro_opus::OPUS_PACKET_DECODER_SUCCESS,
              "the same packet again succeeds");
        append_pcm(pcm, out, written);
    }
    check(consumed == packets[0].size(), "the packet is consumed with its last frame");

    // The second packet, one frame in, then refused substitutes
    check(decoder.decode(packet.data(), packet.size(), out.data(), out.size(), written, consumed) ==
                  micro_opus::OPUS_PACKET_DECODER_SUCCESS &&
              consumed == 0,
          "second packet: first frame");
    append_pcm(pcm, out, written);
    const size_t pending = decoder.get_pending_bytes();
    written = 99;
    check(decoder.conceal_loss(out.data(), out.size(), FRAME_SAMPLES, written) ==
                  micro_opus::OPUS_PACKET_DECODER_ERROR_INPUT_INVALID &&
              written == 0,
          "conceal_loss while units of a packet are left => INPUT_INVALID");
    std::vector<uint8_t> shorter(packet.begin(), packet.end() - 1);
    std::vector<uint8_t> other_toc = packet;
    other_toc[0] = static_cast<uint8_t>(other_toc[0] ^ 0x04U);  // Stereo flag flipped
    written = 99;
    consumed = 99;
    check(decoder.decode(nullptr, 0, out.data(), out.size(), written, consumed) ==
                  micro_opus::OPUS_PACKET_DECODER_ERROR_INPUT_INVALID &&
              written == 0 && consumed == 0,
          "no packet while units are left => INPUT_INVALID, nothing written or consumed");
    written = 99;
    consumed = 99;
    check(decoder.decode(shorter.data(), shorter.size(), out.data(), out.size(), written,
                         consumed) == micro_opus::OPUS_PACKET_DECODER_ERROR_INPUT_INVALID &&
              written == 0 && consumed == 0,
          "a packet of another length => INPUT_INVALID, nothing written or consumed");
    written = 99;
    consumed = 99;
    check(decoder.decode(other_toc.data(), other_toc.size(), out.data(), out.size(), written,
                         consumed) == micro_opus::OPUS_PACKET_DECODER_ERROR_INPUT_INVALID &&
              written == 0 && consumed == 0,
          "a packet with another TOC => INPUT_INVALID, nothing written or consumed");
    check(decoder.get_pending_bytes() == pending, "refused calls leave the packet in flight");

    // The rest from a copy at another address, with the original scrambled, so a decoder still
    // reading the original would decode garbage
    const std::vector<uint8_t> moved = packet;
    std::fill(packets[1].begin(), packets[1].end(), static_cast<uint8_t>(0xA5));
    for (int guard = 0; consumed == 0 && guard < 10; ++guard) {
        check(decoder.decode(moved.data(), moved.size(), out.data(), out.size(), written,
                             consumed) == micro_opus::OPUS_PACKET_DECODER_SUCCESS,
              "the packet from another address succeeds");
        append_pcm(pcm, out, written);
    }
    check(consumed == packet.size() && decoder.get_pending_bytes() == 0,
          "moved packet consumed and drained");
    same_pcm(reference, pcm, "packet passed again and moved");
    // Concealment needs no input: it ignores a new packet passed with it (consumed 0) until it is
    // out
    std::vector<std::vector<uint8_t>> singles = encode_frames(2);
    if (singles.size() < 2) {
        check(false, "single-frame packets built");
        return;
    }
    std::vector<int16_t> conceal_reference;
    {
        micro_opus::OpusPacketDecoder whole(SAMPLE_RATE, CHANNELS);
        std::vector<uint8_t> big(frame_bytes * 3);
        check(whole.decode(singles[0].data(), singles[0].size(), big.data(), big.size(), written,
                           consumed) == micro_opus::OPUS_PACKET_DECODER_SUCCESS &&
                  whole.conceal_loss(big.data(), big.size(), static_cast<size_t>(FRAME_SAMPLES) * 2,
                                     written) == micro_opus::OPUS_PACKET_DECODER_SUCCESS,
              "reference concealment");
        append_pcm(conceal_reference, big, written);
    }
    micro_opus::OpusPacketDecoder concealer(SAMPLE_RATE, CHANNELS);
    check(concealer.decode(singles[0].data(), singles[0].size(), out.data(), out.size(), written,
                           consumed) == micro_opus::OPUS_PACKET_DECODER_SUCCESS &&
              consumed == singles[0].size(),
          "single-frame packet decoded");
    std::vector<int16_t> concealed;
    check(concealer.conceal_loss(out.data(), out.size(), static_cast<size_t>(FRAME_SAMPLES) * 2,
                                 written) == micro_opus::OPUS_PACKET_DECODER_SUCCESS &&
              concealer.get_pending_bytes() == frame_bytes,
          "concealment of two frames: one written, one pending");
    append_pcm(concealed, out, written);
    check(concealer.decode(singles[1].data(), singles[1].size(), out.data(), out.size(), written,
                           consumed) == micro_opus::OPUS_PACKET_DECODER_SUCCESS &&
              consumed == 0 && written == frame_bytes && concealer.get_pending_bytes() == 0,
          "a packet passed with concealment pending: ignored, the concealment written");
    append_pcm(concealed, out, written);
    same_pcm(conceal_reference, concealed, "concealment drained past a new packet");
}

// OggOpusDecoder copies no packet either. A packet in the caller's input stays unconsumed while
// frames of it are left, so the caller passes it again with the rest of its input; a call without
// it is refused. A packet assembled in the demuxer (input fed in small chunks) needs no input.
void test_ogg_packet_left_in_input() {
    std::printf("OggOpusDecoder: a packet in flight stays in the input\n");
    std::vector<std::vector<uint8_t>> packets = group_frames(encode_frames(9), 3);
    if (packets.empty()) {
        check(false, "packets built");
        return;
    }
    const std::vector<uint8_t> stream = build_ogg_stream(packets, FRAME_SAMPLES * 3, 0);
    const size_t frame_bytes = static_cast<size_t>(FRAME_SAMPLES) * CHANNELS * sizeof(int16_t);
    const std::vector<int16_t> reference =
        decode_stream(stream, frame_bytes * 3, 0, "whole-packet buffer");

    // Whole input at once (zero copy): every packet is decoded straight from the input. Each call
    // gets a fresh copy of the unconsumed input, scrambled afterwards and kept alive for the whole
    // test (so no later copy can reuse its address), so a decoder that kept a pointer into an
    // earlier input would decode garbage.
    std::vector<std::vector<uint8_t>> retired;
    micro_opus::OggOpusDecoder decoder;
    std::vector<uint8_t> out(frame_bytes);
    std::vector<int16_t> pcm;
    size_t pos = 0;
    size_t refusals = 0;
    for (size_t iterations = 0; pos < stream.size() || decoder.get_pending_samples() > 0;
         ++iterations) {
        if (iterations > MAX_ITERATIONS) {
            check(false, "left-in-input decode terminates");
            return;
        }
        size_t consumed = 99;
        size_t samples = 99;
        if (decoder.get_pending_samples() > 0) {
            // Without its input, a packet with frames left can't go on: refused, nothing
            // consumed
            auto alone = decoder.decode(nullptr, 0, out.data(), out.size(), consumed, samples);
            if (alone == micro_opus::OGG_OPUS_INPUT_INVALID && consumed == 0 && samples == 0) {
                ++refusals;
                // Shorter than the packet, or not starting with it: refused the same way, and
                // the packet stays in flight for the right input below
                std::vector<uint8_t> wrong(stream.begin() + static_cast<std::ptrdiff_t>(pos),
                                           stream.end());
                wrong[0] = static_cast<uint8_t>(wrong[0] ^ 0x04U);
                consumed = 99;
                samples = 99;
                auto short_result = decoder.decode(stream.data() + pos, 1, out.data(), out.size(),
                                                   consumed, samples);
                const bool short_refused = short_result == micro_opus::OGG_OPUS_INPUT_INVALID &&
                                           consumed == 0 && samples == 0;
                consumed = 99;
                samples = 99;
                auto wrong_result = decoder.decode(wrong.data(), wrong.size(), out.data(),
                                                   out.size(), consumed, samples);
                const bool wrong_refused = wrong_result == micro_opus::OGG_OPUS_INPUT_INVALID &&
                                           consumed == 0 && samples == 0;
                if (!short_refused || !wrong_refused) {
                    check(false, "input shorter than the packet, or another TOC => refused");
                    return;
                }
            } else {
                check(false, "without its input: refused");
                return;
            }
        }
        std::vector<uint8_t> window(stream.begin() + static_cast<std::ptrdiff_t>(pos),
                                    stream.end());
        auto result = decoder.decode(window.empty() ? nullptr : window.data(), window.size(),
                                     out.data(), out.size(), consumed, samples);
        std::fill(window.begin(), window.end(), static_cast<uint8_t>(0xA5));
        retired.push_back(std::move(window));  // Alive, so no later window reuses its address
        if (result != micro_opus::OGG_OPUS_OK) {
            check(false, "left-in-input decode succeeds");
            return;
        }
        pos += consumed;
        append_pcm(pcm, out, samples * CHANNELS * sizeof(int16_t));
    }
    check(refusals > 0, "packets stayed in the input while in flight");
    check(pos == stream.size(), "the whole stream is consumed");
    same_pcm(reference, pcm, "packets left in the input");

    // Small input chunks: packets are assembled in the demuxer, which keeps them while in flight,
    // so while one is in flight the rest of it is written with no input at all
    micro_opus::OggOpusDecoder chunked;
    std::vector<int16_t> chunked_pcm;
    size_t drained_without_input = 0;
    pos = 0;
    for (size_t iterations = 0; pos < stream.size() || chunked.get_pending_samples() > 0;
         ++iterations) {
        if (iterations > MAX_ITERATIONS) {
            check(false, "7-byte chunk decode terminates");
            return;
        }
        size_t consumed = 0;
        size_t samples = 0;
        if (chunked.get_pending_samples() > 0) {
            if (chunked.decode(nullptr, 0, out.data(), out.size(), consumed, samples) !=
                    micro_opus::OGG_OPUS_OK ||
                consumed != 0 || samples == 0) {
                check(false, "a packet in the demuxer's buffer drains with no input");
                return;
            }
            ++drained_without_input;
            append_pcm(chunked_pcm, out, samples * CHANNELS * sizeof(int16_t));
            continue;
        }
        const size_t feed = std::min<size_t>(7, stream.size() - pos);
        if (chunked.decode(stream.data() + pos, feed, out.data(), out.size(), consumed, samples) !=
            micro_opus::OGG_OPUS_OK) {
            check(false, "7-byte chunk decode succeeds");
            return;
        }
        pos += consumed;
        append_pcm(chunked_pcm, out, samples * CHANNELS * sizeof(int16_t));
    }
    check(drained_without_input > 0, "packets in the demuxer's buffer were in flight");
    same_pcm(reference, chunked_pcm, "packets assembled in the demuxer");

    // Mixed: a caller that reads 1 to 1500 more bytes per call into its buffer and passes all of
    // its unconsumed input, with output buffers of 960 (20 ms) to 2959 stereo frames, varied every
    // call, so packets in flight come from the input and from the demuxer in turn
    micro_opus::OggOpusDecoder mixed;
    std::vector<int16_t> mixed_pcm;
    uint32_t rng = 2026;
    auto next = [&rng](uint32_t range) {
        rng = rng * 1664525U + 1013904223U;
        return 1U + (rng >> 8) % range;
    };
    pos = 0;
    size_t buffered = 0;  // End of the bytes read so far; [pos, buffered) is unconsumed
    for (size_t iterations = 0; pos < stream.size() || mixed.get_pending_samples() > 0;
         ++iterations) {
        if (iterations > MAX_ITERATIONS) {
            check(false, "mixed chunking terminates");
            return;
        }
        buffered = std::min<size_t>(buffered + next(1500), stream.size());
        std::vector<uint8_t> window(stream.begin() + static_cast<std::ptrdiff_t>(pos),
                                    stream.begin() + static_cast<std::ptrdiff_t>(buffered));
        std::vector<uint8_t> mixed_out(static_cast<size_t>(FRAME_SAMPLES - 1 + next(2000)) *
                                       CHANNELS * sizeof(int16_t));
        size_t consumed = 0;
        size_t samples = 0;
        auto result = mixed.decode(window.empty() ? nullptr : window.data(), window.size(),
                                   mixed_out.data(), mixed_out.size(), consumed, samples);
        std::fill(window.begin(), window.end(), static_cast<uint8_t>(0xA5));
        retired.push_back(std::move(window));
        if (result != micro_opus::OGG_OPUS_OK) {
            check(false, "mixed chunking decode succeeds");
            return;
        }
        pos += consumed;
        append_pcm(mixed_pcm, mixed_out, samples * CHANNELS * sizeof(int16_t));
    }
    same_pcm(reference, mixed_pcm, "mixed input chunks and output buffers");
}

// Both decoders refuse buffers below 20 ms
void test_below_twenty_ms() {
    std::printf("Output buffers below 20 ms\n");
    std::vector<std::vector<uint8_t>> frames = encode_frames(1);
    if (frames.empty()) {
        return;
    }
    // One stereo frame (4 bytes) short of 20 ms
    std::vector<uint8_t> out(static_cast<size_t>(FRAME_SAMPLES - 1) * CHANNELS * sizeof(int16_t));

    micro_opus::OpusPacketDecoder decoder(SAMPLE_RATE, CHANNELS);
    size_t written = 7;
    size_t packet_consumed = 0;
    auto result = decoder.decode(frames[0].data(), frames[0].size(), out.data(), out.size(),
                                 written, packet_consumed);
    check(result == micro_opus::OPUS_PACKET_DECODER_ERROR_OUTPUT_BUFFER_TOO_SMALL,
          "OpusPacketDecoder rejects a buffer below 20 ms");
    check(written == 0, "rejected decode clears bytes_written");
    check(decoder.get_pending_bytes() == 0, "rejected decode decodes nothing");

    std::vector<uint8_t> stream = build_ogg_stream(frames, FRAME_SAMPLES, 0);
    micro_opus::OggOpusDecoder ogg;
    size_t pos = 0;
    size_t consumed = 0;
    size_t samples = 0;
    micro_opus::OggOpusResult ogg_result = micro_opus::OGG_OPUS_OK;
    // Headers accept any buffer; the first audio packet must be refused
    for (size_t i = 0; i < MAX_ITERATIONS; ++i) {
        ogg_result = ogg.decode(stream.data() + pos, stream.size() - pos, out.data(), out.size(),
                                consumed, samples);
        if (ogg_result != micro_opus::OGG_OPUS_OK) {
            break;
        }
        pos += consumed;
        if (consumed == 0 && samples == 0) {
            break;
        }
    }
    check(ogg_result == micro_opus::OGG_OPUS_OUTPUT_BUFFER_TOO_SMALL,
          "OggOpusDecoder rejects a buffer below 20 ms once decoding begins");

    // The rejection must clear both counters
    consumed = 777;
    samples = 777;
    ogg_result = ogg.decode(stream.data() + pos, stream.size() - pos, out.data(), out.size(),
                            consumed, samples);
    check(ogg_result == micro_opus::OGG_OPUS_OUTPUT_BUFFER_TOO_SMALL,
          "OggOpusDecoder keeps rejecting the buffer below 20 ms");
    check(consumed == 0, "rejected decode clears bytes_consumed");
    check(samples == 0, "rejected decode clears samples_decoded");
}

// End trimming that ends exactly at a call's boundary: 60 ms packets through 20 ms, the last
// packet trimmed to its first two frames. The call that outputs the second leaves the third
// undecoded and nothing in flight, so the next call must hit the EOS guard rather than return an
// empty success or decode the trimmed frame.
void test_trim_ends_at_buffer_boundary() {
    std::printf("End trimming that ends exactly at a buffer boundary\n");
    constexpr uint64_t END_TRIM = FRAME_SAMPLES;  // The last packet keeps two of its three frames
    std::vector<std::vector<uint8_t>> packets = group_frames(encode_frames(12), 3);
    if (packets.empty()) {
        return;
    }
    std::vector<uint8_t> stream = build_ogg_stream(packets, FRAME_SAMPLES * 3, END_TRIM);

    micro_opus::OggOpusDecoder decoder;
    std::vector<uint8_t> out(static_cast<size_t>(FRAME_SAMPLES) * CHANNELS * sizeof(int16_t));
    size_t pos = 0;
    size_t total = 0;
    size_t iterations = 0;
    while (pos < stream.size() || decoder.get_pending_samples() > 0) {
        if (++iterations > MAX_ITERATIONS) {
            check(false, "trim-boundary decode terminates");
            return;
        }
        size_t consumed = 0;
        size_t samples = 0;
        const size_t available = stream.size() - pos;
        auto result = decoder.decode(available > 0 ? stream.data() + pos : nullptr, available,
                                     out.data(), out.size(), consumed, samples);
        if (result != micro_opus::OGG_OPUS_OK) {
            check(false, "trim-boundary decode succeeds");
            return;
        }
        pos += consumed;
        total += samples;
        if (consumed == 0 && samples == 0) {
            check(false, "trim-boundary decode makes progress while output is pending");
            return;
        }
    }
    check(total == packets.size() * static_cast<size_t>(FRAME_SAMPLES) * 3 - PRE_SKIP - END_TRIM,
          "trim-boundary decode outputs every kept sample");

    size_t consumed = 99;
    size_t samples = 99;
    auto result = decoder.decode(nullptr, 0, out.data(), out.size(), consumed, samples);
    check(result == micro_opus::OGG_OPUS_INPUT_INVALID,
          "the call after the stream drains reaches the end-of-stream guard");
    check(consumed == 0 && samples == 0, "the end-of-stream rejection outputs nothing");
}

// A packet that fails to decode leaves pre-skip and granule tracking untouched, so the rest of
// the stream decodes exactly as if the packet were absent
void test_failed_packet_keeps_bookkeeping() {
    std::printf("A failed packet leaves pre-skip and granule tracking untouched\n");
    std::vector<std::vector<uint8_t>> frames = encode_frames(4);
    if (frames.empty()) {
        return;
    }
    // Code 3, three 20 ms CELT frames (60 ms) of equal size, with a payload of 4 bytes that
    // doesn't split three ways: the TOC and frame count are valid but the framing is not, so the
    // decode fails, through the whole-packet path (60 ms buffer) or the unit path (20 ms)
    std::vector<std::vector<uint8_t>> with_bad = {{0xFB, 0x03, 0x00, 0x00, 0x00, 0x00}};
    with_bad.insert(with_bad.end(), frames.begin(), frames.end());
    const std::vector<uint8_t> stream = build_ogg_stream(with_bad, FRAME_SAMPLES, 0);

    const size_t whole_bytes = static_cast<size_t>(FRAME_SAMPLES) * CHANNELS * sizeof(int16_t);
    const std::vector<int16_t> reference =
        decode_stream(build_ogg_stream(frames, FRAME_SAMPLES, 0), whole_bytes, 0, "reference");

    const size_t sizes[] = {whole_bytes * 3, whole_bytes};
    for (size_t buffer_bytes : sizes) {
        micro_opus::OggOpusDecoder decoder;
        std::vector<uint8_t> out(buffer_bytes);
        std::vector<int16_t> pcm;
        size_t pos = 0;
        size_t errors = 0;
        size_t iterations = 0;
        while (pos < stream.size() || decoder.get_pending_samples() > 0) {
            if (++iterations > MAX_ITERATIONS) {
                check(false, "decode after a failed packet terminates");
                return;
            }
            size_t consumed = 0;
            size_t samples = 0;
            const size_t available = stream.size() - pos;
            auto result = decoder.decode(available > 0 ? stream.data() + pos : nullptr, available,
                                         out.data(), out.size(), consumed, samples);
            if (result != micro_opus::OGG_OPUS_OK) {
                ++errors;
                if (errors > 1 || consumed == 0) {
                    check(false, "only the bad packet fails, and it is consumed");
                    return;
                }
            }
            pos += consumed;
            append_pcm(pcm, out, samples * CHANNELS * sizeof(int16_t));
        }
        check(errors == 1, "the bad packet reports an error");
        same_pcm(reference, pcm,
                 buffer_bytes == whole_bytes
                     ? "failed packet, 20 ms buffer: rest matches the reference"
                     : "failed packet, 60 ms buffer: rest matches the reference");
    }
}

// Corrupt packets fail at any buffer size and leave the decoder usable
void test_corrupt_packet() {
    std::printf("Corrupt packets at both buffer sizes\n");
    std::vector<std::vector<uint8_t>> frames = encode_frames(2);
    if (frames.empty()) {
        return;
    }
    const size_t frame_bytes = static_cast<size_t>(FRAME_SAMPLES) * CHANNELS * sizeof(int16_t);
    const uint8_t config = static_cast<uint8_t>(frames[0][0] & 0xFC);
    const std::vector<std::vector<uint8_t>> corrupt_packets = {
        // Code 3 with a frame count of 0
        {0xFB, 0x00, 0x00},
        // A valid frame count (two 20 ms frames) with invalid frame lengths: code 1 (two equal
        // frames) with an odd payload, and code 2 with a first frame longer than the packet.
        // With a 20 ms buffer, the packet parse that rejects them runs only at the first unit.
        {static_cast<uint8_t>(config | 0x01), 0x00, 0x00, 0x00},
        {static_cast<uint8_t>(config | 0x02), 0x05, 0x00},
    };

    const size_t sizes[] = {frame_bytes * 6, frame_bytes};
    for (const std::vector<uint8_t>& corrupt : corrupt_packets) {
        for (size_t buffer_bytes : sizes) {
            micro_opus::OpusPacketDecoder decoder(SAMPLE_RATE, CHANNELS);
            std::vector<uint8_t> out(buffer_bytes);
            size_t written = 99;
            size_t packet_consumed = 0;
            auto result = decoder.decode(corrupt.data(), corrupt.size(), out.data(), out.size(),
                                         written, packet_consumed);
            check(result == micro_opus::OPUS_PACKET_DECODER_ERROR_DECODE_FAILED,
                  "corrupt packet => DECODE_FAILED");
            check(packet_consumed == corrupt.size(), "a dropped packet is consumed");
            check(written == 0, "failed decode clears bytes_written");
            check(decoder.get_pending_bytes() == 0, "failed decode leaves nothing pending");

            // The decoder still takes the next good packet.
            result = decoder.decode(frames[0].data(), frames[0].size(), out.data(), out.size(),
                                    written, packet_consumed);
            check(result == micro_opus::OPUS_PACKET_DECODER_SUCCESS,
                  "decoder recovers after a corrupt packet");
            check(written > 0, "recovery decode outputs audio");
        }
    }
}

}  // namespace

int main() {
    std::printf("Partial output equivalence tests\n\n");

    test_stream("Single-frame packets", 1, 0);
    test_stream("Single-frame packets with end trimming", 1, 471);
    test_stream("Three-frame (60 ms) packets", 3, 0);
    test_stream("Six-frame (120 ms) packets with end trimming", 6, 1301);

    test_raw_packets(1);
    test_raw_packets(3);
    test_raw_packets(6);

    test_packet_passed_again();
    test_ogg_packet_left_in_input();
    test_conceal_partial();
    test_conceal_chunked();
    test_below_twenty_ms();
    test_trim_ends_at_buffer_boundary();
    test_corrupt_packet();
    test_failed_packet_keeps_bookkeeping();

    if (g_failures > 0) {
        std::printf("\nFAILED: %d check(s)\n", g_failures);
        return 1;
    }
    std::printf("\nAll partial output checks passed\n");
    return 0;
}
