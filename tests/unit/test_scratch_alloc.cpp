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

// Verifies a failed libopus pseudostack allocation comes back as a retryable error, never a crash.
//
// libopus allocates its pseudostack lazily, on a thread's first call that needs it (once per
// process under NONTHREADSAFE_PSEUDOSTACK). Before pseudostack_alloc_check.patch, a failed
// allocation left it NULL and the first ALLOC wrote through it (NONTHREADSAFE_PSEUDOSTACK), or
// aborted (THREADSAFE_PSEUDOSTACK). Now:
// - OpusPacketDecoder and OggOpusDecoder return ALLOCATION_FAILED consuming nothing, a packet in
//   flight included, and the retry decodes exactly what a decoder that never failed decodes.
// - Raw libopus entry points (decode, encode, their 24-bit and float variants, multistream,
//   projection, single-frame, repacketizer, packet padding) return OPUS_ALLOC_FAIL having changed
//   nothing: afterwards each encoder and decoder gives what an untouched twin gives. Unpadding and
//   repacketizing without extensions need no pseudostack, so they neither allocate nor fail.
//
// Failures are injected through micro_opus_fail_scratch_allocations (src/test_hooks.h), which only
// the host test builds compile in. Each case runs where no pseudostack exists yet: a new thread
// under THREADSAFE_PSEUDOSTACK, which is also the field case of a decoder set up in one task and
// used in another, or after freeing the global one under NONTHREADSAFE_PSEUDOSTACK. Under
// USE_ALLOCA there is no pseudostack: the same cases must then succeed without the hook ever being
// consulted (the raw libopus case only checks that every call succeeds).
//
// Built twice: against the fixed-point library, and against the floating-point one
// (MICRO_OPUS_TEST_FLOAT_API), where opus_decode() and opus_encode() convert through a float copy
// and the float API exists.

#include "micro_opus/ogg_opus_decoder.h"
#include "micro_opus/opus_packet_decoder.h"
#include "ogg_mux.h"
#include "opus.h"
#include "opus_multistream.h"
#include "opus_projection.h"
#include "test_hooks.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <vector>
#if defined(THREADSAFE_PSEUDOSTACK)
#include <thread>
#endif

#if defined(NONTHREADSAFE_PSEUDOSTACK)
// libopus' one global pseudostack (celt/stack_alloc.h, defined in celt.c)
extern "C" {
extern char* global_stack;  // NOLINT(readability-identifier-naming): libopus' name
extern char* scratch_ptr;   // NOLINT(readability-identifier-naming): libopus' name
}
#endif

