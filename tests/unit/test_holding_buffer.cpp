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

// Verifies when the decoders use the holding buffer for a packet split across calls, and how a
// failure to allocate it is retried.
//
// A call writes whole units (Opus frames here) and stops at the first that doesn't fit the room
// left, so a buffer of at least one unit never allocates the holding buffer: neither decoder, nor
// OggOpusDecoder through pre-skip and end trimming (whose trimmed tail is dropped undecoded). A
// buffer smaller than a unit goes through the holding buffer and is filled on every call. The
// holding buffer grows only in a call that has written nothing, so a failure loses nothing: the
// call writes and consumes nothing of the packet, which stays in flight for a retry (or, on
// OpusPacketDecoder, drop_pending()). That holds for a packet's first unit, partway through,
// while draining concealment, and in OggOpusDecoder with the packet in the input or in the
// demuxer's buffer. The rest of a packet the stream rejects is still decoded through the holding
// buffer; if that fails, the rest is dropped and the stream goes on.
//
// Failures are injected in the decoders' allocator through the MICRO_OPUS_TEST_HOOKS hook
// (src/test_hooks.h). It fails only real allocations, so a hook still armed after a decode shows
// that nothing was allocated. Built against the fixed- and floating-point libraries.

#include "micro_opus/ogg_opus_decoder.h"
#include "micro_opus/opus_packet_decoder.h"
#include "ogg_mux.h"
#include "opus.h"
#include "test_hooks.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <vector>

namespace {

constexpr uint32_t SERIAL_NUMBER = 4242;
constexpr int FRAME_SIZE = 960;  // 20 ms @ 48 kHz
constexpr int GROUP = 6;         // Frames per multi-frame (120 ms) packet
constexpr size_t FRAME_BYTES = static_cast<size_t>(FRAME_SIZE) * 2 * sizeof(int16_t);
constexpr size_t PACKET_BYTES = FRAME_BYTES * GROUP;
constexpr size_t STEREO_SAMPLE_BYTES = 2 * sizeof(int16_t);
constexpr double PI = 3.14159265358979323846;  // M_PI is not standard C++

using Bytes = std::vector<uint8_t>;
using micro_opus_test::make_ogg_page;
using micro_opus_test::make_opus_head_family0;
using micro_opus_test::make_opus_tags;
using micro_opus_test::OGG_FLAG_BOS;
using micro_opus_test::OGG_FLAG_EOS;

int g_failures = 0;

void check(bool condition, const char* message) {
    if (!condition) {
        std::printf("  FAIL: %s\n", message);
        ++g_failures;
    }
}

// Arms `count` injected allocation failures for one scope, and reports how many were used
class FailAllocations {
public:
    explicit FailAllocations(int count) : count_(count) {
        micro_opus::test_hooks::fail_decoder_allocations = count;
    }
    ~FailAllocations() {
        micro_opus::test_hooks::fail_decoder_allocations = 0;
    }
    FailAllocations(const FailAllocations&) = delete;
    FailAllocations& operator=(const FailAllocations&) = delete;
    int used() const {
        return this->count_ - micro_opus::test_hooks::fail_decoder_allocations;
    }

private:
    int count_;
};

struct Fixture {
    Bytes first;      // A single-frame packet, decoded first to create the decoder state
    Bytes packet;     // A 6-frame (120 ms) packet
    Bytes reference;  // packet decoded after first, through a whole-packet buffer
};

// Encode a 440 Hz stereo tone into the fixture's packets; false on failure
bool make_fixture(Fixture& fx) {
    int err = 0;
    OpusEncoder* enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &err);
    if (enc == nullptr || err != OPUS_OK) {
        std::printf("ERROR: opus_encoder_create returned %d\n", err);
        return false;
    }
    std::vector<Bytes> frames;
    std::vector<int16_t> pcm(static_cast<size_t>(FRAME_SIZE) * 2);
    Bytes encoded(4000);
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
    for (size_t f = 1; f < frames.size(); ++f) {
        if (opus_repacketizer_cat(rp, frames[f].data(),
                                  static_cast<opus_int32>(frames[f].size())) != OPUS_OK) {
            opus_repacketizer_destroy(rp);
            std::printf("ERROR: opus_repacketizer_cat failed\n");
            return false;
        }
    }
    fx.packet.resize(8000);
    const opus_int32 packet_len =
        opus_repacketizer_out(rp, fx.packet.data(), static_cast<opus_int32>(fx.packet.size()));
    opus_repacketizer_destroy(rp);
    if (packet_len <= 0) {
        std::printf("ERROR: opus_repacketizer_out returned %d\n", packet_len);
        return false;
    }
    fx.packet.resize(static_cast<size_t>(packet_len));
    fx.first = frames[0];

