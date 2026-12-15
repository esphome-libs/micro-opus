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
// OpusPacketDecoder's packet copy (a multi-frame packet whose later frames outlive the call) and
// holding buffer (a frame the space left can't take) are checked the same way: a failure writes
// nothing, and the retry decodes as a decoder that never failed would. A packet whose frames all
// start in the first call must allocate nothing.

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

// OpusPacketDecoder allocations on the partial-output path: the packet copy (a multi-frame packet
// whose later frames outlive the call) and the holding buffer (a frame the space left can't take).
// Each is made before any output, so a failure writes nothing and the call can be retried; the
// retried PCM matches a decoder that never failed. Every decoder first decodes a single-frame
// packet, so the libopus state already exists and only these buffers can allocate.
constexpr int GROUP = 6;
constexpr size_t FRAME_BYTES = static_cast<size_t>(FRAME_SIZE) * 2 * sizeof(int16_t);

struct PacketFixture {
    std::vector<uint8_t> first;      // Single-frame (20 ms) packet
    std::vector<uint8_t> packet;     // GROUP-frame (120 ms) packet that follows it
    std::vector<uint8_t> reference;  // PCM of packet from a decoder with a whole-packet buffer
};

bool make_packet_fixture(PacketFixture& fixture) {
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
        const std::vector<uint8_t>& frame = frames[static_cast<size_t>(f)];
        if (opus_repacketizer_cat(rp, frame.data(), static_cast<opus_int32>(frame.size())) !=
            OPUS_OK) {
            opus_repacketizer_destroy(rp);
            std::printf("ERROR: opus_repacketizer_cat failed\n");
            return false;
        }
    }
    fixture.packet.resize(8000);
    const opus_int32 packet_len = opus_repacketizer_out(
        rp, fixture.packet.data(), static_cast<opus_int32>(fixture.packet.size()));
    opus_repacketizer_destroy(rp);
    if (packet_len <= 0) {
        std::printf("ERROR: opus_repacketizer_out returned %d\n", packet_len);
        return false;
    }
    fixture.packet.resize(static_cast<size_t>(packet_len));
    fixture.first = frames[0];

    fixture.reference.assign(FRAME_BYTES * GROUP, 0);
    micro_opus::OpusPacketDecoder decoder(48000, 2);
    size_t written = 0;
    if (decoder.decode(fixture.first.data(), fixture.first.size(), fixture.reference.data(),
                       fixture.reference.size(),
                       written) != micro_opus::OPUS_PACKET_DECODER_SUCCESS ||
        decoder.decode(fixture.packet.data(), fixture.packet.size(), fixture.reference.data(),
                       fixture.reference.size(),
                       written) != micro_opus::OPUS_PACKET_DECODER_SUCCESS ||
        written != fixture.reference.size()) {
        std::printf("ERROR: reference decode of the %d-frame packet failed\n", GROUP);
        return false;
    }
    return true;
}

// Decode the single-frame packet with a buffer of first_buffer bytes, draining it
bool decode_first(micro_opus::OpusPacketDecoder& decoder, const PacketFixture& fixture,
                  size_t first_buffer) {
    std::vector<uint8_t> out(first_buffer);
    size_t written = 0;
    if (decoder.decode(fixture.first.data(), fixture.first.size(), out.data(), out.size(),
                       written) != micro_opus::OPUS_PACKET_DECODER_SUCCESS) {
        return false;
    }
    for (int guard = 0; decoder.get_pending_bytes() > 0; ++guard) {
        if (guard > 100 || decoder.decode(nullptr, 0, out.data(), out.size(), written) !=
                               micro_opus::OPUS_PACKET_DECODER_SUCCESS) {
            return false;
        }
    }
    return true;
}

// Drain the packet in flight with a buffer of buffer_bytes, appending to got
bool drain(micro_opus::OpusPacketDecoder& decoder, size_t buffer_bytes, std::vector<uint8_t>& got) {
    std::vector<uint8_t> out(buffer_bytes);
    size_t written = 0;
    for (int guard = 0; decoder.get_pending_bytes() > 0; ++guard) {
        if (guard > 1000 || decoder.decode(nullptr, 0, out.data(), out.size(), written) !=
                                micro_opus::OPUS_PACKET_DECODER_SUCCESS) {
            return false;
        }
        got.insert(got.end(), out.begin(), out.begin() + static_cast<std::ptrdiff_t>(written));
    }
    return true;
}