namespace {

#if defined(THREADSAFE_PSEUDOSTACK) || defined(NONTHREADSAFE_PSEUDOSTACK)
constexpr bool HAS_PSEUDOSTACK = true;
#else
constexpr bool HAS_PSEUDOSTACK = false;
#endif

constexpr int SAMPLE_RATE = 48000;
constexpr int FRAME_SIZE = 960;  // 20 ms @ 48 kHz
constexpr size_t STEREO_FRAME_BYTES = static_cast<size_t>(FRAME_SIZE) * 2 * sizeof(int16_t);
constexpr int ALWAYS_FAIL = 1000;  // More injected failures than any case makes allocations
constexpr uint32_t SERIAL_NUMBER = 77;
constexpr uint16_t PRE_SKIP = 312;
constexpr double PI = 3.14159265358979323846;  // M_PI is not standard C++

using micro_opus_test::make_ogg_page;
using micro_opus_test::make_opus_head_family0;
using micro_opus_test::make_opus_head_family1;
using micro_opus_test::make_opus_tags;
using micro_opus_test::OGG_FLAG_BOS;
using micro_opus_test::OGG_FLAG_EOS;

using Bytes = std::vector<uint8_t>;
using Pcm = std::vector<int16_t>;

// Run fn where no pseudostack has been allocated yet; returns its result
bool with_fresh_pseudostack(const std::function<bool()>& fn) {
#if defined(THREADSAFE_PSEUDOSTACK)
    // Each thread has its own pseudostack, allocated on its first libopus call that needs it
    bool ok = false;
    std::thread thread([&ok, &fn] { ok = fn(); });
    thread.join();
    return ok;
#else
#if defined(NONTHREADSAFE_PSEUDOSTACK)
    std::free(scratch_ptr);
    scratch_ptr = nullptr;
    global_stack = nullptr;
#endif
    return fn();
#endif
}

// How many of `injected` failures a run must see: all of them, or none without a pseudostack
int expected_failures(int injected) {
    return HAS_PSEUDOSTACK ? injected : 0;
}

// True if the hook, set to `injected`, saw `attempts` allocation attempts (none without a
// pseudostack): the failures came from the pseudostack, not from something else. Clears the hook.
bool check_attempts(const char* name, int injected, int attempts) {
    const int seen = injected - micro_opus_fail_scratch_allocations;
    micro_opus_fail_scratch_allocations = 0;
    const int expected = HAS_PSEUDOSTACK ? attempts : 0;
    if (seen != expected) {
        std::printf("  ERROR: %s: %d pseudostack allocation attempt(s), expected %d\n", name, seen,
                    expected);
        return false;
    }
    return true;
}

// Interleaved tone of `channels` channels, a distinct frequency per channel, from sample `start`
Pcm tone(int channels, int samples, int start) {
    Pcm pcm(static_cast<size_t>(samples) * static_cast<size_t>(channels));
    for (int i = 0; i < samples; ++i) {
        const double t = static_cast<double>(start + i) / SAMPLE_RATE;
        for (int c = 0; c < channels; ++c) {
            const double freq = 440.0 * (1.0 + 0.5 * static_cast<double>(c));
            pcm[static_cast<size_t>(i) * static_cast<size_t>(channels) + static_cast<size_t>(c)] =
                static_cast<int16_t>(8000.0 * std::sin(2.0 * PI * freq * t));
        }
    }
    return pcm;
}

// Packets to test with, all encoded before any failure is injected
struct Packets {
    std::vector<Bytes> stereo;     // 20 ms stereo packets
    Bytes stereo_60ms;             // Three 20 ms frames in one packet
    Bytes with_extension;          // stereo[0] as a code 3 packet whose padding holds an extension
    Bytes multistream;             // One 20 ms packet of the MS_* layout below
    Bytes ogg_stereo;              // Ogg Opus stream of `stereo`
    Bytes ogg_stereo_60ms;         // Ogg Opus stream of 60 ms stereo packets
    Bytes ogg_multistream;         // Ogg Opus 3-channel (family 1) stream
    std::vector<Bytes> silk_60ms;  // Mono 60 ms SILK packets: one frame, decoded in 20 ms parts
};

constexpr int MS_CHANNELS = 3;
constexpr int MS_STREAMS = 2;
constexpr int MS_COUPLED = 1;
const uint8_t MS_MAPPING[MS_CHANNELS] = {0, 1, 2};

// Encode `count` packets of `frame_size` samples per channel; false on failure
bool encode_stereo(int count, int frame_size, std::vector<Bytes>& out) {
    int err = 0;
    OpusEncoder* enc = opus_encoder_create(SAMPLE_RATE, 2, OPUS_APPLICATION_AUDIO, &err);
    if (enc == nullptr || err != OPUS_OK) {
        return false;
    }
    Bytes buffer(4000);
    for (int p = 0; p < count; ++p) {
        const Pcm pcm = tone(2, frame_size, p * frame_size);
        const int len = opus_encode(enc, pcm.data(), frame_size, buffer.data(),
                                    static_cast<opus_int32>(buffer.size()));
        if (len <= 0) {
            opus_encoder_destroy(enc);
            return false;
        }
        out.emplace_back(buffer.begin(), buffer.begin() + len);
    }
    opus_encoder_destroy(enc);
    return true;
}

// `count` mono 60 ms SILK-only packets, each one frame that opus_decode_single_frame_part()
// splits into three 20 ms parts; false on failure, or if the encoder chose another mode
bool encode_silk_60ms(int count, std::vector<Bytes>& out) {
    int err = 0;
    OpusEncoder* enc = opus_encoder_create(SAMPLE_RATE, 1, OPUS_APPLICATION_VOIP, &err);
    if (enc == nullptr || err != OPUS_OK) {
        return false;
    }
    // Raw requests: the OPUS_SET_* helper macros cast C-style. Wideband speech at a low bitrate
    // keeps the encoder in SILK.
    bool ok =
        opus_encoder_ctl(enc, OPUS_SET_BANDWIDTH_REQUEST, opus_int32{OPUS_BANDWIDTH_WIDEBAND}) ==
            OPUS_OK &&
        opus_encoder_ctl(enc, OPUS_SET_SIGNAL_REQUEST, opus_int32{OPUS_SIGNAL_VOICE}) == OPUS_OK &&
        opus_encoder_ctl(enc, OPUS_SET_BITRATE_REQUEST, opus_int32{12000}) == OPUS_OK;
    constexpr int SAMPLES = FRAME_SIZE * 3;
    Bytes buffer(4000);
    for (int p = 0; ok && p < count; ++p) {
        const Pcm pcm = tone(1, SAMPLES, p * SAMPLES);
        const int len = opus_encode(enc, pcm.data(), SAMPLES, buffer.data(),
                                    static_cast<opus_int32>(buffer.size()));
        ok = len > 0 && (buffer[0] & 0x03) == 0 && opus_decode_single_frame_parts(buffer[0]) == 3;
        if (ok) {
            out.emplace_back(buffer.begin(), buffer.begin() + len);
        }
    }
    opus_encoder_destroy(enc);
    return ok;
}

// An Ogg Opus stream of the packets, one per page, each `packet_samples` long
Bytes make_ogg(const Bytes& head, const std::vector<Bytes>& packets, uint64_t packet_samples) {
    Bytes stream;
    auto append = [&stream](const Bytes& page) {
        stream.insert(stream.end(), page.begin(), page.end());
    };
    append(make_ogg_page(OGG_FLAG_BOS, 0, SERIAL_NUMBER, 0, head));
    append(make_ogg_page(0x00, 0, SERIAL_NUMBER, 1, make_opus_tags()));
    for (size_t p = 0; p < packets.size(); ++p) {
        const bool last = p + 1 == packets.size();
        append(make_ogg_page(last ? OGG_FLAG_EOS : 0x00, (p + 1) * packet_samples, SERIAL_NUMBER,
                             static_cast<uint32_t>(p + 2), packets[p]));
    }
    return stream;
}

bool make_packets(Packets& out) {
    constexpr int STEREO_PACKETS = 6;
    constexpr int SAMPLES_60MS = FRAME_SIZE * 3;
    if (!encode_stereo(STEREO_PACKETS + 3, FRAME_SIZE, out.stereo)) {
        return false;
    }

    // The last three as one 60 ms packet
    OpusRepacketizer* rp = opus_repacketizer_create();
    for (int p = STEREO_PACKETS; p < STEREO_PACKETS + 3; ++p) {
        const Bytes& packet = out.stereo[static_cast<size_t>(p)];
        if (opus_repacketizer_cat(rp, packet.data(), static_cast<opus_int32>(packet.size())) !=
            OPUS_OK) {
            opus_repacketizer_destroy(rp);
            return false;
        }
    }
    Bytes buffer(4000);
    const opus_int32 len =
        opus_repacketizer_out(rp, buffer.data(), static_cast<opus_int32>(buffer.size()));
    opus_repacketizer_destroy(rp);
    if (len <= 0) {
        return false;
    }
    out.stereo_60ms.assign(buffer.begin(), buffer.begin() + len);
    out.stereo.resize(STEREO_PACKETS);

    // Code 3 (one CBR frame, padding flag 0x40), 2 bytes of padding: extension ID 3 with its L bit
    // set (0x07), which carries one byte of payload (0xAB)
    const Bytes& plain = out.stereo[0];
    out.with_extension = {static_cast<uint8_t>(plain[0] | 0x03), 0x41, 0x02};
    out.with_extension.insert(out.with_extension.end(), plain.begin() + 1, plain.end());
    out.with_extension.push_back(0x07);
    out.with_extension.push_back(0xAB);

    std::vector<Bytes> packets_60ms;
    constexpr int PACKETS_60MS = 4;
    if (!encode_stereo(PACKETS_60MS, SAMPLES_60MS, packets_60ms)) {
        return false;
    }

    int err = 0;
    OpusMSEncoder* ms_enc = opus_multistream_encoder_create(
        SAMPLE_RATE, MS_CHANNELS, MS_STREAMS, MS_COUPLED, MS_MAPPING, OPUS_APPLICATION_AUDIO, &err);
    if (ms_enc == nullptr || err != OPUS_OK) {
        return false;
    }
    std::vector<Bytes> ms_packets;
    for (int p = 0; p < STEREO_PACKETS; ++p) {
        const Pcm pcm = tone(MS_CHANNELS, FRAME_SIZE, p * FRAME_SIZE);
        const int ms_len = opus_multistream_encode(ms_enc, pcm.data(), FRAME_SIZE, buffer.data(),
                                                   static_cast<opus_int32>(buffer.size()));
        if (ms_len <= 0) {
            opus_multistream_encoder_destroy(ms_enc);
            return false;
        }
        ms_packets.emplace_back(buffer.begin(), buffer.begin() + ms_len);
    }
    opus_multistream_encoder_destroy(ms_enc);
    out.multistream = ms_packets[0];

    if (!encode_silk_60ms(2, out.silk_60ms)) {
        return false;
    }

    out.ogg_stereo = make_ogg(make_opus_head_family0(2, PRE_SKIP), out.stereo, FRAME_SIZE);
    out.ogg_stereo_60ms = make_ogg(make_opus_head_family0(2, PRE_SKIP), packets_60ms, SAMPLES_60MS);
    out.ogg_multistream =
        make_ogg(make_opus_head_family1(MS_CHANNELS, MS_STREAMS, MS_COUPLED,
                                        std::vector<uint8_t>(MS_MAPPING, MS_MAPPING + MS_CHANNELS),
                                        PRE_SKIP),
                 ms_packets, FRAME_SIZE);
    return true;
}

// ---------------------------------------------------------------------------------------------
// OpusPacketDecoder
// ---------------------------------------------------------------------------------------------

// A decoder set up on this thread decodes a packet, then has another packet in flight. Where no
// pseudostack exists, passing that packet again fails with ALLOCATION_FAILED, consuming and
// writing nothing and keeping the packet in flight; the retry finishes it. A loss concealed where
// no pseudostack exists fails the same way, then conceals as if the failure never happened.
bool test_packet_decoder(const Packets& packets) {
    std::printf("OpusPacketDecoder: packet in flight, then concealment\n");

    // Reference: a decoder that never fails
    micro_opus::OpusPacketDecoder reference(SAMPLE_RATE, 2);
    Bytes ref_first(STEREO_FRAME_BYTES);
    Bytes ref_60ms(STEREO_FRAME_BYTES * 3);
    Bytes ref_plc(STEREO_FRAME_BYTES);
    size_t written = 0;
    size_t consumed = 0;
    if (reference.decode(packets.stereo[0].data(), packets.stereo[0].size(), ref_first.data(),
                         ref_first.size(), written,
                         consumed) != micro_opus::OPUS_PACKET_DECODER_SUCCESS ||
        reference.decode(packets.stereo_60ms.data(), packets.stereo_60ms.size(), ref_60ms.data(),
                         ref_60ms.size(), written,
                         consumed) != micro_opus::OPUS_PACKET_DECODER_SUCCESS ||
        written != ref_60ms.size() ||
        reference.conceal_loss(ref_plc.data(), ref_plc.size(), FRAME_SIZE, written) !=
            micro_opus::OPUS_PACKET_DECODER_SUCCESS) {
        std::printf("  ERROR: reference decode failed\n");
        return false;
    }

    micro_opus::OpusPacketDecoder decoder(SAMPLE_RATE, 2);
    Bytes first(STEREO_FRAME_BYTES);
    if (decoder.decode(packets.stereo[0].data(), packets.stereo[0].size(), first.data(),
                       first.size(), written,
                       consumed) != micro_opus::OPUS_PACKET_DECODER_SUCCESS ||
        first != ref_first) {
        std::printf("  ERROR: first packet differs from the reference\n");
        return false;
    }

    // The 60 ms packet through a one-frame buffer: the first frame now, two left in flight
    Bytes got;
    Bytes frame(STEREO_FRAME_BYTES);
    const Bytes& packet = packets.stereo_60ms;
    if (decoder.decode(packet.data(), packet.size(), frame.data(), frame.size(), written,
                       consumed) != micro_opus::OPUS_PACKET_DECODER_SUCCESS ||
        written != frame.size() || consumed != 0) {
        std::printf("  ERROR: first frame of the 60 ms packet failed\n");
        return false;
    }
    got.insert(got.end(), frame.begin(), frame.end());

    constexpr int FAILURES = 3;
    const bool in_flight_ok = with_fresh_pseudostack([&] {
        micro_opus_fail_scratch_allocations = FAILURES;
        int failures = 0;
        for (int guard = 0; guard < 100 && consumed == 0; ++guard) {
            const size_t pending = decoder.get_pending_bytes();
            const micro_opus::OpusPacketResult result = decoder.decode(
                packet.data(), packet.size(), frame.data(), frame.size(), written, consumed);
            if (result == micro_opus::OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED) {
                ++failures;
                if (written != 0 || consumed != 0 || decoder.get_pending_bytes() != pending) {
                    std::printf("  ERROR: failure wrote %zu, consumed %zu, pending %zu (was %zu)\n",
                                written, consumed, decoder.get_pending_bytes(), pending);
                    return false;
                }
                continue;
            }
            if (result != micro_opus::OPUS_PACKET_DECODER_SUCCESS || written != frame.size()) {
                std::printf("  ERROR: decode() returned %d, wrote %zu\n", result, written);
                return false;
            }
            got.insert(got.end(), frame.begin(), frame.end());
        }
        if (consumed != packet.size() || failures != expected_failures(FAILURES)) {
            std::printf("  ERROR: %d ALLOCATION_FAILED result(s), expected %d; consumed %zu\n",
                        failures, expected_failures(FAILURES), consumed);
            return false;
        }
        return check_attempts("packet in flight", FAILURES, FAILURES);
    });
    if (!in_flight_ok) {
        return false;
    }
    if (got != ref_60ms) {
        std::printf("  ERROR: 60 ms packet differs from the reference\n");
        return false;
    }

    Bytes plc(STEREO_FRAME_BYTES);
    const bool plc_ok = with_fresh_pseudostack([&] {
        micro_opus_fail_scratch_allocations = 1;
        micro_opus::OpusPacketResult result =
            decoder.conceal_loss(plc.data(), plc.size(), FRAME_SIZE, written);
        if (HAS_PSEUDOSTACK) {
            if (result != micro_opus::OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED || written != 0) {
                std::printf("  ERROR: conceal_loss() returned %d (wrote %zu), expected "
                            "ALLOCATION_FAILED\n",
                            result, written);
                return false;
            }
            result = decoder.conceal_loss(plc.data(), plc.size(), FRAME_SIZE, written);
        }
        return check_attempts("conceal_loss", 1, 1) &&
               result == micro_opus::OPUS_PACKET_DECODER_SUCCESS && written == plc.size();
    });
    if (!plc_ok || plc != ref_plc) {
        std::printf("  ERROR: concealment failed or differs from the reference\n");
        return false;
    }
    std::printf("  ok\n");
    return true;
}

// ---------------------------------------------------------------------------------------------
// OggOpusDecoder
// ---------------------------------------------------------------------------------------------

// Feeds an Ogg Opus stream to a decoder through an output buffer of `buffer_samples` per channel,
// one decode() call per step(), collecting the PCM. A call that fails with ALLOCATION_FAILED must
// come after the headers and consume, produce and change nothing.
class OggFeed {
public:
    OggFeed(const Bytes& stream, int channels, size_t buffer_samples)
        : stream_(stream),
          channels_(channels),
          out_(buffer_samples * static_cast<size_t>(channels)) {}