    fx.reference.resize(PACKET_BYTES);
    micro_opus::OpusPacketDecoder decoder(48000, 2);
    size_t written = 0;
    size_t consumed = 0;
    if (decoder.decode(fx.first.data(), fx.first.size(), fx.reference.data(), fx.reference.size(),
                       written, consumed) != micro_opus::OPUS_PACKET_DECODER_SUCCESS ||
        decoder.decode(fx.packet.data(), fx.packet.size(), fx.reference.data(), fx.reference.size(),
                       written, consumed) != micro_opus::OPUS_PACKET_DECODER_SUCCESS ||
        written != PACKET_BYTES) {
        std::printf("ERROR: reference decode of the 6-frame packet failed\n");
        return false;
    }
    return true;
}

// An OpusPacketDecoder that has decoded fx.first, so its state exists (no holding buffer yet)
bool prime(micro_opus::OpusPacketDecoder& dec, const Fixture& fx) {
    Bytes whole(FRAME_BYTES);
    size_t written = 0;
    size_t consumed = 0;
    return dec.decode(fx.first.data(), fx.first.size(), whole.data(), whole.size(), written,
                      consumed) == micro_opus::OPUS_PACKET_DECODER_SUCCESS;
}

// Decode fx.packet through `buffer`, passing it again until it is consumed and its output is done,
// appending the output to got and each call's byte count to sizes. False on an error.
bool decode_split(micro_opus::OpusPacketDecoder& dec, const Fixture& fx, Bytes& buffer, Bytes& got,
                  std::vector<size_t>* sizes = nullptr) {
    size_t consumed = 0;
    for (int guard = 0; guard < 64; ++guard) {
        size_t written = 0;
        size_t now_consumed = 0;
        const bool need = consumed == 0;
        if (dec.decode(need ? fx.packet.data() : nullptr, need ? fx.packet.size() : 0,
                       buffer.data(), buffer.size(), written,
                       now_consumed) != micro_opus::OPUS_PACKET_DECODER_SUCCESS) {
            return false;
        }
        consumed += now_consumed;
        got.insert(got.end(), buffer.begin(),
                   buffer.begin() + static_cast<std::ptrdiff_t>(written));
        if (sizes != nullptr) {
            sizes->push_back(written);
        }
        if (consumed > 0 && dec.get_pending_bytes() == 0) {
            return consumed == fx.packet.size();
        }
    }
    return false;
}

// An Ogg Opus stream of `packets` copies of fx.packet, one per page. The last page's granule
// position trims end_trim samples; bad_page, if set, gets a granule position that goes backwards.
Bytes make_stream(const Fixture& fx, int packets, uint16_t pre_skip, uint64_t end_trim,
                  int bad_page = -1) {
    Bytes stream;
    auto append = [&stream](const Bytes& page) {
        stream.insert(stream.end(), page.begin(), page.end());
    };
    append(make_ogg_page(OGG_FLAG_BOS, 0, SERIAL_NUMBER, 0, make_opus_head_family0(2, pre_skip)));
    append(make_ogg_page(0x00, 0, SERIAL_NUMBER, 1, make_opus_tags()));
    for (int p = 0; p < packets; ++p) {
        const bool last = p + 1 == packets;
        uint64_t granule = static_cast<uint64_t>(p + 1) * GROUP * FRAME_SIZE;
        if (last) {
            granule -= end_trim;
        }
        if (p == bad_page) {
            granule = 1;
        }
        append(make_ogg_page(last ? OGG_FLAG_EOS : 0x00, granule, SERIAL_NUMBER,
                             static_cast<uint32_t>(p + 2), fx.packet));
    }
    return stream;
}

