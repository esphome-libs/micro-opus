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

// Decoder reuse across reset(): both decoders keep their memory through reset() and set it up
// again in place for the next stream, so one decoder reused across streams must decode each of
// them exactly as a new decoder would. Covers OpusPacketDecoder's reset() and reset(sample_rate,
// channels) (including a mid-packet reset and failed formats), and OggOpusDecoder across mono,
// stereo and multistream streams in every order, with the channel count from the file and fixed
// by the caller. Build with -DENABLE_SANITIZERS=ON to catch a stream outgrowing kept memory.

#include "micro_opus/ogg_opus_decoder.h"
#include "micro_opus/opus_packet_decoder.h"
#include "ogg_mux.h"
#include "opus.h"
#include "opus_multistream.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <utility>
#include <vector>

namespace {

using micro_opus::OggOpusDecoder;
using micro_opus::OpusPacketDecoder;
using Packets = std::vector<std::vector<uint8_t>>;
using Pcm = std::vector<int16_t>;

constexpr uint32_t RATE = 48000;
constexpr int FRAME_SAMPLES = 960;  // 20 ms at 48 kHz, per channel
constexpr int NUM_PACKETS = 12;
constexpr size_t MAX_PACKET_BYTES = 4000;
constexpr uint32_t SERIAL = 4242;
constexpr size_t MAX_CHANNELS = 6;
// Holds any packet of these streams in one call (40 ms packets of 20 ms frames, at most 6
// channels)
constexpr size_t WHOLE_BUFFER_SAMPLES = static_cast<size_t>(FRAME_SAMPLES) * 2 * MAX_CHANNELS;
// 20 ms of stereo, the smallest buffer that always works for stereo: a 40 ms packet takes two
// calls. Mono takes FRAME_SAMPLES; OUTPUT_TWENTY_MS asks decode_ogg() for 20 ms of the stream's
// own channels.
constexpr size_t TWENTY_MS_SAMPLES = static_cast<size_t>(FRAME_SAMPLES) * 2;
constexpr size_t OUTPUT_TWENTY_MS = 0;

int g_failures = 0;

void check(bool condition, const char* message) {
    if (!condition) {
        std::printf("  FAIL: %s\n", message);
        ++g_failures;
    }
}

// A different tone per channel, so a channel mix-up changes the output
Pcm make_frame(int channels, int frame_index) {
    Pcm pcm(static_cast<size_t>(FRAME_SAMPLES) * static_cast<size_t>(channels));
    for (int i = 0; i < FRAME_SAMPLES; ++i) {
        const double t = static_cast<double>(frame_index * FRAME_SAMPLES + i) / RATE;
        for (int c = 0; c < channels; ++c) {
            const double freq = 220.0 * (c + 1);
            const size_t index =
                static_cast<size_t>(i) * static_cast<size_t>(channels) + static_cast<size_t>(c);
            pcm[index] = static_cast<int16_t>(
                std::lround(std::sin(2.0 * 3.14159265358979323846 * freq * t) * 9000.0));
        }
    }
    return pcm;
}

// Encode with libopus: a plain encoder for 1-2 channels, a multistream encoder otherwise.
// Returns no packets on failure.
Packets encode(int channels, int streams, int coupled, const std::vector<uint8_t>& mapping) {
    int error = 0;
    OpusMSEncoder* enc = opus_multistream_encoder_create(
        RATE, channels, streams, coupled, mapping.data(), OPUS_APPLICATION_AUDIO, &error);
    if (enc == nullptr || error != OPUS_OK) {
        return {};
    }
    Packets packets;
    for (int f = 0; f < NUM_PACKETS; ++f) {
        const Pcm pcm = make_frame(channels, f);
        std::vector<uint8_t> packet(MAX_PACKET_BYTES);
        const int bytes = opus_multistream_encode(enc, pcm.data(), FRAME_SAMPLES, packet.data(),
                                                  static_cast<opus_int32>(packet.size()));
        if (bytes < 0) {
            opus_multistream_encoder_destroy(enc);
            return {};
        }
        packet.resize(static_cast<size_t>(bytes));
        packets.push_back(std::move(packet));
    }
    opus_multistream_encoder_destroy(enc);
    return packets;
}

// Join consecutive pairs of 20 ms packets into 40 ms packets, so a 20 ms buffer leaves a packet in
// flight. Returns no packets on failure.
Packets pair_up(const Packets& packets) {
    Packets pairs;
    OpusRepacketizer* rp = opus_repacketizer_create();
    for (size_t i = 0; rp != nullptr && i + 1 < packets.size(); i += 2) {
        opus_repacketizer_init(rp);
        std::vector<uint8_t> joined(2 * MAX_PACKET_BYTES);
        opus_int32 len = -1;
        if (opus_repacketizer_cat(rp, packets[i].data(),
                                  static_cast<opus_int32>(packets[i].size())) == OPUS_OK &&
            opus_repacketizer_cat(rp, packets[i + 1].data(),
                                  static_cast<opus_int32>(packets[i + 1].size())) == OPUS_OK) {
            len = opus_repacketizer_out(rp, joined.data(), static_cast<opus_int32>(joined.size()));
        }
        if (len <= 0) {
            pairs.clear();
            break;
        }
        joined.resize(static_cast<size_t>(len));
        pairs.push_back(std::move(joined));
    }
    opus_repacketizer_destroy(rp);
    return pairs;
}

// ============================================================================
// OpusPacketDecoder
// ============================================================================

// Decode every packet; output_bytes below one packet exercises partial output
bool decode_packets(OpusPacketDecoder& dec, const Packets& packets, size_t output_bytes, Pcm& out) {
    out.clear();
    Pcm buffer(output_bytes / sizeof(int16_t));
    for (const auto& packet : packets) {
        // The same packet each call until it is consumed
        do {
            size_t written = 0;
            size_t consumed = 0;
            if (dec.decode(packet.data(), packet.size(), reinterpret_cast<uint8_t*>(buffer.data()),
                           output_bytes, written,
                           consumed) != micro_opus::OPUS_PACKET_DECODER_SUCCESS) {
                return false;
            }
            out.insert(out.end(), buffer.begin(),
                       buffer.begin() + static_cast<std::ptrdiff_t>(written / sizeof(int16_t)));
        } while (dec.get_pending_bytes() > 0);
    }
    return true;
}

Pcm fresh_packet_decode(uint32_t rate, uint8_t channels, int16_t gain, const Packets& packets) {
    OpusPacketDecoder dec(rate, channels);
    dec.set_output_gain(gain);
    Pcm out;
    if (!decode_packets(dec, packets, WHOLE_BUFFER_SAMPLES * sizeof(int16_t), out)) {
        out.clear();
    }
    return out;
}

// stereo40 and mono40 are stereo and mono joined into 40 ms packets: the same audio, but a 20 ms
// buffer leaves each packet in flight after its first call
void test_packet_decoder(const Packets& stereo, const Packets& mono, const Packets& stereo40,
                         const Packets& mono40) {
    std::printf("OpusPacketDecoder reuse across reset()\n");
    constexpr size_t WHOLE = WHOLE_BUFFER_SAMPLES * sizeof(int16_t);
    constexpr size_t SMALL = TWENTY_MS_SAMPLES * sizeof(int16_t);  // 20 ms of stereo
    constexpr size_t SMALL_MONO = SMALL / 2;                       // 20 ms of mono
    constexpr int16_t GAIN = 3 * 256;                              // +3 dB in Q7.8

    const Pcm ref_stereo = fresh_packet_decode(RATE, 2, 0, stereo);
    const Pcm ref_mono = fresh_packet_decode(RATE, 1, 0, mono);
    const Pcm ref_stereo_16k = fresh_packet_decode(16000, 2, 0, stereo);
    const Pcm ref_stereo_gain = fresh_packet_decode(RATE, 2, GAIN, stereo);
    check(!ref_stereo.empty() && !ref_mono.empty() && !ref_stereo_16k.empty() &&
              !ref_stereo_gain.empty(),
          "fresh reference decodes");
    check(ref_stereo != ref_stereo_gain, "output gain changes the reference");

    OpusPacketDecoder dec(RATE, 2);
    Pcm out;
    check(decode_packets(dec, stereo, WHOLE, out) && out == ref_stereo, "first stereo stream");

    dec.reset();
    check(decode_packets(dec, stereo40, SMALL, out) && out == ref_stereo,
          "stereo after reset(), 20 ms buffer");

    dec.reset(RATE, 1);
    check(dec.get_pcm_format().num_channels() == 1, "reset(rate, 1) reports mono at once");
    check(decode_packets(dec, mono, WHOLE, out) && out == ref_mono, "mono after reset(rate, 1)");

    dec.reset(16000, 2);
    check(dec.get_pcm_format().sample_rate() == 16000, "reset(16000, 2) reports the rate at once");
    check(decode_packets(dec, stereo, WHOLE, out) && out == ref_stereo_16k,
          "stereo at 16 kHz after reset(16000, 2)");

    // Mid-packet reset: leave a packet in flight, then switch format; nothing stale may come out
    dec.reset(RATE, 2);
    Pcm small(SMALL / sizeof(int16_t));
    size_t written = 0;
    size_t consumed = 0;
    check(
        dec.decode(stereo40[0].data(), stereo40[0].size(), reinterpret_cast<uint8_t*>(small.data()),
                   SMALL, written, consumed) == micro_opus::OPUS_PACKET_DECODER_SUCCESS &&
            dec.get_pending_bytes() > 0,
        "a packet left in flight before a mid-packet reset");
    dec.reset(RATE, 1);
    check(dec.get_pending_bytes() == 0, "reset(rate, channels) drops the packet in flight");
    check(dec.decode(mono40[0].data(), mono40[0].size(), reinterpret_cast<uint8_t*>(small.data()),
                     SMALL_MONO, written, consumed) == micro_opus::OPUS_PACKET_DECODER_SUCCESS &&
              consumed == 0 && dec.get_pending_bytes() > 0,
          "a 40 ms mono packet through 20 ms of mono is left in flight");
    dec.reset(RATE, 1);
    check(decode_packets(dec, mono40, SMALL_MONO, out) && out == ref_mono,
          "mono after a mid-packet reset, 20 ms buffer");

    // Formats libopus refuses fail on decode, and a later valid format still works
    Pcm whole(WHOLE_BUFFER_SAMPLES);
    dec.reset(RATE, 3);
    check(
        dec.decode(stereo[0].data(), stereo[0].size(), reinterpret_cast<uint8_t*>(whole.data()),
                   WHOLE, written, consumed) == micro_opus::OPUS_PACKET_DECODER_ERROR_INPUT_INVALID,
        "3 channels refused after reset(rate, 3)");
    dec.reset(44100, 2);
    check(
        dec.decode(stereo[0].data(), stereo[0].size(), reinterpret_cast<uint8_t*>(small.data()),
                   SMALL, written, consumed) == micro_opus::OPUS_PACKET_DECODER_ERROR_INPUT_INVALID,
        "44.1 kHz refused after reset(44100, 2)");
    dec.reset(RATE, 2);
    check(decode_packets(dec, stereo, WHOLE, out) && out == ref_stereo,
          "stereo after refused formats");

    // A decoder that starts mono has to grow its state for stereo
    OpusPacketDecoder grows(RATE, 1);
    check(decode_packets(grows, mono, WHOLE, out) && out == ref_mono, "mono on a new decoder");
    grows.reset(RATE, 2);
    check(decode_packets(grows, stereo40, SMALL, out) && out == ref_stereo,
          "stereo after growing from mono, 20 ms buffer");

    // The output gain survives both overloads
    dec.set_output_gain(GAIN);
    dec.reset();
    check(decode_packets(dec, stereo, WHOLE, out) && out == ref_stereo_gain,
          "gain kept across reset()");
    dec.reset(RATE, 1);
    dec.reset(RATE, 2);
    check(decode_packets(dec, stereo, WHOLE, out) && out == ref_stereo_gain,
          "gain kept across reset(rate, channels)");
}

// ============================================================================
// OggOpusDecoder
// ============================================================================

struct OggStream {
    const char* name;
    std::vector<uint8_t> bytes;
};

struct OggStreams {
    OggStream stereo;
    OggStream mono;
    OggStream stereo40;  // stereo in 40 ms packets
    OggStream mono40;    // mono in 40 ms packets
    OggStream surround3;
    OggStream surround6;
    OggStream stereo_gain;     // stereo with a nonzero OpusHead output gain
    OggStream surround6_gain;  // 5.1 with a nonzero OpusHead output gain
    OggStream oversized;       // OpusHead whose 510 stream channels no decoder accepts
};

// OpusHead output gain (Q7.8 dB) lives at byte 16: magic (8), version, channels, pre-skip (2),
// input rate (4)
std::vector<uint8_t> with_gain(std::vector<uint8_t> head, int16_t gain) {
    const auto bits = static_cast<uint16_t>(gain);
    head[16] = static_cast<uint8_t>(bits & 0xFFU);
    head[17] = static_cast<uint8_t>(bits >> 8U);
    return head;
}

std::vector<uint8_t> mux(const std::vector<uint8_t>& head, const Packets& packets,
                         int packet_samples = FRAME_SAMPLES) {
    using micro_opus_test::make_ogg_page;
    std::vector<uint8_t> stream;
    auto append = [&stream](const std::vector<uint8_t>& page) {
        stream.insert(stream.end(), page.begin(), page.end());
    };
    append(make_ogg_page(micro_opus_test::OGG_FLAG_BOS, 0, SERIAL, 0, head));
    append(make_ogg_page(0x00, 0, SERIAL, 1, micro_opus_test::make_opus_tags()));
    for (size_t i = 0; i < packets.size(); ++i) {
        const uint8_t flags = (i + 1 == packets.size()) ? micro_opus_test::OGG_FLAG_EOS : 0x00;
        append(make_ogg_page(flags, (i + 1) * static_cast<uint64_t>(packet_samples), SERIAL,
                             static_cast<uint32_t>(i + 2), packets[i]));
    }
    return stream;
}

// Decode a whole stream, draining pending output; false on any error or stall
// output_samples is the buffer size in int16 values, or OUTPUT_TWENTY_MS for exactly 20 ms of the
// stream's output channels (20 ms of stereo until the OpusHead gives the channel count)
bool decode_ogg(OggOpusDecoder& dec, const std::vector<uint8_t>& stream, size_t output_samples,
                Pcm& out) {
    out.clear();
    const bool twenty_ms = output_samples == OUTPUT_TWENTY_MS;
    Pcm buffer(twenty_ms ? TWENTY_MS_SAMPLES : output_samples);
    size_t pos = 0;
    while (pos < stream.size() || dec.get_pending_samples() > 0) {
        if (twenty_ms && dec.is_initialized()) {
            buffer.resize(static_cast<size_t>(dec.get_sample_rate() / 50) * dec.get_channels());
        }
        size_t consumed = 0;
        size_t samples = 0;
        const uint8_t* input = (pos < stream.size()) ? stream.data() + pos : nullptr;
        if (dec.decode(input, stream.size() - pos, reinterpret_cast<uint8_t*>(buffer.data()),
                       buffer.size() * sizeof(int16_t), consumed,
                       samples) != micro_opus::OGG_OPUS_OK) {
            return false;
        }
        if (consumed == 0 && samples == 0) {
            return false;
        }
        pos += consumed;
        out.insert(out.end(), buffer.begin(),
                   buffer.begin() + static_cast<std::ptrdiff_t>(samples * dec.get_channels()));
    }
    return true;
}

// Decode the streams in order on one decoder, reset() between them, and compare each with a new
// decoder of the same configuration
void run_ogg_sequence(const char* label, uint8_t channels, const std::vector<OggStream>& order,
                      size_t output_samples) {
    std::printf("OggOpusDecoder reuse across reset(): %s\n", label);
    OggOpusDecoder reused(false, RATE, channels);
    for (const OggStream& stream : order) {
        OggOpusDecoder fresh(false, RATE, channels);
        Pcm expected;
        Pcm actual;
        const bool fresh_ok = decode_ogg(fresh, stream.bytes, output_samples, expected);
        reused.reset();
        const bool reused_ok = decode_ogg(reused, stream.bytes, output_samples, actual);
        char message[160];
        std::snprintf(message, sizeof(message), "%s: %s decodes after reset() as a new decoder",
                      label, stream.name);
        check(fresh_ok && reused_ok && !expected.empty() && actual == expected, message);
        check(reused.get_channels() == fresh.get_channels(), "channel count matches a new decoder");
    }
}

void test_ogg_decoder(const OggStreams& st) {
    // Every switch: mono<->stereo, family 0<->family 1, smaller<->larger multistream state
    const std::vector<OggStream> order = {st.stereo,    st.mono,      st.stereo, st.surround6,
                                          st.surround3, st.surround6, st.mono,   st.surround3,
                                          st.stereo,    st.stereo};
    run_ogg_sequence("channels from the file", 0, order, WHOLE_BUFFER_SAMPLES);
    run_ogg_sequence("fixed stereo output", 2, order, WHOLE_BUFFER_SAMPLES);
    run_ogg_sequence("fixed mono output", 1, order, WHOLE_BUFFER_SAMPLES);
    // Smallest first, so each backend's kept memory has to grow
    run_ogg_sequence("growing", 0, {st.mono, st.stereo, st.surround3, st.surround6},
                     WHOLE_BUFFER_SAMPLES);
    // More output channels than the 3-channel file has: the decoder reads mapping entries past
    // the file's, which must not carry over from the 5.1 stream before it
    run_ogg_sequence("fixed 6-channel output", 6, {st.surround6, st.surround3, st.surround6},
                     WHOLE_BUFFER_SAMPLES);
    // OpusHead output gain set, cleared and set again on each backend
    run_ogg_sequence("output gain", 0,
                     {st.stereo_gain, st.stereo, st.surround6_gain, st.surround6, st.stereo_gain},
                     WHOLE_BUFFER_SAMPLES);

    // 20 ms of each stream's output, so each 40 ms packet takes two calls (family 0 only;
    // multistream needs a whole-packet buffer)
    run_ogg_sequence("20 ms output buffer", 0, {st.stereo40, st.mono40, st.stereo40, st.mono40},
                     OUTPUT_TWENTY_MS);

    // A reset with a packet still in flight, then a stream of another layout
    std::printf("OggOpusDecoder mid-packet reset\n");
    OggOpusDecoder dec;
    Pcm buffer(TWENTY_MS_SAMPLES);
    size_t pos = 0;
    while (dec.get_pending_samples() == 0 && pos < st.stereo40.bytes.size()) {
        size_t consumed = 0;
        size_t samples = 0;
        if (dec.decode(st.stereo40.bytes.data() + pos, st.stereo40.bytes.size() - pos,
                       reinterpret_cast<uint8_t*>(buffer.data()), buffer.size() * sizeof(int16_t),
                       consumed, samples) != micro_opus::OGG_OPUS_OK) {
            break;
        }
        pos += consumed;
    }
    check(dec.get_pending_samples() > 0, "a packet left in flight before a mid-packet reset");
    dec.reset();
    check(dec.get_pending_samples() == 0 && dec.get_channels() == 0 && dec.get_sample_rate() == 0,
          "reset() clears pending output and the stream format");
    for (const OggStream* next : {&st.surround6, &st.mono}) {
        OggOpusDecoder fresh;
        Pcm expected;
        Pcm actual;
        check(decode_ogg(fresh, next->bytes, WHOLE_BUFFER_SAMPLES, expected) &&
                  decode_ogg(dec, next->bytes, WHOLE_BUFFER_SAMPLES, actual) && actual == expected,
              "stream after a mid-packet reset decodes as a new decoder");
        dec.reset();
    }

    // A stream that fails at its OpusHead leaves the decoder usable after reset()
    std::printf("OggOpusDecoder reset() after a rejected stream\n");
    OggOpusDecoder after_error;
    Pcm ignored;
    check(!decode_ogg(after_error, st.oversized.bytes, WHOLE_BUFFER_SAMPLES, ignored),
          "an OpusHead with more than 255 stream channels is rejected");
    for (const OggStream* next : {&st.surround6, &st.mono}) {
        OggOpusDecoder fresh;
        Pcm expected;
        Pcm actual;
        after_error.reset();
        check(decode_ogg(fresh, next->bytes, WHOLE_BUFFER_SAMPLES, expected) &&
                  decode_ogg(after_error, next->bytes, WHOLE_BUFFER_SAMPLES, actual) &&
                  actual == expected,
              "stream after a rejected one decodes as a new decoder");
    }
}

}  // namespace