    bool done() const {
        return this->pos_ >= this->stream_.size() && this->decoder_.get_pending_samples() == 0;
    }

    // One decode() call; false on an unexpected result
    bool step() {
        size_t consumed = 0;
        size_t samples = 0;
        const size_t pending = this->decoder_.get_pending_samples();
        const micro_opus::OggOpusResult result = this->decoder_.decode(
            this->stream_.data() + this->pos_, this->stream_.size() - this->pos_,
            reinterpret_cast<uint8_t*>(this->out_.data()), this->out_.size() * sizeof(int16_t),
            consumed, samples);
        if (result == micro_opus::OGG_OPUS_ALLOCATION_FAILED) {
            ++this->failures_;
            if (consumed != 0 || samples != 0 || !this->decoder_.is_initialized() ||
                this->decoder_.get_pending_samples() != pending) {
                std::printf("  ERROR: failure consumed %zu, produced %zu samples, pending %zu "
                            "(was %zu)\n",
                            consumed, samples, this->decoder_.get_pending_samples(), pending);
                return false;
            }
            return true;
        }
        if (result != micro_opus::OGG_OPUS_OK) {
            std::printf("  ERROR: decode() returned %d at byte %zu\n", result, this->pos_);
            return false;
        }
        this->pos_ += consumed;
        this->pcm_.insert(this->pcm_.end(), this->out_.begin(),
                          this->out_.begin() + static_cast<std::ptrdiff_t>(samples) * channels_);
        return true;
    }

