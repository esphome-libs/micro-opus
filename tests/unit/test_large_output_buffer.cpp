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

// Verifies that decoding 120 ms packets into an output buffer that holds the whole packet fits the
// pseudostack. Built three times, each compiled with its library's pseudostack settings so
// src/pseudostack_limits.h says which path OpusPacketDecoder takes:
// - test_large_output_buffer: the fixed-point host library (always the whole-packet fast path).
// - test_large_output_buffer_float: the floating-point test library (524288 bytes, fast path).
// - test_large_output_buffer_float_small: a 32768-byte floating-point pseudostack with libopus'
//   PUSH bound check on (ENABLE_HARDENING), so an overrun aborts instead of passing. The fast path
//   would need 69632 here; the decoder must take one Opus frame at a time instead.
// - test_large_output_buffer_float_mono: the same at 24576 bytes, the README's "Decode to mono
//   output" size, with MONO_OUTPUT_ONLY: only the cases that decode to mono output.
//
// CELT 120 ms packets come from the celt_stereo_120ms fixture. SILK and hybrid ones are joined from
// the shorter fixtures with the repacketizer, which only moves bytes: the small build can't encode.
//
// On the fast path, output must equal one opus_decode() call for the whole packet (the fast path is
// unchanged). On the frame-at-a-time path, it must equal a decode through a 20 ms output buffer,
// which decodes one frame at a time in every build.

#include "micro_opus/ogg_opus_decoder.h"
#include "micro_opus/opus_packet_decoder.h"
#include "opus.h"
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
using micro_opus::OpusPacketDecoder;
using micro_opus::OpusPacketResult;

constexpr bool FAST_PATH = micro_opus::WHOLE_PACKET_DECODE_FITS_PSEUDOSTACK;
#ifdef MONO_OUTPUT_ONLY
constexpr bool STEREO_OUTPUT = false;
#else
constexpr bool STEREO_OUTPUT = true;
#endif
#ifdef REQUIRE_FRAME_AT_A_TIME
static_assert(!FAST_PATH, "the small-pseudostack build must be too small for whole-packet decode");
#endif
#ifdef REQUIRE_WHOLE_PACKET
static_assert(FAST_PATH, "the default-size build must keep the whole-packet fast path");
#endif

constexpr uint32_t SAMPLE_RATE = 48000;
constexpr size_t PACKET_SAMPLES = 5760;  // 120 ms @ 48 kHz, per channel
constexpr size_t SHORT_SAMPLES = 960;    // 20 ms @ 48 kHz, per channel
constexpr size_t MAX_CALLS = 100000;
constexpr int TOC_CONFIG_SHIFT = 3;
constexpr int HYBRID_FIRST_CONFIG = 12;  // RFC 6716 3.1: configs 12-15 are hybrid
constexpr int HYBRID_LAST_CONFIG = 15;
constexpr size_t MAX_PACKET_BYTES = 7700;

using Bytes = std::vector<uint8_t>;
using Pcm = std::vector<int16_t>;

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

// The audio packets of a fixture (OpusHead and OpusTags dropped)
std::vector<Bytes> audio_packets(const char* name) {
    std::vector<Bytes> packets = ogg_packets(read_fixture(name));
    if (packets.size() < 3) {
        std::printf("  FAIL: %s has no audio packets\n", name);
        ++g_failures;
        return {};
    }
    packets.erase(packets.begin(), packets.begin() + 2);
    return packets;
}

int toc_config(const Bytes& packet) {
    return packet[0] >> TOC_CONFIG_SHIFT;
}

// Join runs of consecutive packets with the same TOC into 120 ms packets. With hybrid_only, keep
// only runs of hybrid frames.
std::vector<Bytes> join_to_120ms(const std::vector<Bytes>& packets, bool hybrid_only) {
    std::vector<Bytes> joined;
    OpusRepacketizer* rp = opus_repacketizer_create();
    size_t i = 0;
    while (i < packets.size()) {
        opus_repacketizer_init(rp);
        size_t j = i;
        int samples = 0;
        while (j < packets.size() && packets[j][0] == packets[i][0] &&
               samples < static_cast<int>(PACKET_SAMPLES)) {
            if (opus_repacketizer_cat(rp, packets[j].data(),
                                      static_cast<opus_int32>(packets[j].size())) != OPUS_OK) {
                break;
            }
            samples += opus_packet_get_nb_samples(packets[j].data(),
                                                  static_cast<opus_int32>(packets[j].size()),
                                                  static_cast<opus_int32>(SAMPLE_RATE));
            ++j;
        }
        const int config = toc_config(packets[i]);
        const bool hybrid = config >= HYBRID_FIRST_CONFIG && config <= HYBRID_LAST_CONFIG;
        if (samples == static_cast<int>(PACKET_SAMPLES) && (!hybrid_only || hybrid)) {
            Bytes out(MAX_PACKET_BYTES);
            const opus_int32 len =
                opus_repacketizer_out(rp, out.data(), static_cast<opus_int32>(out.size()));
            if (len > 0) {
                out.resize(static_cast<size_t>(len));
                joined.push_back(out);
            }
        }
        i = (j > i) ? j : i + 1;
    }
    opus_repacketizer_destroy(rp);
    return joined;
}