// Feeds a stream to an OggOpusDecoder: the input grows by `chunk` bytes at a time (all of it when
// chunk is 0), and each call passes all of the unconsumed input received so far
class OggFeed {
public:
    OggFeed(const Bytes& stream, size_t chunk) : stream_(stream), chunk_(chunk) {}

    // One decode() call through buffer_bytes of output, appending its PCM; returns its result
    micro_opus::OggOpusResult step(size_t buffer_bytes) {
        this->avail_ =
            (this->chunk_ == 0)
                ? this->stream_.size()
                : std::min(this->stream_.size(), std::max(this->avail_, this->pos_) + this->chunk_);
        const size_t left = this->avail_ - this->pos_;
        Bytes buffer(buffer_bytes);
        this->last_used_ = 0;
        this->last_samples_ = 0;
        const micro_opus::OggOpusResult result = this->decoder_.decode(
            left > 0 ? this->stream_.data() + this->pos_ : nullptr, left, buffer.data(),
            buffer.size(), this->last_used_, this->last_samples_);
        this->pos_ += this->last_used_;
        this->pcm_.insert(this->pcm_.end(), buffer.begin(),
                          buffer.begin() + static_cast<std::ptrdiff_t>(this->last_samples_ *
                                                                       STEREO_SAMPLE_BYTES));
        return result;
    }

    // Calls step() until done() or an error; false on an error or a runaway loop
    bool run(size_t buffer_bytes, const std::function<bool()>& done) {
        for (int guard = 0; guard < 2000; ++guard) {
            if (done()) {
                return true;
            }
            if (this->step(buffer_bytes) != micro_opus::OGG_OPUS_OK) {
                return false;
            }
        }
        return false;
    }

    // Decodes to the end of the stream
    bool finish(size_t buffer_bytes) {
        return this->run(buffer_bytes, [this] { return this->finished(); });
    }

    bool finished() const {
        return this->pos_ == this->stream_.size() && this->decoder_.get_pending_samples() == 0;
    }

    micro_opus::OggOpusDecoder& decoder() {
        return this->decoder_;
    }
    const Bytes& pcm() const {
        return this->pcm_;
    }
    size_t pos() const {
        return this->pos_;
    }
    size_t last_used() const {
        return this->last_used_;
    }
    size_t last_samples() const {
        return this->last_samples_;
    }

private:
    const Bytes& stream_;
    size_t chunk_;
    micro_opus::OggOpusDecoder decoder_;
    Bytes pcm_;
    size_t pos_{0};
    size_t avail_{0};
    size_t last_used_{0};
    size_t last_samples_{0};
};

// A buffer of at least one unit never allocates the holding buffer, even on a decoder that has
// none yet: one frame per call, and 5.5 frames (five, then the sixth on the next call)
void test_unit_buffers_allocate_nothing(const Fixture& fx) {
    std::printf("OpusPacketDecoder buffers of whole units\n");
    for (const size_t buffer_bytes : {FRAME_BYTES, FRAME_BYTES * 11 / 2}) {
        micro_opus::OpusPacketDecoder decoder(48000, 2);
        check(prime(decoder, fx), "first packet decodes");
        Bytes got;
        std::vector<size_t> sizes;
        bool decoded = false;
        int used = 0;
        {
            Bytes buffer(buffer_bytes);
            const FailAllocations fail(1);
            decoded = decode_split(decoder, fx, buffer, got, &sizes);
            used = fail.used();
        }
        check(decoded && got == fx.reference, "split decode matches the whole-packet buffer");
        check(used == 0, "no allocation");
        if (buffer_bytes > FRAME_BYTES) {
            check(sizes == std::vector<size_t>{FRAME_BYTES * 5, FRAME_BYTES},
                  "5.5 frames: five frames, then the sixth, the rest of the room left unused");
        }
    }
}