    // Steps until done() or stop() holds; false on an error or a runaway loop
    bool run(const std::function<bool()>& stop) {
        for (int guard = 0; guard < 10000; ++guard) {
            if (this->done() || stop()) {
                return true;
            }
            if (!this->step()) {
                return false;
            }
        }
        std::printf("  ERROR: decoding did not finish\n");
        return false;
    }

    bool run() {
        return this->run([] { return false; });
    }

    const micro_opus::OggOpusDecoder& decoder() const {
        return this->decoder_;
    }
    int failures() const {
        return this->failures_;
    }
    const Pcm& pcm() const {
        return this->pcm_;
    }

private:
    const Bytes& stream_;
    int channels_;
    micro_opus::OggOpusDecoder decoder_;
    Pcm out_;
    size_t pos_ = 0;
    int failures_ = 0;
    Pcm pcm_;
};

// Decode the whole stream where no pseudostack exists, with the first FAILURES allocations
// failing, and compare with a decode that never failed. With `in_flight`, decoding starts on this
// thread and moves there only once a packet is in flight.
bool test_ogg_decoder(const char* name, const Bytes& stream, int channels, bool in_flight) {
    std::printf("OggOpusDecoder: %s\n", name);
    const size_t buffer_samples = FRAME_SIZE;  // 20 ms: a longer packet stays in flight
    OggFeed reference(stream, channels, buffer_samples);
    if (!reference.run() || reference.pcm().empty()) {
        std::printf("  ERROR: reference decode failed\n");
        return false;
    }

    OggFeed feed(stream, channels, buffer_samples);
    if (in_flight && (!feed.run([&feed] { return feed.decoder().get_pending_samples() > 0; }) ||
                      feed.decoder().get_pending_samples() == 0)) {
        std::printf("  ERROR: no packet was left in flight\n");
        return false;
    }
    constexpr int FAILURES = 3;
    if (!with_fresh_pseudostack([&feed] {
            micro_opus_fail_scratch_allocations = FAILURES;
            return feed.run() && check_attempts("OggOpusDecoder", FAILURES, FAILURES);
        })) {
        return false;
    }
    if (feed.failures() != expected_failures(FAILURES)) {
        std::printf("  ERROR: %d ALLOCATION_FAILED result(s), expected %d\n", feed.failures(),
                    expected_failures(FAILURES));
        return false;
    }
    if (feed.pcm() != reference.pcm()) {
        std::printf("  ERROR: PCM differs from the reference decode\n");
        return false;
    }
    std::printf("  ok (%d retried failures)\n", feed.failures());
    return true;
}

// ---------------------------------------------------------------------------------------------
// Raw libopus
// ---------------------------------------------------------------------------------------------

// Each encoder and decoder the raw test uses, twice: one that sees the failing calls, and a twin
// that doesn't, to compare with afterwards
struct Codecs {
    OpusDecoder* dec[2] = {nullptr, nullptr};
    OpusEncoder* enc[2] = {nullptr, nullptr};
    OpusMSDecoder* ms_dec[2] = {nullptr, nullptr};
    OpusMSEncoder* ms_enc[2] = {nullptr, nullptr};
    OpusProjectionEncoder* proj_enc[2] = {nullptr, nullptr};
    int proj_streams = 0;
    int proj_coupled = 0;
    std::vector<unsigned char> demixing;

