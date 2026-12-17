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
// OpusPacketDecoder keeps no copy of a packet decoded across calls (the caller passes it again), so
// such a packet allocates nothing once the decoder state and holding buffer exist.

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

// OpusPacketDecoder: a multi-frame packet decoded across calls, passed again each call, allocates
// nothing: the decoder state exists already, a one-frame buffer never uses the holding buffer, and
// the packet is never copied. The output matches a decoder with a whole-packet buffer.
bool test_split_packet_allocates_nothing() {
    constexpr int GROUP = 6;
    constexpr size_t FRAME_BYTES = static_cast<size_t>(FRAME_SIZE) * 2 * sizeof(int16_t);

    // One single-frame packet to create the decoder state, then one 6-frame (120 ms) packet
    int err = 0;
    OpusEncoder* enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &err);
    if (enc == nullptr || err != OPUS_OK) {
        std::printf("ERROR: opus_encoder_create returned %d\n", err);
        return false;
    }
    std::vector<std::vector<uint8_t>> frames;
    std::vector<int16_t> pcm(static_cast<size_t>(FRAME_SIZE) * 2);
    std::vector<uint8_t> encoded(4000);
    for (int f = 0; f < GROUP + 1; ++f) {
        for (int i = 0; i < FRAME_SIZE; ++i) {
            const double t = static_cast<double>(f * FRAME_SIZE + i) / 48000.0;
            const auto sample = static_cast<int16_t>(8000.0 * std::sin(2.0 * PI * 440.0 * t));
            pcm[static_cast<size_t>(i) * 2] = sample;
            pcm[static_cast<size_t>(i) * 2 + 1] = sample;
        }
        const int len = opus_encode(enc, pcm.data(), FRAME_SIZE, encoded.data(),
                                    static_cast<opus_int32>(encoded.size()));
        if (len <= 0) {
            opus_encoder_destroy(enc);
            std::printf("ERROR: opus_encode returned %d\n", len);
            return false;
        }
        frames.emplace_back(encoded.begin(), encoded.begin() + len);
    }
    opus_encoder_destroy(enc);

    OpusRepacketizer* rp = opus_repacketizer_create();
    for (int f = 1; f <= GROUP; ++f) {
        if (opus_repacketizer_cat(rp, frames[static_cast<size_t>(f)].data(),
                                  static_cast<opus_int32>(frames[static_cast<size_t>(f)].size())) !=
            OPUS_OK) {
            opus_repacketizer_destroy(rp);
            std::printf("ERROR: opus_repacketizer_cat failed\n");
            return false;
        }
    }
    std::vector<uint8_t> packet(8000);
    const opus_int32 packet_len =
        opus_repacketizer_out(rp, packet.data(), static_cast<opus_int32>(packet.size()));
    opus_repacketizer_destroy(rp);
    if (packet_len <= 0) {
        std::printf("ERROR: opus_repacketizer_out returned %d\n", packet_len);
        return false;
    }
    packet.resize(static_cast<size_t>(packet_len));
    const std::vector<uint8_t>& first = frames[0];

    // Reference: a decoder with a whole-packet buffer
    std::vector<uint8_t> reference(FRAME_BYTES * GROUP);
    {
        micro_opus::OpusPacketDecoder decoder(48000, 2);
        size_t written = 0;
        size_t consumed = 0;
        if (decoder.decode(first.data(), first.size(), reference.data(), reference.size(), written,
                           consumed) != micro_opus::OPUS_PACKET_DECODER_SUCCESS ||
            decoder.decode(packet.data(), packet.size(), reference.data(), reference.size(),
                           written, consumed) != micro_opus::OPUS_PACKET_DECODER_SUCCESS ||
            written != reference.size()) {
            std::printf("ERROR: reference decode of the 6-frame packet failed\n");
            return false;
        }
    }

    // Decode the packet through `buffer`, passing it again until it is consumed and its output
    // is done; returns false on an error
    auto decode_split = [&packet](micro_opus::OpusPacketDecoder& dec, std::vector<uint8_t>& buffer,
                                  std::vector<uint8_t>& got) {
        size_t consumed = 0;
        for (int guard = 0; guard < 64; ++guard) {
            size_t written = 0;
            size_t now_consumed = 0;
            const bool need = consumed == 0;
            if (dec.decode(need ? packet.data() : nullptr, need ? packet.size() : 0, buffer.data(),
                           buffer.size(), written,
                           now_consumed) != micro_opus::OPUS_PACKET_DECODER_SUCCESS) {
                return false;
            }
            consumed += now_consumed;
            got.insert(got.end(), buffer.begin(),
                       buffer.begin() + static_cast<std::ptrdiff_t>(written));
            if (consumed > 0 && dec.get_pending_bytes() == 0) {
                return consumed == packet.size();
            }
        }
        return false;
    };

    micro_opus::OpusPacketDecoder decoder(48000, 2);
    std::vector<uint8_t> out(FRAME_BYTES);
    size_t written = 0;
    size_t consumed = 0;
    if (decoder.decode(first.data(), first.size(), out.data(), out.size(), written, consumed) !=
        micro_opus::OPUS_PACKET_DECODER_SUCCESS) {
        std::printf("ERROR: first packet decode failed\n");
        return false;
    }

    // Any allocation now fails the decode
    micro_opus::test_hooks::fail_decoder_allocations = 1;
    std::vector<uint8_t> got;
    bool ok = decode_split(decoder, out, got);
    // Still armed: nothing allocated (an allocation would have used up the armed failure;
    // cppcheck can't see that)
    // cppcheck-suppress knownConditionTrueFalse
    ok &= micro_opus::test_hooks::fail_decoder_allocations == 1;
    micro_opus::test_hooks::fail_decoder_allocations = 0;
    ok &= got == reference;
    std::printf("OpusPacketDecoder packet decoded one frame per call: %s\n",
                ok ? "no allocation, matches" : "FAILED");

    // With the holding buffer already grown by the single-frame packet (decoded through a
    // half-frame buffer), decoding the packet into 5.5 frames, the last one through the holding
    // buffer, allocates nothing either.
    bool no_alloc = true;
    {
        micro_opus::OpusPacketDecoder warm(48000, 2);
        std::vector<uint8_t> half(FRAME_BYTES / 2);
        no_alloc &= warm.decode(first.data(), first.size(), half.data(), half.size(), written,
                                consumed) == micro_opus::OPUS_PACKET_DECODER_SUCCESS;
        for (int guard = 0; no_alloc && warm.get_pending_bytes() > 0 && guard < 10; ++guard) {
            no_alloc &= warm.decode(nullptr, 0, half.data(), half.size(), written, consumed) ==
                        micro_opus::OPUS_PACKET_DECODER_SUCCESS;
        }

        std::vector<uint8_t> most(FRAME_BYTES * 11 / 2);
        micro_opus::test_hooks::fail_decoder_allocations = 1;
        std::vector<uint8_t> decoded;
        no_alloc &= decode_split(warm, most, decoded);
        // Still armed: nothing allocated (an allocation would have used up the armed failure)
        // cppcheck-suppress knownConditionTrueFalse
        no_alloc &= micro_opus::test_hooks::fail_decoder_allocations == 1;
        micro_opus::test_hooks::fail_decoder_allocations = 0;
        no_alloc &= decoded == reference;
    }
    std::printf("OpusPacketDecoder packet through 5.5 frames and the holding buffer: %s\n",
                no_alloc ? "no allocation, matches" : "FAILED");
    // A holding buffer that can't be allocated partway through the packet drops it: the error
    // consumes the packet, leaves nothing pending, and the next packet decodes
    bool drops = true;
    {
        micro_opus::OpusPacketDecoder cold(48000, 2);
        std::vector<uint8_t> whole(FRAME_BYTES);
        drops &= cold.decode(first.data(), first.size(), whole.data(), whole.size(), written,
                             consumed) == micro_opus::OPUS_PACKET_DECODER_SUCCESS;
        std::vector<uint8_t> frame_and_half(FRAME_BYTES * 3 / 2);
        micro_opus::test_hooks::fail_decoder_allocations = 1;
        const auto failed = cold.decode(packet.data(), packet.size(), frame_and_half.data(),
                                        frame_and_half.size(), written, consumed);
        micro_opus::test_hooks::fail_decoder_allocations = 0;
        drops &= failed == micro_opus::OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED;
        drops &= written == 0 && consumed == packet.size() && cold.get_pending_bytes() == 0;
        drops &= cold.decode(first.data(), first.size(), whole.data(), whole.size(), written,
                             consumed) == micro_opus::OPUS_PACKET_DECODER_SUCCESS &&
                 consumed == first.size();
    }
    std::printf("OpusPacketDecoder holding buffer failing mid-packet: %s\n",
                drops ? "packet consumed, next one decodes" : "FAILED");

    // The same through OggOpusDecoder, on a call resuming a packet left in the input: the error
    // consumes the packet's bytes, so the stream doesn't wedge and the next packets decode
    bool ogg_drops = true;
    {
        std::vector<uint8_t> stream;
        auto append = [&stream](const std::vector<uint8_t>& page) {
            stream.insert(stream.end(), page.begin(), page.end());
        };
        constexpr int OGG_PACKETS = 3;
        append(make_ogg_page(OGG_FLAG_BOS, 0, SERIAL_NUMBER, 0, make_opus_head_family0(2, 0)));
        append(make_ogg_page(0x00, 0, SERIAL_NUMBER, 1, make_opus_tags()));
        for (int p = 0; p < OGG_PACKETS; ++p) {
            const bool last = p + 1 == OGG_PACKETS;
            append(make_ogg_page(last ? OGG_FLAG_EOS : 0x00,
                                 static_cast<uint64_t>(p + 1) * GROUP * FRAME_SIZE, SERIAL_NUMBER,
                                 static_cast<uint32_t>(p + 2), packet));
        }

        micro_opus::OggOpusDecoder ogg;
        std::vector<uint8_t> one(FRAME_BYTES);
        std::vector<uint8_t> frame_and_half(FRAME_BYTES * 3 / 2);
        size_t pos = 0;
        size_t samples = 0;
        // One frame per call (no holding buffer) until the first packet is in flight
        for (int guard = 0; ogg.get_pending_samples() == 0 && guard < 20; ++guard) {
            ogg_drops &= ogg.decode(stream.data() + pos, stream.size() - pos, one.data(),
                                    one.size(), consumed, samples) == micro_opus::OGG_OPUS_OK;
            pos += consumed;
        }
        ogg_drops &= ogg.get_pending_samples() > 0;
        // Resume with room for a frame and a half: the half needs the holding buffer
        micro_opus::test_hooks::fail_decoder_allocations = 1;
        const auto failed =
            ogg.decode(stream.data() + pos, stream.size() - pos, frame_and_half.data(),
                       frame_and_half.size(), consumed, samples);
        micro_opus::test_hooks::fail_decoder_allocations = 0;
        ogg_drops &= failed == micro_opus::OGG_OPUS_ALLOCATION_FAILED;
        ogg_drops &= consumed == packet.size() && ogg.get_pending_samples() == 0;
        pos += consumed;
        // The other packets decode in full
        size_t after = 0;
        for (int guard = 0; (pos < stream.size() || ogg.get_pending_samples() > 0) && guard < 100;
             ++guard) {
            const size_t left = stream.size() - pos;
            if (ogg.decode(left > 0 ? stream.data() + pos : nullptr, left, one.data(), one.size(),
                           consumed, samples) != micro_opus::OGG_OPUS_OK) {
                ogg_drops = false;
                break;
            }
            pos += consumed;
            after += samples;
        }
        ogg_drops &= pos == stream.size() &&
                     after == static_cast<size_t>(OGG_PACKETS - 1) * GROUP * FRAME_SIZE;
    }
    std::printf("OggOpusDecoder holding buffer failing on a resumed packet: %s\n",
                ogg_drops ? "packet consumed, the rest decodes" : "FAILED");
    return ok && no_alloc && drops && ogg_drops;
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
    pass &= test_split_packet_allocates_nothing();

    if (!pass) {
        std::printf("\nFAIL\n");
        return 1;
    }
    std::printf("\nPASS: allocation failures are retried with no lost audio\n");
    return 0;
}