// A failed allocation on a packet's first call: nothing written or pending, the injection used,
// and passing the packet again decodes it like a decoder that never failed
bool expect_first_call_failure(const char* label, const PacketFixture& fixture, size_t first_buffer,
                               size_t buffer_bytes) {
    micro_opus::OpusPacketDecoder decoder(48000, 2);
    bool ok = decode_first(decoder, fixture, first_buffer);

    std::vector<uint8_t> out(buffer_bytes);
    size_t written = 123;
    micro_opus::test_hooks::fail_decoder_allocations = 1;
    const auto failed = decoder.decode(fixture.packet.data(), fixture.packet.size(), out.data(),
                                       out.size(), written);
    const int injections_left = micro_opus::test_hooks::fail_decoder_allocations;
    micro_opus::test_hooks::fail_decoder_allocations = 0;
    ok &= failed == micro_opus::OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED;
    ok &= written == 0;
    ok &= decoder.get_pending_bytes() == 0;
    ok &= injections_left == 0;

    std::vector<uint8_t> got;
    ok &= decoder.decode(fixture.packet.data(), fixture.packet.size(), out.data(), out.size(),
                         written) == micro_opus::OPUS_PACKET_DECODER_SUCCESS;
    got.insert(got.end(), out.begin(), out.begin() + static_cast<std::ptrdiff_t>(written));
    ok &= drain(decoder, buffer_bytes, got);
    ok &= got == fixture.reference;

    std::printf("OpusPacketDecoder %s: %s\n", label, ok ? "nothing lost, retry matches" : "FAILED");
    return ok;
}

// What decode_ogg() saw besides the audio
struct OggRun {
    int allocation_failures = 0;
    int rejected = 0;  // OGG_OPUS_INPUT_INVALID results (a rejected packet), when allowed
    int stalls = 0;    // OGG_OPUS_OK calls that consumed nothing and output nothing, input left
};

// Decode an Ogg stream with an output buffer of buffer_bytes, passing everything not yet consumed
// on each call and draining after the input ends. An allocation failure is retried, and with
// allow_rejected so is OGG_OPUS_INPUT_INVALID. Returns false on any other error.
bool decode_ogg(micro_opus::OggOpusDecoder& decoder, const std::vector<uint8_t>& stream,
                size_t buffer_bytes, std::vector<int16_t>& pcm, OggRun& run,
                bool allow_rejected = false) {
    std::vector<uint8_t> out(buffer_bytes);
    size_t pos = 0;
    for (int guard = 0; guard < 100000; ++guard) {
        if (pos >= stream.size() && decoder.get_pending_samples() == 0) {
            return true;
        }
        const size_t len = stream.size() - pos;
        size_t consumed = 0;
        size_t samples = 0;
        // At the end of the input this points one past the stream with len 0, which decode()
        // accepts
        const micro_opus::OggOpusResult result =
            decoder.decode(stream.data() + pos, len, out.data(), out.size(), consumed, samples);
        pos += consumed;
        if (result == micro_opus::OGG_OPUS_ALLOCATION_FAILED) {
            ++run.allocation_failures;
            continue;
        }
        if (allow_rejected && result == micro_opus::OGG_OPUS_INPUT_INVALID) {
            ++run.rejected;
            continue;
        }
        if (result != micro_opus::OGG_OPUS_OK) {
            std::printf("  ERROR: decode() returned %d at byte %zu\n", result, pos);
            return false;
        }
        if (consumed == 0 && samples == 0 && len > 0) {
            ++run.stalls;
        }
        const auto* first = reinterpret_cast<const int16_t*>(out.data());
        pcm.insert(pcm.end(), first, first + samples * 2);
    }
    return false;
}