    bool create() {
        int err = 0;
        bool ok = true;
        for (int i = 0; i < 2; ++i) {
            dec[i] = opus_decoder_create(SAMPLE_RATE, 2, &err);
            ok = ok && err == OPUS_OK;
            enc[i] = opus_encoder_create(SAMPLE_RATE, 2, OPUS_APPLICATION_AUDIO, &err);
            ok = ok && err == OPUS_OK;
            ms_dec[i] = opus_multistream_decoder_create(SAMPLE_RATE, MS_CHANNELS, MS_STREAMS,
                                                        MS_COUPLED, MS_MAPPING, &err);
            ok = ok && err == OPUS_OK;
            ms_enc[i] =
                opus_multistream_encoder_create(SAMPLE_RATE, MS_CHANNELS, MS_STREAMS, MS_COUPLED,
                                                MS_MAPPING, OPUS_APPLICATION_AUDIO, &err);
            ok = ok && err == OPUS_OK;
            // First-order ambisonics (channel mapping family 3)
            proj_enc[i] = opus_projection_ambisonics_encoder_create(SAMPLE_RATE, PROJ_CHANNELS, 3,
                                                                    &proj_streams, &proj_coupled,
                                                                    OPUS_APPLICATION_AUDIO, &err);
            ok = ok && err == OPUS_OK;
        }
        if (!ok) {
            return false;
        }
        // The raw request: the OPUS_PROJECTION_* helper macros cast C-style
        opus_int32 size = 0;
        if (opus_projection_encoder_ctl(
                proj_enc[0], OPUS_PROJECTION_GET_DEMIXING_MATRIX_SIZE_REQUEST, &size) != OPUS_OK ||
            size <= 0) {
            return false;
        }
        demixing.resize(static_cast<size_t>(size));
        return opus_projection_encoder_ctl(proj_enc[0], OPUS_PROJECTION_GET_DEMIXING_MATRIX_REQUEST,
                                           demixing.data(), size) == OPUS_OK;
    }

    ~Codecs() {
        for (int i = 0; i < 2; ++i) {
            opus_decoder_destroy(dec[i]);
            opus_encoder_destroy(enc[i]);
            opus_multistream_decoder_destroy(ms_dec[i]);
            opus_multistream_encoder_destroy(ms_enc[i]);
            opus_projection_encoder_destroy(proj_enc[i]);
        }
    }

    static constexpr int PROJ_CHANNELS = 4;
};

// Collects the results of calls made where every pseudostack allocation fails
class Expect {
public:
    // A call that needs the pseudostack: OPUS_ALLOC_FAIL, after one allocation attempt (success
    // without a pseudostack)
    void fails(const char* name, int result) {
        ++this->attempts_;
        const bool ok = HAS_PSEUDOSTACK ? result == OPUS_ALLOC_FAIL : result >= 0;
        if (!ok) {
            std::printf("  ERROR: %s returned %d, expected %s\n", name, result,
                        HAS_PSEUDOSTACK ? "OPUS_ALLOC_FAIL" : "success");
            this->ok_ = false;
        }
    }

    // A call that needs no pseudostack: it succeeds without an allocation attempt
    void succeeds(const char* name, int result) {
        if (result < 0) {
            std::printf("  ERROR: %s returned %d, expected success\n", name, result);
            this->ok_ = false;
        }
    }

