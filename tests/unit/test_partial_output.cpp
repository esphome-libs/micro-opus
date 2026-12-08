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

// Equivalence test for partial output: decoding a stream into a buffer smaller than a packet must
// produce exactly the same PCM as decoding it into a whole-packet buffer. Builds real Ogg Opus
// streams in memory (libopus-encoded sine packets) with both single-frame and multi-frame packets,
// then decodes each one at a range of output buffer sizes, from one frame upward, and requires
// byte-identical output. Also covers OpusPacketDecoder directly, packet-loss concealment, and the
// buffer size below which the decoders refuse to decode. Build with -DENABLE_SANITIZERS=ON to
// catch overruns in the holding and packet-copy buffers.

#include "micro_opus/ogg_opus_decoder.h"
#include "micro_opus/opus_packet_decoder.h"
#include "ogg_mux.h"
#include "opus.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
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

// One 20 ms stereo sine frame, phase-continuous across calls so the encoder sees real audio.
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
    // Constant bitrate keeps every frame the same configuration, which the repacketizer below
    // requires when it merges frames into one packet.
    // OPUS_SET_* expand to libopus control macros that cast C-style internally (opus_defines.h);
    // silence -Wold-style-cast for these vendored-macro calls.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(96000));
    opus_encoder_ctl(enc, OPUS_SET_VBR(0));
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

// Merge `group` consecutive 20 ms frames into one Opus packet (RFC 6716 code 2/3 framing), so the
// decoder has to split packets on frame boundaries. group == 1 returns the frames unchanged.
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

// Mux packets into a complete Ogg Opus byte stream, one packet per page. The EOS page's granule
// position is short by `end_trim` samples so gapless end trimming has something to drop.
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

// Decode a whole stream with an output buffer of exactly `buffer_bytes`, returning the PCM.
std::vector<int16_t> decode_stream(const std::vector<uint8_t>& stream, size_t buffer_bytes,
                                   size_t input_chunk, const char* label) {
    micro_opus::OggOpusDecoder decoder;
    std::vector<uint8_t> out(buffer_bytes);
    std::vector<int16_t> pcm;
    size_t pos = 0;
    size_t iterations = 0;

    // Stop once the input is used up and nothing is pending: that is the documented end of the
    // stream. A further call would hit the decoder's RFC 7845 end-of-stream guard.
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

// Every stream is decoded at these output buffer sizes. 4 bytes is one stereo frame (the floor);
// the rest straddle Opus frame boundaries in awkward ways, including sizes that are not a whole
// number of frames and sizes just above and below one 20 ms frame (3840 bytes).
const size_t kBufferSizes[] = {4, 6, 8, 44, 100, 1000, 3836, 3840, 3844, 7680, 11524};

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

    // Reference: an output buffer that takes any packet whole, fed the entire stream at once.
    const size_t whole_packet_bytes =
        static_cast<size_t>(samples_per_packet) * CHANNELS * sizeof(int16_t);
    std::vector<int16_t> reference = decode_stream(stream, whole_packet_bytes, 0, "reference");
    check(!reference.empty(), "reference decode produced audio");

    const size_t expected_samples =
        static_cast<size_t>(packets.size()) * static_cast<size_t>(samples_per_packet) - PRE_SKIP -
        end_trim;
    check(reference.size() == expected_samples * CHANNELS,
          "reference sample count matches pre-skip and end trimming");

    for (size_t buffer_bytes : kBufferSizes) {
        char label[96];
        std::snprintf(label, sizeof(label), "%s with a %zu-byte output buffer", name, buffer_bytes);
        std::vector<int16_t> pcm = decode_stream(stream, buffer_bytes, 0, label);
        same_pcm(reference, pcm, label);
    }

    // Small output buffer and tiny input chunks at the same time: the demuxer must not advance
    // while a packet still has output owed.
    {
        char label[96];
        std::snprintf(label, sizeof(label), "%s with a 100-byte buffer and 64-byte input", name);
        std::vector<int16_t> pcm = decode_stream(stream, 100, 64, label);
        same_pcm(reference, pcm, label);
    }
}