// A buffer smaller than a unit goes through the holding buffer and is filled on every call: 0.75
// frames, so the 6-frame packet takes 8 full calls, in both decoders
void test_sub_unit_buffer_fills(const Fixture& fx) {
    std::printf("Buffers smaller than a unit fill every call\n");
    constexpr size_t SMALL = FRAME_BYTES * 3 / 4;
    {
        micro_opus::OpusPacketDecoder decoder(48000, 2);
        check(prime(decoder, fx), "first packet decodes");
        Bytes buffer(SMALL);
        Bytes got;
        std::vector<size_t> sizes;
        check(decode_split(decoder, fx, buffer, got, &sizes) && got == fx.reference,
              "OpusPacketDecoder: 0.75-frame decode matches");
        check(sizes == std::vector<size_t>(PACKET_BYTES / SMALL, SMALL),
              "OpusPacketDecoder: every call fills the buffer");
    }
    {
        const Bytes stream = make_stream(fx, 2, 0, 0);
        OggFeed reference(stream, 0);
        check(reference.finish(PACKET_BYTES), "OggOpusDecoder reference decodes");
        OggFeed feed(stream, 0);
        std::vector<size_t> sizes;
        while (!feed.finished() && sizes.size() < 100) {
            if (feed.step(SMALL) != micro_opus::OGG_OPUS_OK) {
                break;
            }
            if (feed.last_samples() > 0) {
                sizes.push_back(feed.last_samples() * STEREO_SAMPLE_BYTES);
            }
        }
        check(feed.finished() && feed.pcm() == reference.pcm(),
              "OggOpusDecoder: 0.75-frame decode matches");
        check(sizes == std::vector<size_t>(2 * PACKET_BYTES / SMALL, SMALL),
              "OggOpusDecoder: every call with audio fills the buffer");
    }
}