// A stereo Ogg stream of the fixture's GROUP-frame packet, one per page, with these granule
// positions (the last page EOS)
std::vector<uint8_t> make_ogg_of_packet(const PacketFixture& fixture, uint16_t pre_skip,
                                        const std::vector<uint64_t>& granules) {
    std::vector<uint8_t> stream;
    auto append = [&stream](const std::vector<uint8_t>& page) {
        stream.insert(stream.end(), page.begin(), page.end());
    };
    append(make_ogg_page(OGG_FLAG_BOS, 0, SERIAL_NUMBER, 0, make_opus_head_family0(2, pre_skip)));
    append(make_ogg_page(0x00, 0, SERIAL_NUMBER, 1, make_opus_tags()));
    for (size_t p = 0; p < granules.size(); ++p) {
        const bool last = (p + 1 == granules.size());
        append(make_ogg_page(last ? OGG_FLAG_EOS : 0x00, granules[p], SERIAL_NUMBER,
                             static_cast<uint32_t>(p + 2), fixture.packet));
    }
    return stream;
}

// Decode stream with a one-Opus-frame buffer, letting `skip` decoder allocations through and
// failing the next one, and compare with a whole-packet decode that injects nothing
bool expect_ogg_matches(const char* label, const std::vector<uint8_t>& stream, int skip,
                        bool allow_rejected, int expected_rejected, int fails = 1,
                        int expected_allocation_failures = 0) {
    std::vector<int16_t> reference;
    {
        OggRun run;
        micro_opus::OggOpusDecoder decoder;
        if (!decode_ogg(decoder, stream, FRAME_BYTES * GROUP, reference, run, allow_rejected) ||
            run.allocation_failures != 0 || run.rejected != expected_rejected ||
            reference.empty()) {
            std::printf("ERROR: %s: Ogg reference decode failed\n", label);
            return false;
        }
    }

    micro_opus::OggOpusDecoder decoder;
    std::vector<int16_t> pcm;
    OggRun run;
    micro_opus::test_hooks::skip_decoder_allocations = skip;
    micro_opus::test_hooks::fail_decoder_allocations = fails;
    bool ok = decode_ogg(decoder, stream, FRAME_BYTES, pcm, run, allow_rejected);
    ok &= micro_opus::test_hooks::fail_decoder_allocations == 0;
    ok &= micro_opus::test_hooks::skip_decoder_allocations == 0;
    micro_opus::test_hooks::fail_decoder_allocations = 0;
    micro_opus::test_hooks::skip_decoder_allocations = 0;
    ok &= run.rejected == expected_rejected;
    ok &= run.allocation_failures == expected_allocation_failures;
    ok &= run.stalls == 0;
    ok &= pcm == reference;

    // The stream is done: nothing is left in flight, so a call after the EOS page reaches the
    // end-of-stream check and is rejected
    std::vector<uint8_t> out(FRAME_BYTES);
    size_t consumed = 0;
    size_t samples = 0;
    ok &= decoder.decode(nullptr, 0, out.data(), out.size(), consumed, samples) ==
          micro_opus::OGG_OPUS_INPUT_INVALID;
    ok &= samples == 0;

    std::printf("OggOpusDecoder %s: %s\n", label, ok ? "audio matches, no stalls" : "FAILED");
    return ok;
}