// OpusPacketDecoder on its own, with multi-frame packets: draining a packet one small buffer at a
// time must match the whole-packet decode.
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
            auto result =
                decoder.decode(packet.data(), packet.size(), out.data(), out.size(), written);
            check(result == micro_opus::OPUS_PACKET_DECODER_SUCCESS,
                  "whole-packet decode succeeds");
            check(written == packet_bytes, "whole-packet decode fills the packet");
            check(decoder.get_pending_bytes() == 0, "whole-packet decode leaves nothing pending");
            const int16_t* samples16 = reinterpret_cast<const int16_t*>(out.data());
            reference.insert(reference.end(), samples16, samples16 + written / sizeof(int16_t));
        }
    }

    for (size_t buffer_bytes : kBufferSizes) {
        micro_opus::OpusPacketDecoder decoder(SAMPLE_RATE, CHANNELS);
        std::vector<uint8_t> out(buffer_bytes);
        std::vector<int16_t> pcm;
        for (const std::vector<uint8_t>& packet : packets) {
            size_t written = 0;
            auto result =
                decoder.decode(packet.data(), packet.size(), out.data(), out.size(), written);
            if (result != micro_opus::OPUS_PACKET_DECODER_SUCCESS) {
                check(false, "partial decode succeeds");
                break;
            }
            const int16_t* samples16 = reinterpret_cast<const int16_t*>(out.data());
            pcm.insert(pcm.end(), samples16, samples16 + written / sizeof(int16_t));
            size_t guard = 0;
            while (decoder.get_pending_bytes() > 0) {
                if (++guard > MAX_ITERATIONS) {
                    check(false, "draining terminates");
                    break;
                }
                result = decoder.decode(nullptr, 0, out.data(), out.size(), written);
                if (result != micro_opus::OPUS_PACKET_DECODER_SUCCESS || written == 0) {
                    check(false, "pending decode makes progress");
                    break;
                }
                pcm.insert(pcm.end(), samples16, samples16 + written / sizeof(int16_t));
            }
        }
        char label[96];
        std::snprintf(label, sizeof(label), "OpusPacketDecoder group %d, %zu-byte buffer", group,
                      buffer_bytes);
        same_pcm(reference, pcm, label);
    }
}