// Decode every packet with OpusPacketDecoder through an output buffer of buffer_samples per
// channel, draining pending output. A 120 ms concealment follows the first packet.
bool decode_packets(const std::vector<Bytes>& packets, uint8_t channels, size_t buffer_samples,
                    Pcm& pcm) {
    OpusPacketDecoder decoder(SAMPLE_RATE, channels);
    Pcm buffer(buffer_samples * channels);
    const size_t buffer_bytes = buffer.size() * sizeof(int16_t);
    auto* out = reinterpret_cast<uint8_t*>(buffer.data());
    auto append = [&pcm, &buffer](size_t bytes) {
        pcm.insert(pcm.end(), buffer.begin(),
                   buffer.begin() + static_cast<std::ptrdiff_t>(bytes / sizeof(int16_t)));
    };
    // A packet that doesn't fit is passed again until its output is done (with concealment
    // pending, decode() ignores its input)
    for (size_t p = 0; p < packets.size(); ++p) {
        size_t written = 0;
        size_t consumed = 0;
        OpusPacketResult result = decoder.decode(packets[p].data(), packets[p].size(), out,
                                                 buffer_bytes, written, consumed);
        if (result != micro_opus::OPUS_PACKET_DECODER_SUCCESS) {
            std::printf("  decode() returned %d at packet %zu\n", static_cast<int>(result), p);
            return false;
        }
        append(written);
        for (size_t calls = 0; decoder.get_pending_bytes() > 0 && calls < MAX_CALLS; ++calls) {
            result = decoder.decode(packets[p].data(), packets[p].size(), out, buffer_bytes,
                                    written, consumed);
            if (result != micro_opus::OPUS_PACKET_DECODER_SUCCESS) {
                return false;
            }
            append(written);
        }
        if (p == 0) {
            result = decoder.conceal_loss(out, buffer_bytes, PACKET_SAMPLES, written);
            if (result != micro_opus::OPUS_PACKET_DECODER_SUCCESS) {
                std::printf("  conceal_loss() returned %d\n", static_cast<int>(result));
                return false;
            }
            append(written);
            for (size_t calls = 0; decoder.get_pending_bytes() > 0 && calls < MAX_CALLS; ++calls) {
                result = decoder.decode(packets[p].data(), packets[p].size(), out, buffer_bytes,
                                        written, consumed);
                if (result != micro_opus::OPUS_PACKET_DECODER_SUCCESS) {
                    return false;
                }
                append(written);
            }
        }
    }
    return true;
}

// One opus_decode() call per packet, with one opus_decode(NULL) for the concealment: what the fast
// path does. Only run where the pseudostack has room for it.
Pcm decode_whole_packets(const std::vector<Bytes>& packets, uint8_t channels) {
    Pcm pcm;
    int err = OPUS_OK;
    OpusDecoder* decoder =
        opus_decoder_create(static_cast<opus_int32>(SAMPLE_RATE), channels, &err);
    if (err != OPUS_OK) {
        return pcm;
    }
    Pcm buffer(PACKET_SAMPLES * channels);
    for (size_t p = 0; p < packets.size(); ++p) {
        int n = opus_decode(decoder, packets[p].data(), static_cast<opus_int32>(packets[p].size()),
                            buffer.data(), static_cast<int>(PACKET_SAMPLES), 0);
        if (n > 0) {
            pcm.insert(pcm.end(), buffer.begin(),
                       buffer.begin() + static_cast<std::ptrdiff_t>(n) * channels);
        }
        if (p == 0) {
            // conceal_loss() works in 20 ms steps; libopus conceals in the same steps internally
            n = opus_decode(decoder, nullptr, 0, buffer.data(), static_cast<int>(PACKET_SAMPLES),
                            0);
            if (n > 0) {
                pcm.insert(pcm.end(), buffer.begin(),
                           buffer.begin() + static_cast<std::ptrdiff_t>(n) * channels);
            }
        }
    }
    opus_decoder_destroy(decoder);
    return pcm;
}