// OggOpusDecoder over the packet decoder: a holding-buffer allocation that fails on a later pull
// of a packet keeps the packet in flight, and the next call carries on, so the decoded audio
// matches a decoder that never failed. Without that, the next Ogg packet would be read while the
// packet decoder still held the old one. A packet left in flight with nothing to output (the rest
// of a rejected packet or a trimmed tail) is dropped by the next call, which then goes on to the
// input instead of returning with nothing done.
bool test_ogg_hold_failure(const PacketFixture& fixture) {
    const uint64_t packet = static_cast<uint64_t>(FRAME_SIZE) * GROUP;
    bool pass = true;

    // The first audio packet allocates the libopus state, then the packet copy (a one-frame
    // buffer leaves five frames for later), then the holding buffer: pre-skip keeps only part of
    // the first frame, so the next pull has less than a frame of room. Fail that third one.
    pass &= expect_ogg_matches(
        "holding-buffer allocation failure on a later pull",
        make_ogg_of_packet(fixture, PRE_SKIP, {packet, 2 * packet, 3 * packet}), 2, false, 0);

    // A packet whose granule position goes backwards is rejected after its first frame, and the
    // rest is dropped through a small scratch buffer, which needs the holding buffer (no
    // pre-skip, so nothing allocated it before). Failing it leaves the rest in flight; the next
    // call drops it and goes on to the next packet in the same call.
    pass &=
        expect_ogg_matches("holding-buffer failure dropping a rejected packet",
                           make_ogg_of_packet(fixture, 0, {packet, 100, 2 * packet}), 2, true, 1);

    // A rejected packet that is also the stream's last: a failed drop resets the packet decoder,
    // as nothing follows, so the stream ends cleanly
    pass &= expect_ogg_matches("holding-buffer failure dropping a rejected last packet",
                               make_ogg_of_packet(fixture, 0, {packet, 100}), 2, true, 1);

    // As above (the rejected packet mid-stream), but dropping the rest fails again on the next call
    // (emit_audio()'s discard of a rejected packet, which is mid-stream, so it can't reset): that
    // call reports the failure with nothing written and keeps the rest in flight, and the call
    // after it carries on.
    pass &= expect_ogg_matches("holding-buffer failure dropping a rejected packet, twice",
                               make_ogg_of_packet(fixture, 0, {packet, 100, 2 * packet}), 2, true,
                               1, 2, 1);

    // End trimming hides the last two frames of the last packet. Dropping them needs the holding
    // buffer; failing it returns the visible samples and resets the packet decoder, since nothing
    // follows the tail, so the stream ends cleanly.
    pass &= expect_ogg_matches("holding-buffer failure dropping a trimmed tail",
                               make_ogg_of_packet(fixture, 0, {packet, 2 * packet - 2000}), 2,
                               false, 0);

    // An EOS granule position equal to the previous page's trims the whole last packet: the
    // window is empty from the start, and dropping the packet ends the stream cleanly too.
    pass &= expect_ogg_matches("holding-buffer failure dropping a fully trimmed last packet",
                               make_ogg_of_packet(fixture, 0, {packet, packet}), 2, false, 0);

    // A trim of exactly two frames: the window ends on a frame boundary, where the one-frame
    // buffer is full, so the tail is dropped as the call ends with nothing more to pull.
    pass &= expect_ogg_matches("holding-buffer failure dropping a frame-aligned trimmed tail",
                               make_ogg_of_packet(fixture, 0, {packet, 2 * packet - 1920}), 2,
                               false, 0);
    return pass;
}