    bool all_passed(const char* name) const {
        return check_attempts(name, ALWAYS_FAIL, this->attempts_) && this->ok_;
    }

private:
    int attempts_ = 0;
    bool ok_ = true;
};

// Every public entry point that uses the pseudostack fails with OPUS_ALLOC_FAIL, one allocation
// attempt each, and leaves its encoder or decoder as it was: decoding and encoding afterwards give
// what the untouched twins give. Unpadding, and repacketizing without extensions, need no
// pseudostack and succeed.
bool test_raw_libopus(const Packets& packets) {
    std::printf("Raw libopus entry points\n");
    Codecs codecs;
    if (!codecs.create()) {
        std::printf("  ERROR: could not create the encoders and decoders\n");
        return false;
    }
    OpusDecoder* const dec = codecs.dec[0];
    OpusEncoder* const enc = codecs.enc[0];

    const Bytes& packet = packets.stereo[0];
    const auto len = static_cast<opus_int32>(packet.size());
    const Pcm input = tone(2, FRAME_SIZE, 0);
    const Pcm ms_input = tone(MS_CHANNELS, FRAME_SIZE, 0);
    const Pcm proj_input = tone(Codecs::PROJ_CHANNELS, FRAME_SIZE, 0);

    const bool ok = with_fresh_pseudostack([&] {
        Pcm pcm(STEREO_FRAME_BYTES / sizeof(int16_t));
        std::vector<opus_int32> pcm24(pcm.size());
        std::vector<opus_int32> input24(input.begin(), input.end());
        Pcm ms_pcm(static_cast<size_t>(FRAME_SIZE) * MS_CHANNELS);
        Bytes out(4000);
        const auto max = static_cast<opus_int32>(out.size());
        // The packet's one frame: the bytes after its TOC (code 0)
        const unsigned char toc = packet[0];
        Bytes padded(packet);
        padded.resize(packet.size() + 16);
        Bytes ms_padded(packets.multistream);
        ms_padded.resize(packets.multistream.size() + 16);
        const auto ms_len = static_cast<opus_int32>(packets.multistream.size());

        micro_opus_fail_scratch_allocations = ALWAYS_FAIL;
        Expect expect;
        expect.fails("opus_ensure_pseudostack", opus_ensure_pseudostack());
        expect.fails("opus_decode",
                     opus_decode(dec, packet.data(), len, pcm.data(), FRAME_SIZE, 0));
        expect.fails("opus_decode (concealment)",
                     opus_decode(dec, nullptr, 0, pcm.data(), FRAME_SIZE, 0));
        expect.fails("opus_decode24",
                     opus_decode24(dec, packet.data(), len, pcm24.data(), FRAME_SIZE, 0));
        expect.fails(
            "opus_decode_single_frame",
            opus_decode_single_frame(dec, toc, packet.data() + 1, len - 1, pcm.data(), FRAME_SIZE));
        expect.fails("opus_decode_single_frame_part",
                     opus_decode_single_frame_part(dec, toc, packet.data() + 1, len - 1, 1,
                                                   pcm.data(), FRAME_SIZE));
        expect.fails("opus_encode", opus_encode(enc, input.data(), FRAME_SIZE, out.data(), max));
        expect.fails("opus_encode24",
                     opus_encode24(enc, input24.data(), FRAME_SIZE, out.data(), max));
#ifdef MICRO_OPUS_TEST_FLOAT_API
        std::vector<float> pcm_float(pcm.size());
        std::vector<float> input_float(input.size());
        for (size_t i = 0; i < input.size(); ++i) {
            input_float[i] = static_cast<float>(input[i]) / 32768.0F;
        }
        expect.fails("opus_decode_float",
                     opus_decode_float(dec, packet.data(), len, pcm_float.data(), FRAME_SIZE, 0));
        expect.fails("opus_encode_float",
                     opus_encode_float(enc, input_float.data(), FRAME_SIZE, out.data(), max));
#endif
        expect.fails("opus_multistream_decode",
                     opus_multistream_decode(codecs.ms_dec[0], packets.multistream.data(), ms_len,
                                             ms_pcm.data(), FRAME_SIZE, 0));
        expect.fails("opus_multistream_encode",
                     opus_multistream_encode(codecs.ms_enc[0], ms_input.data(), FRAME_SIZE,
                                             out.data(), max));
        expect.fails("opus_projection_encode",
                     opus_projection_encode(codecs.proj_enc[0], proj_input.data(), FRAME_SIZE,
                                            out.data(), max));
        int err = 0;
        OpusProjectionDecoder* proj_dec = opus_projection_decoder_create(
            SAMPLE_RATE, Codecs::PROJ_CHANNELS, codecs.proj_streams, codecs.proj_coupled,
            codecs.demixing.data(), static_cast<opus_int32>(codecs.demixing.size()), &err);
        expect.fails("opus_projection_decoder_create", err);
        opus_projection_decoder_destroy(proj_dec);
        expect.fails("opus_packet_pad",
                     opus_packet_pad(padded.data(), len, static_cast<opus_int32>(padded.size())));
        expect.fails(
            "opus_multistream_packet_pad",
            opus_multistream_packet_pad(ms_padded.data(), ms_len,
                                        static_cast<opus_int32>(ms_padded.size()), MS_STREAMS));
        OpusRepacketizer* rp = opus_repacketizer_create();
        expect.succeeds(
            "opus_repacketizer_cat (extension)",
            opus_repacketizer_cat(rp, packets.with_extension.data(),
                                  static_cast<opus_int32>(packets.with_extension.size())));
        expect.fails("opus_repacketizer_out (extension)",
                     opus_repacketizer_out(rp, out.data(), max));
        expect.fails("opus_repacketizer_out_range (extension)",
                     opus_repacketizer_out_range(rp, 0, 1, out.data(), max));
        opus_repacketizer_init(rp);
        expect.succeeds("opus_repacketizer_cat", opus_repacketizer_cat(rp, packet.data(), len));
        expect.succeeds("opus_repacketizer_out", opus_repacketizer_out(rp, out.data(), max));
        opus_repacketizer_destroy(rp);
        Bytes unpad(packets.with_extension);
        expect.succeeds("opus_packet_unpad",
                        opus_packet_unpad(unpad.data(), static_cast<opus_int32>(unpad.size())));
        Bytes ms_unpad(packets.multistream);
        expect.succeeds("opus_multistream_packet_unpad",
                        opus_multistream_packet_unpad(ms_unpad.data(), ms_len, MS_STREAMS));
        if (!expect.all_passed("raw libopus")) {
            return false;
        }
        if (!HAS_PSEUDOSTACK) {
            return true;  // The calls above decoded and encoded for real, so the twins differ
        }

        // Retry: the failed calls changed nothing, so each matches its untouched twin
        if (opus_ensure_pseudostack() != OPUS_OK) {
            std::printf("  ERROR: opus_ensure_pseudostack() still fails\n");
            return false;
        }
        bool same = true;
        for (int round = 0; round < 2; ++round) {
            Pcm got[2] = {pcm, pcm};
            Pcm got_ms[2] = {ms_pcm, ms_pcm};
            Bytes enc_out[2] = {out, out};
            Bytes ms_out[2] = {out, out};
            Bytes proj_out[2] = {out, out};
            int results[2][5] = {};
            for (int i = 0; i < 2; ++i) {
                results[i][0] =
                    opus_decode(codecs.dec[i], packet.data(), len, got[i].data(), FRAME_SIZE, 0);
                results[i][1] =
                    opus_encode(codecs.enc[i], input.data(), FRAME_SIZE, enc_out[i].data(), max);
                results[i][2] =
                    opus_multistream_decode(codecs.ms_dec[i], packets.multistream.data(), ms_len,
                                            got_ms[i].data(), FRAME_SIZE, 0);
                results[i][3] = opus_multistream_encode(codecs.ms_enc[i], ms_input.data(),
                                                        FRAME_SIZE, ms_out[i].data(), max);
                results[i][4] = opus_projection_encode(codecs.proj_enc[i], proj_input.data(),
                                                       FRAME_SIZE, proj_out[i].data(), max);
            }
            for (int r = 0; r < 5; ++r) {
                same = same && results[0][r] > 0 && results[0][r] == results[1][r];
            }
            same = same && got[0] == got[1] && got_ms[0] == got_ms[1] && enc_out[0] == enc_out[1] &&
                   ms_out[0] == ms_out[1] && proj_out[0] == proj_out[1];
        }
        if (!same) {
            std::printf(
                "  ERROR: an encoder or decoder differs from its twin after the failures\n");
            return false;
        }
        proj_dec = opus_projection_decoder_create(
            SAMPLE_RATE, Codecs::PROJ_CHANNELS, codecs.proj_streams, codecs.proj_coupled,
            codecs.demixing.data(), static_cast<opus_int32>(codecs.demixing.size()), &err);
        const bool proj_ok = proj_dec != nullptr && err == OPUS_OK;
        opus_projection_decoder_destroy(proj_dec);
        if (!proj_ok) {
            std::printf("  ERROR: opus_projection_decoder_create still fails (%d)\n", err);
            return false;
        }
        return true;
    });
    std::printf(ok ? "  ok\n" : "  ERROR: raw libopus checks failed\n");
    return ok;
}

// Output already decoded into the holding buffer is only copied out, so it drains with every
// pseudostack allocation failing, in both decoders. And concealment whose holding buffer fails
// conceals nothing: the retry matches a decoder that never failed.
bool test_held_output(const Packets& packets) {
    std::printf("Held output and concealment's holding buffer\n");
    const Bytes& packet = packets.stereo[0];
    constexpr size_t HALF_FRAME = STEREO_FRAME_BYTES / 2;
    size_t written = 0;
    size_t consumed = 0;

    // OpusPacketDecoder: a 20 ms packet through half a frame, the rest held
    micro_opus::OpusPacketDecoder reference(SAMPLE_RATE, 2);
    Bytes ref_first(STEREO_FRAME_BYTES);
    micro_opus::OpusPacketDecoder decoder(SAMPLE_RATE, 2);
    Bytes got(STEREO_FRAME_BYTES);
    if (reference.decode(packet.data(), packet.size(), ref_first.data(), ref_first.size(), written,
                         consumed) != micro_opus::OPUS_PACKET_DECODER_SUCCESS ||
        decoder.decode(packet.data(), packet.size(), got.data(), HALF_FRAME, written, consumed) !=
            micro_opus::OPUS_PACKET_DECODER_SUCCESS ||
        written != HALF_FRAME || consumed != packet.size() ||
        decoder.get_pending_bytes() != HALF_FRAME) {
        std::printf("  ERROR: could not leave half a frame held\n");
        return false;
    }
    const bool drained = with_fresh_pseudostack([&] {
        micro_opus_fail_scratch_allocations = ALWAYS_FAIL;
        const micro_opus::OpusPacketResult result =
            decoder.decode(nullptr, 0, got.data() + HALF_FRAME, HALF_FRAME, written, consumed);
        if (!check_attempts("OpusPacketDecoder held output", ALWAYS_FAIL, 0)) {
            return false;
        }
        if (result != micro_opus::OPUS_PACKET_DECODER_SUCCESS || written != HALF_FRAME) {
            std::printf("  ERROR: draining held output returned %d, wrote %zu\n", result, written);
            return false;
        }
        return true;
    });
    if (!drained || got != ref_first) {
        std::printf("  ERROR: OpusPacketDecoder held output failed or differs\n");
        return false;
    }

    // OggOpusDecoder: the same, from the first audio packet of a stream
    OggFeed feed(packets.ogg_stereo, 2, FRAME_SIZE / 2);
    if (!feed.run([&feed] { return !feed.pcm().empty(); }) ||
        feed.decoder().get_pending_samples() == 0) {
        std::printf("  ERROR: could not leave Ogg output held\n");
        return false;
    }
    const size_t before = feed.pcm().size();
    const bool ogg_drained = with_fresh_pseudostack([&] {
        micro_opus_fail_scratch_allocations = ALWAYS_FAIL;
        const bool stepped = feed.step();
        return check_attempts("OggOpusDecoder held output", ALWAYS_FAIL, 0) && stepped &&
               feed.failures() == 0 && feed.pcm().size() > before &&
               feed.decoder().get_pending_samples() == 0;
    });
    if (!ogg_drained) {
        std::printf("  ERROR: OggOpusDecoder held output did not drain\n");
        return false;
    }

    // Concealment of 40 ms into half a frame: the buffer is smaller than a 20 ms unit, so the
    // first unit goes through the holding buffer, which conceal_loss() allocates before it
    // conceals anything
    constexpr size_t PLC_SAMPLES = static_cast<size_t>(FRAME_SIZE) * 2;
    Bytes ref_plc(STEREO_FRAME_BYTES * 2);
    if (reference.conceal_loss(ref_plc.data(), ref_plc.size(), PLC_SAMPLES, written) !=
            micro_opus::OPUS_PACKET_DECODER_SUCCESS ||
        written != ref_plc.size()) {
        std::printf("  ERROR: reference concealment failed\n");
        return false;
    }
    micro_opus::OpusPacketDecoder plc_decoder(SAMPLE_RATE, 2);
    Bytes plc(ref_plc.size());
    const size_t first_call = HALF_FRAME;
    if (plc_decoder.decode(packet.data(), packet.size(), got.data(), got.size(), written,
                           consumed) != micro_opus::OPUS_PACKET_DECODER_SUCCESS) {
        std::printf("  ERROR: could not decode the packet before the loss\n");
        return false;
    }
    micro_opus::test_hooks::fail_decoder_allocations = 1;
    micro_opus::OpusPacketResult result =
        plc_decoder.conceal_loss(plc.data(), first_call, PLC_SAMPLES, written);
    const int hold_attempts = 1 - micro_opus::test_hooks::fail_decoder_allocations;
    micro_opus::test_hooks::fail_decoder_allocations = 0;
    if (result != micro_opus::OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED || written != 0 ||
        hold_attempts != 1 || plc_decoder.get_pending_bytes() != 0) {
        std::printf("  ERROR: failed concealment returned %d, wrote %zu, pending %zu\n", result,
                    written, plc_decoder.get_pending_bytes());
        return false;
    }
    result = plc_decoder.conceal_loss(plc.data(), first_call, PLC_SAMPLES, written);
    size_t drained_bytes = 0;
    if (result != micro_opus::OPUS_PACKET_DECODER_SUCCESS || written != first_call ||
        plc_decoder.decode(nullptr, 0, plc.data() + first_call, plc.size() - first_call,
                           drained_bytes, consumed) != micro_opus::OPUS_PACKET_DECODER_SUCCESS ||
        first_call + drained_bytes != plc.size() || plc != ref_plc) {
        std::printf("  ERROR: retried concealment failed or differs from the reference\n");
        return false;
    }
    std::printf("  ok\n");
    return true;
}

// A 60 ms SILK frame decoded 20 ms at a time. The first part fails, then a continuation part
// fails on a fresh pseudostack (as after the decoder moves to another thread mid-frame); each
// changes nothing, so the retried parts, and the whole packet after the frame, match a twin
// decoder that never failed.
bool test_split_silk_frame(const Packets& packets) {
    std::printf("Split 60 ms SILK frame (opus_decode_single_frame_part)\n");
    int err[2] = {0, 0};
    OpusDecoder* dec[2] = {opus_decoder_create(SAMPLE_RATE, 1, &err[0]),
                           opus_decoder_create(SAMPLE_RATE, 1, &err[1])};
    bool ok = err[0] == OPUS_OK && err[1] == OPUS_OK;
    if (!ok) {
        std::printf("  ERROR: could not create the decoders\n");
    }

    const Bytes& packet = packets.silk_60ms[0];
    const unsigned char toc = packet[0];
    const auto frame_len = static_cast<opus_int32>(packet.size() - 1);
    Pcm pcm[2] = {Pcm(FRAME_SIZE), Pcm(FRAME_SIZE)};
    auto decode_part = [&](int i, int part) {
        return opus_decode_single_frame_part(dec[i], toc, packet.data() + 1, frame_len,
                                             part == 0 ? 1 : 0, pcm[i].data(), FRAME_SIZE);
    };
    // Decodes `part` on both decoders, the first after a call with every allocation failing
    auto run_part = [&](int part, bool inject) {
        int result = 0;
        if (inject) {
            micro_opus_fail_scratch_allocations = ALWAYS_FAIL;
            result = decode_part(0, part);
            const int expected = HAS_PSEUDOSTACK ? OPUS_ALLOC_FAIL : FRAME_SIZE;
            if (!check_attempts("opus_decode_single_frame_part", ALWAYS_FAIL, 1)) {
                return false;
            }
            if (result != expected) {
                std::printf("  ERROR: part %d with failures injected returned %d, expected %d\n",
                            part + 1, result, expected);
                return false;
            }
        }
        if (!inject || HAS_PSEUDOSTACK) {
            result = decode_part(0, part);  // Without a pseudostack, the call above decoded it
        }
        const int twin = decode_part(1, part);
        if (result != FRAME_SIZE || twin != FRAME_SIZE || pcm[0] != pcm[1]) {
            std::printf("  ERROR: part %d: %d and %d samples, %s\n", part + 1, result, twin,
                        pcm[0] == pcm[1] ? "same PCM" : "PCM differs from the twin");
            return false;
        }
        return true;
    };

    ok = ok && with_fresh_pseudostack([&] { return run_part(0, true); });
    ok = ok && with_fresh_pseudostack([&] { return run_part(1, true) && run_part(2, false); });
    if (ok) {
        const Bytes& next = packets.silk_60ms[1];
        constexpr int SAMPLES = FRAME_SIZE * 3;
        Pcm whole[2] = {Pcm(SAMPLES), Pcm(SAMPLES)};
        int results[2] = {0, 0};
        for (int i = 0; i < 2; ++i) {
            results[i] = opus_decode(dec[i], next.data(), static_cast<opus_int32>(next.size()),
                                     whole[i].data(), SAMPLES, 0);
        }
        ok = results[0] == SAMPLES && results[1] == SAMPLES && whole[0] == whole[1];
        if (!ok) {
            std::printf("  ERROR: the packet after the split frame differs from the twin\n");
        }
    }
    opus_decoder_destroy(dec[0]);
    opus_decoder_destroy(dec[1]);
    std::printf(ok ? "  ok\n" : "  ERROR: split frame checks failed\n");
    return ok;
}

}  // namespace

int main() {
    std::printf("%s\n", HAS_PSEUDOSTACK ? "Pseudostack: failures injected"
                                        : "No pseudostack (USE_ALLOCA): nothing may fail");
    Packets packets;
    if (!make_packets(packets)) {
        std::printf("ERROR: could not encode the test packets\n");
        return 1;
    }
    bool ok = test_packet_decoder(packets);
    ok = test_ogg_decoder("stereo (family 0)", packets.ogg_stereo, 2, false) && ok;
    ok = test_ogg_decoder("60 ms stereo, packet in flight", packets.ogg_stereo_60ms, 2, true) && ok;
    ok = test_ogg_decoder("3-channel multistream (family 1)", packets.ogg_multistream, MS_CHANNELS,
                          false) &&
         ok;
    ok = test_raw_libopus(packets) && ok;
    ok = test_split_silk_frame(packets) && ok;
    ok = test_held_output(packets) && ok;
    std::printf(ok ? "PASSED\n" : "FAILED\n");
    return ok ? 0 : 1;
}