// OpusPacketDecoder: a holding buffer that fails writes and consumes nothing and leaves the packet
// in flight, on its first unit and partway through; passing it again resumes it, matching the
// reference. drop_pending() gives such a packet up instead, keeping the decoder history.
void test_packet_hold_failure(const Fixture& fx) {
    std::printf("OpusPacketDecoder holding buffer failing\n");
    Bytes whole(FRAME_BYTES);
    Bytes half(FRAME_BYTES / 2);
    size_t written = 0;
    size_t consumed = 0;
    {
        micro_opus::OpusPacketDecoder decoder(48000, 2);
        check(prime(decoder, fx), "first packet decodes");
        auto fail_once = [&](const char* label) {
            const size_t pending = decoder.get_pending_bytes();
            micro_opus::OpusPacketResult result = micro_opus::OPUS_PACKET_DECODER_SUCCESS;
            int used = 0;
            {
                const FailAllocations fail(1);
                result = decoder.decode(fx.packet.data(), fx.packet.size(), half.data(),
                                        half.size(), written, consumed);
                used = fail.used();
            }
            const size_t expect_pending = pending > 0 ? pending : PACKET_BYTES;
            check(used == 1 && result == micro_opus::OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED &&
                      written == 0 && consumed == 0 &&
                      decoder.get_pending_bytes() == expect_pending,
                  label);
        };
        Bytes got;
        fail_once("failure on the first unit: nothing written or consumed, packet in flight");
        check(decoder.decode(fx.packet.data(), fx.packet.size(), whole.data(), whole.size(),
                             written, consumed) == micro_opus::OPUS_PACKET_DECODER_SUCCESS &&
                  written == FRAME_BYTES && consumed == 0,
              "the retry resumes the packet");
        got.insert(got.end(), whole.begin(), whole.end());
        fail_once("failure partway through: nothing written or consumed, packet in flight");
        check(decode_split(decoder, fx, half, got) && got == fx.reference,
              "the retried packet matches the reference");
    }
    {
        micro_opus::OpusPacketDecoder decoder(48000, 2);
        check(prime(decoder, fx), "first packet decodes");
        decoder.drop_pending();  // Nothing pending: a no-op
        {
            const FailAllocations fail(1);
            static_cast<void>(decoder.decode(fx.packet.data(), fx.packet.size(), half.data(),
                                             half.size(), written, consumed));
        }
        check(decoder.get_pending_bytes() == PACKET_BYTES, "the failed packet is in flight");
        check(decoder.decode(fx.first.data(), fx.first.size(), whole.data(), whole.size(), written,
                             consumed) == micro_opus::OPUS_PACKET_DECODER_ERROR_INPUT_INVALID,
              "another packet is refused while it is in flight");
        decoder.drop_pending();
        check(decoder.get_pending_bytes() == 0, "drop_pending() leaves nothing pending");
        // Nothing of the dropped packet was decoded, so the next packet decodes as after `first`
        micro_opus::OpusPacketDecoder twin(48000, 2);
        check(prime(twin, fx), "twin decodes the first packet");
        Bytes expected(PACKET_BYTES);
        Bytes got(PACKET_BYTES);
        size_t expected_bytes = 0;
        check(twin.decode(fx.packet.data(), fx.packet.size(), expected.data(), expected.size(),
                          expected_bytes, consumed) == micro_opus::OPUS_PACKET_DECODER_SUCCESS,
              "twin decodes the packet");
        check(decoder.decode(fx.packet.data(), fx.packet.size(), got.data(), got.size(), written,
                             consumed) == micro_opus::OPUS_PACKET_DECODER_SUCCESS &&
                  consumed == fx.packet.size() && written == expected_bytes && got == expected,
              "after drop_pending() the next packet decodes, matching a decoder that skipped it");
    }
}

// Concealment whose drain call needs the holding buffer: 40 ms concealed into one frame leaves a
// frame pending (no holding buffer), then draining it into half a frame fails. That call writes
// nothing and leaves it pending; the retried drain matches a reference.
void test_concealment_drain_failure(const Fixture& fx) {
    std::printf("Concealment drain with the holding buffer failing\n");
    constexpr size_t SPAN = static_cast<size_t>(FRAME_SIZE) * 2;
    size_t written = 0;
    size_t consumed = 0;
    micro_opus::OpusPacketDecoder reference(48000, 2);
    Bytes expected(FRAME_BYTES * 2);
    check(prime(reference, fx) &&
              reference.conceal_loss(expected.data(), expected.size(), SPAN, written) ==
                  micro_opus::OPUS_PACKET_DECODER_SUCCESS &&
              written == expected.size(),
          "reference concealment");

    micro_opus::OpusPacketDecoder decoder(48000, 2);
    Bytes one(FRAME_BYTES);
    Bytes half(FRAME_BYTES / 2);
    Bytes got;
    check(prime(decoder, fx) &&
              decoder.conceal_loss(one.data(), one.size(), SPAN, written) ==
                  micro_opus::OPUS_PACKET_DECODER_SUCCESS &&
              written == FRAME_BYTES && decoder.get_pending_bytes() == FRAME_BYTES,
          "40 ms concealed into one frame: one written, one pending");
    got.insert(got.end(), one.begin(), one.end());
    micro_opus::OpusPacketResult result = micro_opus::OPUS_PACKET_DECODER_SUCCESS;
    int used = 0;
    {
        const FailAllocations fail(1);
        result = decoder.decode(nullptr, 0, half.data(), half.size(), written, consumed);
        used = fail.used();
    }
    check(used == 1 && result == micro_opus::OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED &&
              written == 0 && decoder.get_pending_bytes() == FRAME_BYTES,
          "the failed drain writes nothing and leaves the frame pending");
    for (int guard = 0; decoder.get_pending_bytes() > 0 && guard < 10; ++guard) {
        if (decoder.decode(nullptr, 0, half.data(), half.size(), written, consumed) !=
            micro_opus::OPUS_PACKET_DECODER_SUCCESS) {
            break;
        }
        got.insert(got.end(), half.begin(), half.begin() + static_cast<std::ptrdiff_t>(written));
    }
    check(got == expected, "the retried drain matches the reference");
}