void test_raw_packets(const char* label, const std::vector<Bytes>& packets, uint8_t channels) {
    std::printf("Raw 120 ms %s: %zu packets\n", label, packets.size());
    check(!packets.empty(), "at least one 120 ms packet");
    for (const Bytes& packet : packets) {
        check(opus_packet_get_nb_samples(packet.data(), static_cast<opus_int32>(packet.size()),
                                         static_cast<opus_int32>(SAMPLE_RATE)) ==
                  static_cast<int>(PACKET_SAMPLES),
              "packet is 120 ms");
    }

    Pcm large;
    check(decode_packets(packets, channels, PACKET_SAMPLES, large),
          "decodes into a buffer holding the whole packet");
    check(large.size() == (packets.size() + 1) * PACKET_SAMPLES * channels,
          "every packet and the concealment decoded in full");

    Pcm reference;
    if (FAST_PATH) {
        reference = decode_whole_packets(packets, channels);
    } else {
        check(decode_packets(packets, channels, SHORT_SAMPLES, reference),
              "decodes through a 20 ms buffer");
    }
    check(large == reference, FAST_PATH ? "identical to one opus_decode() per packet"
                                        : "identical to a 20 ms buffer decode");
}

// Decode a whole Ogg stream through an output buffer of buffer_samples per channel
bool decode_ogg(const Bytes& stream, uint8_t channels, size_t buffer_samples, Pcm& pcm) {
    OggOpusDecoder decoder;
    Pcm buffer(buffer_samples * channels);
    size_t pos = 0;
    for (size_t calls = 0; calls < MAX_CALLS; ++calls) {
        const size_t left = stream.size() - pos;
        if (left == 0 && decoder.get_pending_samples() == 0) {
            return true;
        }
        size_t consumed = 0;
        size_t samples = 0;
        const OggOpusResult result =
            decoder.decode(left > 0 ? stream.data() + pos : nullptr, left,
                           reinterpret_cast<uint8_t*>(buffer.data()),
                           buffer.size() * sizeof(int16_t), consumed, samples);
        if (result != micro_opus::OGG_OPUS_OK) {
            std::printf("  OggOpusDecoder::decode() returned %d\n", static_cast<int>(result));
            return false;
        }
        pos += consumed;
        pcm.insert(pcm.end(), buffer.begin(),
                   buffer.begin() + static_cast<std::ptrdiff_t>(samples) * channels);
        if (consumed == 0 && samples == 0) {
            std::printf("  decoder stalled\n");
            return false;
        }
    }
    return false;
}

void test_ogg(const char* name, uint8_t channels) {
    std::printf("Ogg %s\n", name);
    const Bytes stream = read_fixture(name);
    Pcm large;
    Pcm small;
    check(decode_ogg(stream, channels, PACKET_SAMPLES, large),
          "decodes into a buffer holding the whole packet");
    check(!large.empty(), "produced audio");
    check(decode_ogg(stream, channels, SHORT_SAMPLES, small), "decodes through a 20 ms buffer");
    check(large == small, "identical to a 20 ms buffer decode");
}

}  // namespace

int main() {
    std::printf("Large output buffer (%s%s)\n\n",
                FAST_PATH ? "whole-packet fast path" : "one Opus frame at a time",
                STEREO_OUTPUT ? "" : ", mono output only");

    const std::vector<Bytes> celt = audio_packets("celt_stereo_120ms.opus");
    const std::vector<Bytes> silk = join_to_120ms(audio_packets("silk_mono_60ms.opus"), false);
    const std::vector<Bytes> hybrid = join_to_120ms(audio_packets("hybrid_mono_20ms.opus"), true);

    // Mono output, from mono and stereo streams
    test_raw_packets("SILK mono", silk, 1);
    test_raw_packets("hybrid mono", hybrid, 1);
    test_raw_packets("CELT stereo to mono", celt, 1);
    test_ogg("silk_mono_60ms.opus", 1);
    test_ogg("hybrid_mono_20ms.opus", 1);

    // Stereo output: libopus' scratch scales with the output channels
    if (STEREO_OUTPUT) {
        test_raw_packets("CELT stereo", celt, 2);
        test_raw_packets("SILK mono to stereo", silk, 2);
        test_raw_packets("hybrid mono to stereo", hybrid, 2);
        test_ogg("celt_stereo_120ms.opus", 2);
        test_ogg("celt_stereo_60ms.opus", 2);
    }

    if (g_failures != 0) {
        std::printf("\n%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("\nPASS\n");
    return 0;
}