int main() {
    std::printf("Decoder reuse across reset()\n\n");

    const Packets stereo = encode(2, 1, 1, {0, 1});
    const Packets mono = encode(1, 1, 0, {0});
    // Vorbis order L, C, R: coupled stream 0 carries L/R, mono stream 1 carries C
    const std::vector<uint8_t> map3 = {0, 2, 1};
    const Packets three = encode(3, 2, 1, map3);
    // 5.1 in Vorbis order (L, C, R, Ls, Rs, LFE): two coupled streams, two mono streams
    const std::vector<uint8_t> map6 = {0, 4, 1, 2, 3, 5};
    const Packets six = encode(6, 4, 2, map6);
    const Packets stereo40 = pair_up(stereo);
    const Packets mono40 = pair_up(mono);
    if (stereo.empty() || mono.empty() || three.empty() || six.empty() || stereo40.empty() ||
        mono40.empty()) {
        std::printf("  FAIL: could not encode the test streams\n");
        return 1;
    }

    test_packet_decoder(stereo, mono, stereo40, mono40);

    using micro_opus_test::make_opus_head_family0;
    using micro_opus_test::make_opus_head_family1;
    constexpr int16_t GAIN = -6 * 256;  // -6 dB in Q7.8
    test_ogg_decoder({
        {"stereo", mux(make_opus_head_family0(2), stereo)},
        {"mono", mux(make_opus_head_family0(1), mono)},
        {"stereo, 40 ms packets", mux(make_opus_head_family0(2), stereo40, 2 * FRAME_SAMPLES)},
        {"mono, 40 ms packets", mux(make_opus_head_family0(1), mono40, 2 * FRAME_SAMPLES)},
        {"3-channel", mux(make_opus_head_family1(3, 2, 1, map3), three)},
        {"5.1", mux(make_opus_head_family1(6, 4, 2, map6), six)},
        {"stereo with gain", mux(with_gain(make_opus_head_family0(2), GAIN), stereo)},
        {"5.1 with gain", mux(with_gain(make_opus_head_family1(6, 4, 2, map6), GAIN), six)},
        {"oversized layout", mux(make_opus_head_family1(1, 255, 255, {0}), mono)},
    });

    if (g_failures != 0) {
        std::printf("\n%d check(s) FAILED\n", g_failures);
        return 1;
    }
    std::printf("\nPASS: every stream decodes after reset() exactly as on a new decoder\n");
    return 0;
}