bool test_packet_decoder_allocations() {
    PacketFixture fixture;
    if (!make_packet_fixture(fixture)) {
        return false;
    }
    const size_t whole = FRAME_BYTES * GROUP;
    bool pass = true;

    // Packet copy: a one-frame buffer leaves five frames for later calls
    pass &=
        expect_first_call_failure("packet-copy allocation failure", fixture, whole, FRAME_BYTES);

    // Holding buffer on the first call: with 5.5 frames, five frames go straight to the output
    // and the sixth into hold_, which does not exist yet; the packet needs no copy
    pass &= expect_first_call_failure("holding-buffer allocation failure", fixture, whole,
                                      FRAME_BYTES * 11 / 2);

    {
        // Every frame starts in the first call, so the packet is not copied: with hold_ already
        // grown by the single-frame packet, the call allocates nothing
        micro_opus::OpusPacketDecoder decoder(48000, 2);
        bool ok = decode_first(decoder, fixture, FRAME_BYTES / 2);
        std::vector<uint8_t> out(FRAME_BYTES * 11 / 2);
        size_t written = 0;
        micro_opus::test_hooks::fail_decoder_allocations = 1;
        ok &= decoder.decode(fixture.packet.data(), fixture.packet.size(), out.data(), out.size(),
                             written) == micro_opus::OPUS_PACKET_DECODER_SUCCESS;
        std::vector<uint8_t> got(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(written));
        ok &= drain(decoder, out.size(), got);
        ok &= micro_opus::test_hooks::fail_decoder_allocations == 1;
        micro_opus::test_hooks::fail_decoder_allocations = 0;
        ok &= got == fixture.reference;
        std::printf("OpusPacketDecoder packet whose frames all start in the first call: %s\n",
                    ok ? "no allocation" : "FAILED");
        pass &= ok;
    }

    {
        // Holding buffer on a later call: the first call takes one whole frame (copying the
        // packet, no hold_), then a half-frame drain needs hold_. The failed drain call writes
        // nothing and keeps the output pending; the next drain call carries on
        micro_opus::OpusPacketDecoder decoder(48000, 2);
        bool ok = decode_first(decoder, fixture, whole);
        std::vector<uint8_t> out(FRAME_BYTES);
        size_t written = 0;
        ok &= decoder.decode(fixture.packet.data(), fixture.packet.size(), out.data(), out.size(),
                             written) == micro_opus::OPUS_PACKET_DECODER_SUCCESS;
        std::vector<uint8_t> got(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(written));
        const size_t pending = decoder.get_pending_bytes();

        std::vector<uint8_t> half(FRAME_BYTES / 2);
        written = 123;
        micro_opus::test_hooks::fail_decoder_allocations = 1;
        ok &= decoder.decode(nullptr, 0, half.data(), half.size(), written) ==
              micro_opus::OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED;
        ok &= micro_opus::test_hooks::fail_decoder_allocations == 0;
        micro_opus::test_hooks::fail_decoder_allocations = 0;
        ok &= written == 0;
        ok &= pending > 0 && decoder.get_pending_bytes() == pending;
        ok &= drain(decoder, half.size(), got);
        ok &= got == fixture.reference;
        std::printf("OpusPacketDecoder holding-buffer allocation failure on a later call: %s\n",
                    ok ? "output kept pending, drain matches" : "FAILED");
        pass &= ok;
    }
    {
        // conceal_loss() of 50 ms works in units of 20, 20 and 10 ms. A buffer of 2.25 units takes
        // the two full units, then needs the holding buffer for the short last one: failing it
        // writes nothing and leaves nothing pending, and concealing the span again matches a
        // decoder that never failed
        constexpr size_t SPAN = static_cast<size_t>(FRAME_SIZE) * 5 / 2;
        constexpr size_t SPAN_BYTES = SPAN * 2 * sizeof(int16_t);
        std::vector<uint8_t> reference(SPAN_BYTES);
        bool ok = true;
        {
            micro_opus::OpusPacketDecoder decoder(48000, 2);
            size_t written = 0;
            ok &= decode_first(decoder, fixture, whole);
            ok &= decoder.conceal_loss(reference.data(), reference.size(), SPAN, written) ==
                  micro_opus::OPUS_PACKET_DECODER_SUCCESS;
            ok &= written == SPAN_BYTES;
        }

        micro_opus::OpusPacketDecoder decoder(48000, 2);
        ok &= decode_first(decoder, fixture, whole);
        std::vector<uint8_t> out(FRAME_BYTES * 9 / 4);
        size_t written = 123;
        micro_opus::test_hooks::fail_decoder_allocations = 1;
        ok &= decoder.conceal_loss(out.data(), out.size(), SPAN, written) ==
              micro_opus::OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED;
        ok &= micro_opus::test_hooks::fail_decoder_allocations == 0;
        micro_opus::test_hooks::fail_decoder_allocations = 0;
        ok &= written == 0;
        ok &= decoder.get_pending_bytes() == 0;

        ok &= decoder.conceal_loss(out.data(), out.size(), SPAN, written) ==
              micro_opus::OPUS_PACKET_DECODER_SUCCESS;
        std::vector<uint8_t> got(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(written));
        ok &= drain(decoder, out.size(), got);
        ok &= got == reference;
        std::printf(
            "OpusPacketDecoder holding-buffer failure on a short last concealment unit: %s\n",
            ok ? "nothing lost, retry matches" : "FAILED");
        pass &= ok;
    }

    pass &= test_ogg_hold_failure(fixture);
    return pass;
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
    pass &= test_packet_decoder_allocations();

    if (!pass) {
        std::printf("\nFAIL\n");
        return 1;
    }
    std::printf("\nPASS: allocation failures are retried with no lost audio\n");
    return 0;
}