// Packet-loss concealment follows the same contract as decode().
void test_conceal_partial() {
    std::printf("Packet-loss concealment with a small buffer\n");
    std::vector<std::vector<uint8_t>> frames = encode_frames(2);
    if (frames.empty()) {
        return;
    }
    const size_t frame_bytes = static_cast<size_t>(FRAME_SAMPLES) * CHANNELS * sizeof(int16_t);

    std::vector<int16_t> reference;
    {
        micro_opus::OpusPacketDecoder decoder(SAMPLE_RATE, CHANNELS);
        std::vector<uint8_t> out(frame_bytes);
        size_t written = 0;
        auto result =
            decoder.decode(frames[0].data(), frames[0].size(), out.data(), out.size(), written);
        check(result == micro_opus::OPUS_PACKET_DECODER_SUCCESS, "priming decode succeeds");
        result = decoder.conceal_loss(out.data(), out.size(), FRAME_SAMPLES, written);
        check(result == micro_opus::OPUS_PACKET_DECODER_SUCCESS, "whole-buffer conceal succeeds");
        check(written == frame_bytes, "conceal fills one frame");
        const int16_t* samples16 = reinterpret_cast<const int16_t*>(out.data());
        reference.assign(samples16, samples16 + written / sizeof(int16_t));
    }

    micro_opus::OpusPacketDecoder decoder(SAMPLE_RATE, CHANNELS);
    std::vector<uint8_t> big(frame_bytes);
    size_t written = 0;
    auto result =
        decoder.decode(frames[0].data(), frames[0].size(), big.data(), big.size(), written);
    check(result == micro_opus::OPUS_PACKET_DECODER_SUCCESS, "priming decode succeeds");

    std::vector<uint8_t> out(100);
    std::vector<int16_t> pcm;
    result = decoder.conceal_loss(out.data(), out.size(), FRAME_SAMPLES, written);
    check(result == micro_opus::OPUS_PACKET_DECODER_SUCCESS, "partial conceal succeeds");
    const int16_t* samples16 = reinterpret_cast<const int16_t*>(out.data());
    pcm.insert(pcm.end(), samples16, samples16 + written / sizeof(int16_t));
    size_t guard = 0;
    while (decoder.get_pending_bytes() > 0) {
        if (++guard > MAX_ITERATIONS) {
            check(false, "conceal draining terminates");
            break;
        }
        result = decoder.decode(nullptr, 0, out.data(), out.size(), written);
        if (result != micro_opus::OPUS_PACKET_DECODER_SUCCESS || written == 0) {
            check(false, "pending conceal output makes progress");
            break;
        }
        pcm.insert(pcm.end(), samples16, samples16 + written / sizeof(int16_t));
    }
    same_pcm(reference, pcm, "partial conceal_loss");

    // A concealment frame cannot start while a packet is still being written out.
    micro_opus::OpusPacketDecoder busy(SAMPLE_RATE, CHANNELS);
    result = busy.decode(frames[0].data(), frames[0].size(), out.data(), out.size(), written);
    check(result == micro_opus::OPUS_PACKET_DECODER_SUCCESS, "partial decode succeeds");
    check(busy.get_pending_bytes() > 0, "partial decode leaves output pending");
    result = busy.conceal_loss(out.data(), out.size(), FRAME_SAMPLES, written);
    check(result == micro_opus::OPUS_PACKET_DECODER_ERROR_INPUT_INVALID,
          "conceal_loss while pending => INPUT_INVALID");
    check(written == 0, "rejected conceal_loss clears bytes_written");
}

// Below one frame, both decoders refuse rather than stall.
void test_below_one_frame() {
    std::printf("Output buffers below one frame\n");
    std::vector<std::vector<uint8_t>> frames = encode_frames(1);
    if (frames.empty()) {
        return;
    }
    std::vector<uint8_t> out(3);  // One stereo frame is 4 bytes

    micro_opus::OpusPacketDecoder decoder(SAMPLE_RATE, CHANNELS);
    size_t written = 7;
    auto result =
        decoder.decode(frames[0].data(), frames[0].size(), out.data(), out.size(), written);
    check(result == micro_opus::OPUS_PACKET_DECODER_ERROR_OUTPUT_BUFFER_TOO_SMALL,
          "OpusPacketDecoder rejects a sub-frame buffer");
    check(written == 0, "rejected decode clears bytes_written");
    check(decoder.get_pending_bytes() == 0, "rejected decode decodes nothing");

    std::vector<uint8_t> stream = build_ogg_stream(frames, FRAME_SAMPLES, 0);
    micro_opus::OggOpusDecoder ogg;
    size_t pos = 0;
    size_t consumed = 0;
    size_t samples = 0;
    micro_opus::OggOpusResult ogg_result = micro_opus::OGG_OPUS_OK;
    // Feed headers first (a sub-frame buffer is accepted until decoding begins), then check that
    // the first audio packet is refused.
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
          "OggOpusDecoder rejects a sub-frame buffer once decoding begins");

    // The rejection must clear both counters: a caller that reuses them across calls would
    // otherwise advance its input by a stale bytes_consumed.
    consumed = 777;
    samples = 777;
    ogg_result = ogg.decode(stream.data() + pos, stream.size() - pos, out.data(), out.size(),
                            consumed, samples);
    check(ogg_result == micro_opus::OGG_OPUS_OUTPUT_BUFFER_TOO_SMALL,
          "OggOpusDecoder keeps rejecting the sub-frame buffer");
    check(consumed == 0, "rejected decode clears bytes_consumed");
    check(samples == 0, "rejected decode clears samples_decoded");
}