// OggOpusDecoder: a holding buffer that fails on the call that reads a packet and first decodes
// it, and again on a call resuming it, loses no audio, with the packet in the caller's input
// (left unconsumed) or in the demuxer's buffer (input fed in 100-byte chunks)
void test_ogg_hold_failure(const Fixture& fx) {
    std::printf("OggOpusDecoder holding buffer failing\n");
    constexpr size_t HALF = FRAME_BYTES / 2;
    const Bytes stream = make_stream(fx, 3, 0, 0);
    OggFeed reference(stream, 0);
    check(reference.finish(FRAME_BYTES) && reference.pcm().size() == PACKET_BYTES * 3,
          "reference decodes");

    for (const size_t chunk : {static_cast<size_t>(0), static_cast<size_t>(100)}) {
        const bool in_input = chunk == 0;
        std::printf("  packet %s\n", in_input ? "in the input" : "in the demuxer's buffer");
        OggFeed feed(stream, chunk);
        // The first packet in full, one frame per call (no holding buffer)
        check(feed.run(FRAME_BYTES,
                       [&feed] {
                           return feed.pcm().size() == PACKET_BYTES &&
                                  feed.decoder().get_pending_samples() == 0;
                       }),
              "first packet decodes");
        // Steps through half a frame with one failure armed until a call uses it: that call
        // must return ALLOCATION_FAILED with no audio and the packet's units all pending
        auto fail_once = [&](size_t expect_pending, const char* label) {
            micro_opus::OggOpusResult result = micro_opus::OGG_OPUS_OK;
            int used = 0;
            for (int guard = 0; used == 0 && guard < 100; ++guard) {
                const FailAllocations fail(1);
                result = feed.step(HALF);
                used = fail.used();
                if (used == 0 && (result != micro_opus::OGG_OPUS_OK || feed.last_samples() > 0)) {
                    break;  // Decoded audio without needing the holding buffer
                }
            }
            check(used == 1 && result == micro_opus::OGG_OPUS_ALLOCATION_FAILED &&
                      feed.last_samples() == 0 &&
                      feed.decoder().get_pending_samples() == expect_pending,
                  label);
        };
        fail_once(static_cast<size_t>(GROUP) * FRAME_SIZE,
                  "failure on the packet's first decode: no audio, packet in flight");
        if (in_input) {
            // Only the page header before the packet is consumed: the packet's bytes are next
            check(feed.pos() + fx.packet.size() <= stream.size() &&
                      std::equal(fx.packet.begin(), fx.packet.end(),
                                 stream.begin() + static_cast<std::ptrdiff_t>(feed.pos())),
                  "the packet's bytes stay unconsumed");
        }
        check(feed.step(FRAME_BYTES) == micro_opus::OGG_OPUS_OK &&
                  feed.last_samples() == static_cast<size_t>(FRAME_SIZE),
              "the retry resumes the packet");
        fail_once(static_cast<size_t>(GROUP - 1) * FRAME_SIZE,
                  "failure on a resumed packet: no audio, packet in flight");
        check(feed.last_used() == 0, "the failed resume consumes nothing");
        check(feed.finish(HALF), "the rest decodes through half a frame");
        check(feed.pcm() == reference.pcm(), "no audio lost: output matches the reference");
    }
}