// When the caller's buffer fills exactly where gapless end trimming starts, the rest of the last
// packet is decoded only to be dropped. That must not keep the decoder "in flight": once
// get_pending_samples() reports 0 the stream is finished, so the next call has to reach the
// end-of-stream guard rather than return another empty success.
void test_trim_ends_at_buffer_boundary() {
    std::printf("End trimming that ends exactly at a buffer boundary\n");
    constexpr uint64_t END_TRIM = 500;  // The last packet keeps 960 - 500 = 460 samples
    constexpr size_t KEPT = static_cast<size_t>(FRAME_SAMPLES) - END_TRIM;
    std::vector<std::vector<uint8_t>> frames = encode_frames(4);
    if (frames.empty()) {
        return;
    }
    std::vector<uint8_t> stream = build_ogg_stream(frames, FRAME_SAMPLES, END_TRIM);

    micro_opus::OggOpusDecoder decoder;
    std::vector<uint8_t> out(KEPT * CHANNELS * sizeof(int16_t));  // Exactly the kept samples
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
    check(total == frames.size() * static_cast<size_t>(FRAME_SAMPLES) - PRE_SKIP - END_TRIM,
          "trim-boundary decode outputs every kept sample");

    size_t consumed = 99;
    size_t samples = 99;
    auto result = decoder.decode(nullptr, 0, out.data(), out.size(), consumed, samples);
    check(result == micro_opus::OGG_OPUS_INPUT_INVALID,
          "the call after the stream drains reaches the end-of-stream guard");
    check(consumed == 0 && samples == 0, "the end-of-stream rejection outputs nothing");
}

// A corrupt packet is rejected the same way whatever the output buffer size, and leaves the
// decoder usable for the next packet.
void test_corrupt_packet() {
    std::printf("Corrupt packets at both buffer sizes\n");
    std::vector<std::vector<uint8_t>> frames = encode_frames(2);
    if (frames.empty()) {
        return;
    }
    const size_t frame_bytes = static_cast<size_t>(FRAME_SAMPLES) * CHANNELS * sizeof(int16_t);
    // TOC config 31 with frame-count code 3 and a frame count of 0 is not a valid packet.
    const std::vector<uint8_t> corrupt = {0xFB, 0x00, 0x00};

    const size_t sizes[] = {frame_bytes, 100};
    for (size_t buffer_bytes : sizes) {
        micro_opus::OpusPacketDecoder decoder(SAMPLE_RATE, CHANNELS);
        std::vector<uint8_t> out(buffer_bytes);
        size_t written = 99;
        auto result =
            decoder.decode(corrupt.data(), corrupt.size(), out.data(), out.size(), written);
        check(result == micro_opus::OPUS_PACKET_DECODER_ERROR_DECODE_FAILED,
              "corrupt packet => DECODE_FAILED");
        check(written == 0, "failed decode clears bytes_written");
        check(decoder.get_pending_bytes() == 0, "failed decode leaves nothing pending");

        // The decoder still takes the next good packet.
        result =
            decoder.decode(frames[0].data(), frames[0].size(), out.data(), out.size(), written);
        check(result == micro_opus::OPUS_PACKET_DECODER_SUCCESS,
              "decoder recovers after a corrupt packet");
        check(written > 0, "recovery decode outputs audio");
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

    test_conceal_partial();
    test_below_one_frame();
    test_trim_ends_at_buffer_boundary();
    test_corrupt_packet();

    if (g_failures > 0) {
        std::printf("\nFAILED: %d check(s)\n", g_failures);
        return 1;
    }
    std::printf("\nAll partial output checks passed\n");
    return 0;
}