// A packet the stream rejects (its granule position goes backwards) is decoded and dropped to keep
// the decoder history. With the holding buffer failing for its first decode and again for that
// discard, the call returns the rejection, nothing of the packet is left in flight, and the
// packets after it decode.
void test_ogg_rejected_packet_discard_failure(const Fixture& fx) {
    std::printf("OggOpusDecoder rejected packet whose discard fails\n");
    const Bytes stream = make_stream(fx, 4, 0, 0, 2);
    OggFeed feed(stream, 0);
    check(feed.run(FRAME_BYTES,
                   [&feed] {
                       return feed.pcm().size() == 2 * PACKET_BYTES &&
                              feed.decoder().get_pending_samples() == 0;
                   }),
          "the first two packets decode");
    micro_opus::OggOpusResult result = micro_opus::OGG_OPUS_OK;
    int used = 0;
    {
        const FailAllocations fail(2);
        result = feed.step(FRAME_BYTES / 2);
        used = fail.used();
    }
    check(used == 2, "the first decode and the discard both needed the holding buffer");
    check(result != micro_opus::OGG_OPUS_OK && result != micro_opus::OGG_OPUS_ALLOCATION_FAILED,
          "the call returns the rejection");
    check(feed.last_samples() == 0 && feed.decoder().get_pending_samples() == 0,
          "nothing of the rejected packet is output or left in flight");
    check(feed.finish(FRAME_BYTES / 2) && feed.pcm().size() == 3 * PACKET_BYTES,
          "the packet after it decodes in full");
}

// OggOpusDecoder with pre-skip and end trimming, through buffers of 1, 1.5 and 3 frames: pre-skip
// leaves part of the buffer free, a unit that doesn't fit it waits for the next call, and the
// trimmed tail is dropped undecoded. None needs the holding buffer, so a reused decoder allocates
// nothing, and the output matches a whole-packet buffer.
void test_ogg_unit_buffers_allocate_nothing(const Fixture& fx) {
    std::printf("OggOpusDecoder pre-skip and end trimming through whole-unit buffers\n");
    constexpr uint16_t SKIP = 312;
    constexpr uint64_t TRIM = 1500;  // More than one frame of the last packet
    constexpr int PACKETS = 3;
    const Bytes stream = make_stream(fx, PACKETS, SKIP, TRIM);
    OggFeed reference(stream, 0);
    check(reference.finish(PACKET_BYTES) &&
              reference.pcm().size() ==
                  (static_cast<size_t>(PACKETS * GROUP * FRAME_SIZE) - SKIP - TRIM) *
                      STEREO_SAMPLE_BYTES,
          "reference decodes, pre-skip and end trimming applied");
    for (const size_t buffer_bytes : {FRAME_BYTES, FRAME_BYTES * 3 / 2, FRAME_BYTES * 3}) {
        OggFeed feed(stream, 0);
        // The first page of audio allocates the decoder state; after that nothing may allocate
        check(feed.run(buffer_bytes, [&feed] { return !feed.pcm().empty(); }),
              "first audio decodes");
        bool finished = false;
        int used = 0;
        {
            const FailAllocations fail(1);
            finished = feed.finish(buffer_bytes);
            used = fail.used();
        }
        check(finished && feed.pcm() == reference.pcm(), "output matches the reference");
        check(used == 0, "no holding buffer allocated");
    }
}

}  // namespace

int main() {
    std::printf("Testing the holding buffer of packets split across calls...\n\n");
    Fixture fx;
    if (!make_fixture(fx)) {
        return 1;
    }
    test_unit_buffers_allocate_nothing(fx);
    test_sub_unit_buffer_fills(fx);
    test_packet_hold_failure(fx);
    test_concealment_drain_failure(fx);
    test_ogg_hold_failure(fx);
    test_ogg_rejected_packet_discard_failure(fx);
    test_ogg_unit_buffers_allocate_nothing(fx);

    if (g_failures > 0) {
        std::printf("\nFAIL: %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("\nPASS: the holding buffer is used only below one unit, and its failures retry\n");
    return 0;
}
