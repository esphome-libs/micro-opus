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
// A call writes whole units (an Opus frame, or a 20 ms part of a 40 or 60 ms SILK frame) and stops
// at the first that doesn't fit the room left, so a buffer of at least one unit never allocates
// the holding buffer: not OpusPacketDecoder, across frame sizes, rates and channel counts, and not
// OggOpusDecoder through pre-skip and end trimming (which drops the rest of a trimmed packet
// undecoded). A buffer smaller than a unit goes through the holding buffer and is filled on every
// call but the one that ends a packet (and for concealment, whose last unit is shorter, the one
// before it). The
// holding buffer grows only in a call that has written nothing, so a failure loses nothing: the
// call writes and consumes nothing of the packet, which stays in flight for a retry (or, on
// OpusPacketDecoder, drop_pending()). That holds for a packet's first unit, partway through, for a
// longer unit than the holding buffer has held, while draining concealment, and in OggOpusDecoder
// with the packet in the input or in the demuxer's buffer. The rest of a packet the stream rejects
// is still decoded, at 48 kHz through the holding buffer even with a 20 ms buffer, to keep the
// decoder history; if that fails, the rest is dropped and the stream goes on. Each packet of a
// test stream has its own length, so one wrongly left in flight in place of the next is an error.
//
// Not built against the hardened small-pseudostack float library: encoding the fixtures needs more
// pseudostack than it has. test_large_output_buffer_float_small covers its unit-at-a-time path.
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

// Decode packet through `buffer`, passing it again until it is consumed and its output is done,
// appending the output to got and each call's byte count to sizes. False on an error.
bool decode_split(micro_opus::OpusPacketDecoder& dec, const Bytes& packet, Bytes& buffer,
                  Bytes& got, std::vector<size_t>* sizes = nullptr) {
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
        if (sizes != nullptr) {
            sizes->push_back(written);
        }
        if (consumed > 0 && dec.get_pending_bytes() == 0) {
            return consumed == packet.size();
        }
    }
    return false;
}

// The packet on audio page p of make_stream(): fx.packet padded by p bytes. Padding leaves the
// audio as it is, but makes each packet's length differ, so the packet decoder refuses one passed
// in place of another (a packet wrongly left in flight shows up as an error).
Bytes stream_packet(const Fixture& fx, int p) {
    Bytes packet(fx.packet);
    const auto padded = static_cast<opus_int32>(fx.packet.size() + static_cast<size_t>(p));
    packet.resize(static_cast<size_t>(padded));
    if (opus_packet_pad(packet.data(), static_cast<opus_int32>(fx.packet.size()), padded) !=
        OPUS_OK) {
        std::printf("ERROR: opus_packet_pad failed\n");
        packet = fx.packet;
    }
    return packet;
}

// An Ogg Opus stream of fx.packet's audio, one packet per page (stream_packet(fx, p) on page p).
// The last page's granule position trims end_trim samples; bad_page, if set, gets a granule
// position that goes backwards.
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
                             static_cast<uint32_t>(p + 2), stream_packet(fx, p)));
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

    // reset() the decoder and feed the stream again from its start
    void restart() {
        this->decoder_.reset();
        this->pcm_.clear();
        this->pos_ = 0;
        this->avail_ = 0;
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
            decoded = decode_split(decoder, fx.packet, buffer, got, &sizes);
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

// A buffer smaller than a unit goes through the holding buffer and is filled on every call but the
// last of each packet: 1000 bytes into a 6-frame packet of 23040 is 23 full calls, then 40 bytes,
// in both decoders. Concealment of 25 ms (a 20 ms unit, then 5 ms) also leaves the call before the
// last short, as its 5 ms unit waits rather than splitting into the room left: 1000, 1000, 1000,
// 840, 960.
void test_sub_unit_buffer_fills(const Fixture& fx) {
    std::printf("Buffers smaller than a unit fill every call but a packet's last\n");
    constexpr size_t SMALL = 1000;
    std::vector<size_t> per_packet(PACKET_BYTES / SMALL, SMALL);
    per_packet.push_back(PACKET_BYTES % SMALL);
    {
        micro_opus::OpusPacketDecoder decoder(48000, 2);
        check(prime(decoder, fx), "first packet decodes");
        Bytes buffer(SMALL);
        Bytes got;
        std::vector<size_t> sizes;
        check(decode_split(decoder, fx.packet, buffer, got, &sizes) && got == fx.reference,
              "OpusPacketDecoder: 1000-byte decode matches");
        check(sizes == per_packet, "OpusPacketDecoder: every call but the last fills the buffer");
    }
    {
        constexpr size_t SPAN = static_cast<size_t>(FRAME_SIZE) * 5 / 4;  // 25 ms
        micro_opus::OpusPacketDecoder reference(48000, 2);
        Bytes expected(SPAN * STEREO_SAMPLE_BYTES);
        size_t written = 0;
        size_t consumed = 0;
        check(prime(reference, fx) &&
                  reference.conceal_loss(expected.data(), expected.size(), SPAN, written) ==
                      micro_opus::OPUS_PACKET_DECODER_SUCCESS &&
                  written == expected.size(),
              "reference concealment");
        micro_opus::OpusPacketDecoder decoder(48000, 2);
        Bytes buffer(SMALL);
        Bytes got;
        std::vector<size_t> sizes;
        bool ok = prime(decoder, fx) &&
                  decoder.conceal_loss(buffer.data(), buffer.size(), SPAN, written) ==
                      micro_opus::OPUS_PACKET_DECODER_SUCCESS;
        for (int guard = 0; ok && guard < 20; ++guard) {
            got.insert(got.end(), buffer.begin(),
                       buffer.begin() + static_cast<std::ptrdiff_t>(written));
            sizes.push_back(written);
            if (decoder.get_pending_bytes() == 0) {
                break;
            }
            ok = decoder.decode(nullptr, 0, buffer.data(), buffer.size(), written, consumed) ==
                 micro_opus::OPUS_PACKET_DECODER_SUCCESS;
        }
        check(ok && got == expected, "concealment through 1000 bytes matches");
        check(sizes == std::vector<size_t>{1000, 1000, 1000, 840, 960},
              "concealment: the 5 ms unit waits for the last call");
    }
    {
        const Bytes stream = make_stream(fx, 2, 0, 0);
        OggFeed reference(stream, 0);
        check(reference.finish(PACKET_BYTES), "OggOpusDecoder reference decodes");
        OggFeed feed(stream, 0);
        // Every call from the first with audio (before it, the headers), so a call that returns
        // no audio partway through counts too
        std::vector<size_t> sizes;
        while (!feed.finished() && sizes.size() < 100) {
            if (feed.step(SMALL) != micro_opus::OGG_OPUS_OK) {
                break;
            }
            if (!sizes.empty() || feed.last_samples() > 0) {
                sizes.push_back(feed.last_samples() * STEREO_SAMPLE_BYTES);
            }
        }
        std::vector<size_t> expected = per_packet;
        expected.insert(expected.end(), per_packet.begin(), per_packet.end());
        check(feed.finished() && feed.pcm() == reference.pcm(),
              "OggOpusDecoder: 1000-byte decode matches");
        check(
            sizes == expected,
            "OggOpusDecoder: every call after the headers but each packet's last fills the buffer");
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
        check(decode_split(decoder, fx.packet, half, got) && got == fx.reference,
              "the retried packet matches the reference");
    }
    {
        micro_opus::OpusPacketDecoder decoder(48000, 2);
        check(prime(decoder, fx), "first packet decodes");
        decoder.drop_pending();  // Nothing pending: a no-op (the twin below shows the history kept)
        check(decoder.get_pending_bytes() == 0, "drop_pending() with nothing pending");
        micro_opus::OpusPacketResult result = micro_opus::OPUS_PACKET_DECODER_SUCCESS;
        {
            const FailAllocations fail(1);
            result = decoder.decode(fx.packet.data(), fx.packet.size(), half.data(), half.size(),
                                    written, consumed);
        }
        check(result == micro_opus::OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED &&
                  decoder.get_pending_bytes() == PACKET_BYTES,
              "the failed packet is in flight");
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
            const Bytes second = stream_packet(fx, 1);
            check(feed.pos() + second.size() <= stream.size() &&
                      std::equal(second.begin(), second.end(),
                                 stream.begin() + static_cast<std::ptrdiff_t>(feed.pos())),
                  "the packet's bytes stay unconsumed");
        } else {
            // The demuxer assembled the packet from the chunks: its page is consumed (a
            // two-packet stream's pages are the same size as this one's first two)
            check(feed.pos() >= make_stream(fx, 2, 0, 0).size(),
                  "the packet is in the demuxer's buffer, its input consumed");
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
    check(result == micro_opus::OGG_OPUS_INPUT_INVALID, "the call returns the rejection");
    check(feed.last_samples() == 0 && feed.decoder().get_pending_samples() == 0,
          "nothing of the rejected packet is output or left in flight");
    check(feed.finish(FRAME_BYTES / 2) && feed.pcm().size() == 3 * PACKET_BYTES,
          "the packet after it decodes in full");
}

// OggOpusDecoder with pre-skip and end trimming, through buffers of 1, 1.5 and 3 frames, with the
// whole stream as input and in 37-byte chunks: pre-skip leaves part of the buffer free, a unit
// that doesn't fit it waits for the next call, and the trimmed tail is dropped undecoded. None
// needs the holding buffer: a decoder reset() after one pass (keeping its state) decodes the
// stream again from its first call allocating nothing, and the output matches a whole-packet
// buffer. The first pass uses a whole-packet buffer, so it can't allocate the holding buffer and
// hide an allocation of the second. Pre-skip covers part of the first packet, or all of it and
// part of the second; the second case also runs through 1000 bytes (the holding buffer), where a
// packet that pre-skip hides must still be decoded in full for the history.
void test_ogg_unit_buffers_allocate_nothing(const Fixture& fx) {
    std::printf("OggOpusDecoder pre-skip and end trimming through whole-unit buffers\n");
    constexpr int PACKETS = 3;
    struct Case {
        uint16_t skip;
        uint64_t trim;
    };
    // More than one frame of the last packet trimmed; pre-skip within the first packet, or past it
    for (const Case c : {Case{312, 1500}, Case{6260, 700}}) {
        std::printf("  pre-skip %u, end trim %u\n", static_cast<unsigned>(c.skip),
                    static_cast<unsigned>(c.trim));
        const Bytes stream = make_stream(fx, PACKETS, c.skip, c.trim);
        OggFeed reference(stream, 0);
        check(reference.finish(PACKET_BYTES) &&
                  reference.pcm().size() ==
                      (static_cast<size_t>(PACKETS * GROUP * FRAME_SIZE) - c.skip - c.trim) *
                          STEREO_SAMPLE_BYTES,
              "reference decodes, pre-skip and end trimming applied");
        for (const size_t chunk : {static_cast<size_t>(0), static_cast<size_t>(37)}) {
            for (const size_t buffer_bytes :
                 {FRAME_BYTES, FRAME_BYTES * 3 / 2, FRAME_BYTES * 3, static_cast<size_t>(1000)}) {
                const bool whole_units = buffer_bytes >= FRAME_BYTES;
                if (!whole_units && c.skip < GROUP * FRAME_SIZE) {
                    continue;
                }
                OggFeed feed(stream, chunk);
                // Allocates the state, and nothing else: a whole-packet buffer needs no holding
                // buffer
                check(feed.finish(PACKET_BYTES), "first pass decodes");
                feed.restart();
                bool finished = false;
                int used = 0;
                {
                    const FailAllocations fail(whole_units ? 1 : 0);
                    finished = feed.finish(buffer_bytes);
                    used = fail.used();
                }
                check(finished && feed.pcm() == reference.pcm(), "output matches the reference");
                check(used == 0, "no holding buffer allocated");
            }
        }
    }
}

// A decoder that already has a holding buffer (from a stream through 1000 bytes, then reset())
// still leaves a unit that doesn't fit the room for the next call when the buffer takes it whole:
// through 1 and 1.5 frames, each call writes what a fresh decoder's does. Also through
// should_stop_filling() directly, with a unit in flight and a buffer of exactly one unit.
void test_reused_holding_buffer(const Fixture& fx) {
    std::printf("A holding buffer left from an earlier stream\n");
    const Bytes stream = make_stream(fx, 3, 312, 1500);
    for (const size_t buffer_bytes : {FRAME_BYTES, FRAME_BYTES * 3 / 2}) {
        OggFeed fresh(stream, 0);
        OggFeed reused(stream, 0);
        check(reused.finish(1000), "a pass through 1000 bytes allocates the holding buffer");
        reused.restart();
        std::vector<size_t> fresh_calls;
        std::vector<size_t> reused_calls;
        for (int guard = 0; guard < 200 && !(fresh.finished() && reused.finished()); ++guard) {
            if (!fresh.finished()) {
                check(fresh.step(buffer_bytes) == micro_opus::OGG_OPUS_OK, "fresh decoder");
                fresh_calls.push_back(fresh.last_samples());
            }
            if (!reused.finished()) {
                check(reused.step(buffer_bytes) == micro_opus::OGG_OPUS_OK, "reused decoder");
                reused_calls.push_back(reused.last_samples());
            }
        }
        check(fresh.finished() && reused.finished() && fresh.pcm() == reused.pcm(),
              "both decode the stream the same");
        check(fresh_calls == reused_calls, "every call writes the same with the holding buffer");
    }

    micro_opus::OpusPacketDecoder decoder(48000, 2);
    check(prime(decoder, fx), "first packet decodes");
    size_t written = 0;
    size_t consumed = 0;
    Bytes small(1000);
    check(decoder.decode(fx.packet.data(), fx.packet.size(), small.data(), small.size(), written,
                         consumed) == micro_opus::OPUS_PACKET_DECODER_SUCCESS,
          "1000 bytes of the first unit, the rest held");
    Bytes rest(FRAME_BYTES - 1000);
    check(decoder.decode(fx.packet.data(), fx.packet.size(), rest.data(), rest.size(), written,
                         consumed) == micro_opus::OPUS_PACKET_DECODER_SUCCESS &&
              written == rest.size() && decoder.get_pending_bytes() == PACKET_BYTES - FRAME_BYTES,
          "the held rest drained: a unit in flight, nothing held");
    check(decoder.should_stop_filling(FRAME_BYTES, 1000),
          "a unit in flight, a buffer of exactly one unit, a holding buffer: stop");
}

// A packet the stream rejects is decoded to its end through a 256-byte scratch, so the holding
// buffer is allocated even with a 20 ms output buffer (here failing, which drops the rest). When
// the discard succeeds, the decoder history is the whole stream's: the packets after it match a
// stream without the bad granule position.
void test_ogg_rejected_packet_discard(const Fixture& fx) {
    std::printf("OggOpusDecoder rejected packet discarded through the holding buffer\n");
    constexpr int PACKETS = 4;
    constexpr int BAD = 2;
    const Bytes good = make_stream(fx, PACKETS, 0, 0);
    const Bytes bad = make_stream(fx, PACKETS, 0, 0, BAD);
    OggFeed reference(good, 0);
    check(reference.finish(PACKET_BYTES), "reference decodes");
    auto through_bad_packet = [](OggFeed& feed) {
        return feed.run(FRAME_BYTES, [&feed] {
            return feed.pcm().size() == BAD * PACKET_BYTES &&
                   feed.decoder().get_pending_samples() == 0;
        });
    };
    {
        OggFeed feed(bad, 0);
        check(through_bad_packet(feed), "the packets before it decode");
        micro_opus::OggOpusResult result = micro_opus::OGG_OPUS_OK;
        int used = 0;
        {
            const FailAllocations fail(1);
            result = feed.step(FRAME_BYTES);
            used = fail.used();
        }
        check(used == 1, "the discard allocates the holding buffer with a 20 ms buffer");
        check(result == micro_opus::OGG_OPUS_INPUT_INVALID,
              "a failed discard still returns the rejection");
        check(feed.last_samples() == 0 && feed.decoder().get_pending_samples() == 0,
              "nothing of it is output or left in flight");
    }
    {
        OggFeed feed(bad, 0);
        check(through_bad_packet(feed), "the packets before it decode");
        const micro_opus::OggOpusResult result = feed.step(FRAME_BYTES);
        check(result == micro_opus::OGG_OPUS_INPUT_INVALID && feed.last_samples() == 0 &&
                  feed.decoder().get_pending_samples() == 0,
              "the rejected packet is discarded");
        check(feed.finish(FRAME_BYTES), "the stream decodes on");
        Bytes expected(reference.pcm().begin(),
                       reference.pcm().begin() + static_cast<std::ptrdiff_t>(BAD * PACKET_BYTES));
        expected.insert(
            expected.end(),
            reference.pcm().begin() + static_cast<std::ptrdiff_t>((BAD + 1) * PACKET_BYTES),
            reference.pcm().end());
        check(feed.pcm() == expected, "the packets after it match a stream that decoded it");
    }
}

// The stream's last packet with nothing of it shown (end trimming or pre-skip covers it all) is
// dropped undecoded, so a holding buffer that fails on its first decode returns no error: the
// stream simply ends. Through half a frame, after the packets before it.
void test_ogg_hidden_last_packet(const Fixture& fx) {
    std::printf("OggOpusDecoder last packet hidden, holding buffer failing\n");
    struct Case {
        const char* name;
        int packets;
        uint16_t pre_skip;
        uint64_t end_trim;
        size_t shown;  // Bytes shown before the last packet
    };
    const Case cases[] = {
        {"end trimming", 3, 0, static_cast<uint64_t>(GROUP) * FRAME_SIZE, 2 * PACKET_BYTES},
        // Pre-skip covering both packets: the first decodes (allocating the state), unshown
        {"pre-skip", 2, static_cast<uint16_t>(2 * GROUP * FRAME_SIZE), 0, 0},
    };
    for (const Case& c : cases) {
        std::printf("  %s\n", c.name);
        const Bytes stream = make_stream(fx, c.packets, c.pre_skip, c.end_trim);
        const size_t shown = c.shown;
        // The last page: a 27-byte header, its lacing values, and the packet
        const size_t last_len = stream_packet(fx, c.packets - 1).size();
        const size_t last_page = stream.size() - (27 + last_len / 255 + 1 + last_len);
        OggFeed feed(stream, 0);
        check(feed.run(FRAME_BYTES,
                       [&feed, last_page] {
                           return feed.pos() >= last_page &&
                                  feed.decoder().get_pending_samples() == 0;
                       }),
              "the packets before it decode");
        check(feed.pcm().size() == shown, "they show what they should");
        micro_opus::OggOpusResult result = micro_opus::OGG_OPUS_OK;
        int used = 0;
        // Two failures armed: the packet's first decode uses one, and nothing decodes after it
        for (int guard = 0; used == 0 && result == micro_opus::OGG_OPUS_OK && guard < 20; ++guard) {
            const FailAllocations fail(2);
            result = feed.step(FRAME_BYTES / 2);
            used = fail.used();
        }
        check(used == 1 && result == micro_opus::OGG_OPUS_OK,
              "the failed holding buffer returns no error, and the rest isn't decoded");
        check(feed.decoder().get_pending_samples() == 0 && feed.pcm().size() == shown,
              "nothing of the packet is output or left in flight");
        check(feed.finish(FRAME_BYTES / 2) && feed.pcm().size() == shown, "the stream ends");
    }
}

// A failed decoder state allocation on the first audio packet (mono/stereo) discards that packet
// before any stream bookkeeping: nothing is left in flight, and pre-skip applies to the packets
// after it, as if the stream started there
void test_ogg_state_failure(const Fixture& fx) {
    std::printf("OggOpusDecoder decoder state failing on the first audio packet\n");
    constexpr int PACKETS = 3;
    constexpr uint16_t SKIP = 312;
    const Bytes stream = make_stream(fx, PACKETS, SKIP, 0);
    OggFeed feed(stream, 0);
    micro_opus::OggOpusResult result = micro_opus::OGG_OPUS_OK;
    int used = 0;
    for (int guard = 0; used == 0 && result == micro_opus::OGG_OPUS_OK && guard < 20; ++guard) {
        const FailAllocations fail(1);
        result = feed.step(PACKET_BYTES);
        used = fail.used();
    }
    check(used == 1 && result == micro_opus::OGG_OPUS_ALLOCATION_FAILED &&
              feed.last_samples() == 0 && feed.decoder().get_pending_samples() == 0,
          "the state fails: no audio, nothing in flight");
    check(
        feed.finish(PACKET_BYTES) &&
            feed.pcm().size() == (static_cast<size_t>((PACKETS - 1) * GROUP * FRAME_SIZE) - SKIP) *
                                     STEREO_SAMPLE_BYTES,
        "pre-skip applies to the packets after it");
}

// Concealment allocates the holding buffer for its first unit before concealing anything: 25 ms
// (20 ms, then 5 ms) into 10 ms needs it for the 20 ms unit. That failing conceals nothing and
// leaves nothing pending, and the retry matches a decoder that never failed.
void test_concealment_first_unit_failure(const Fixture& fx) {
    std::printf("Concealment of a shorter last unit, holding buffer failing\n");
    constexpr size_t SPAN = static_cast<size_t>(FRAME_SIZE) * 5 / 4;
    size_t written = 0;
    size_t consumed = 0;
    micro_opus::OpusPacketDecoder reference(48000, 2);
    Bytes expected(SPAN * STEREO_SAMPLE_BYTES);
    check(prime(reference, fx) &&
              reference.conceal_loss(expected.data(), expected.size(), SPAN, written) ==
                  micro_opus::OPUS_PACKET_DECODER_SUCCESS,
          "reference concealment");

    micro_opus::OpusPacketDecoder decoder(48000, 2);
    check(prime(decoder, fx), "first packet decodes");
    Bytes buffer(FRAME_BYTES / 2);
    micro_opus::OpusPacketResult result = micro_opus::OPUS_PACKET_DECODER_SUCCESS;
    int used = 0;
    {
        const FailAllocations fail(1);
        result = decoder.conceal_loss(buffer.data(), buffer.size(), SPAN, written);
        used = fail.used();
    }
    check(used == 1 && result == micro_opus::OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED &&
              written == 0 && decoder.get_pending_bytes() == 0,
          "the failure conceals nothing and leaves nothing pending");
    Bytes got;
    bool ok = decoder.conceal_loss(buffer.data(), buffer.size(), SPAN, written) ==
              micro_opus::OPUS_PACKET_DECODER_SUCCESS;
    for (int guard = 0; ok && guard < 20; ++guard) {
        got.insert(got.end(), buffer.begin(),
                   buffer.begin() + static_cast<std::ptrdiff_t>(written));
        if (decoder.get_pending_bytes() == 0) {
            break;
        }
        ok = decoder.decode(nullptr, 0, buffer.data(), buffer.size(), written, consumed) ==
             micro_opus::OPUS_PACKET_DECODER_SUCCESS;
    }
    check(ok && got == expected, "the retry matches the reference");
}

// An encoder setup for test_unit_sizes()
struct Config {
    const char* name;
    opus_int32 rate;
    int channels;
    int application;
    int frame_samples;      // Per encoded frame, at rate
    int frames_per_packet;  // Repacketized into one packet
    opus_int32 bitrate;     // 0 for the encoder's default
    bool silk;              // SILK-only (forced), else CELT-only
};

constexpr int FORCE_MODE_REQUEST = 11002;  // OPUS_SET_FORCE_MODE_REQUEST (opus_private.h)
constexpr opus_int32 MODE_SILK_ONLY = 1000;

// Encode `count` packets of config's frames; false on failure or if a packet isn't the mode and
// frame size asked for
bool encode_packets(const Config& config, int count, std::vector<Bytes>& packets) {
    int err = 0;
    OpusEncoder* enc = opus_encoder_create(config.rate, config.channels, config.application, &err);
    if (enc == nullptr || err != OPUS_OK) {
        return false;
    }
    if (config.bitrate > 0) {
        opus_encoder_ctl(enc, OPUS_SET_BITRATE_REQUEST, config.bitrate);
    }
    if (config.silk) {
        opus_encoder_ctl(enc, FORCE_MODE_REQUEST, MODE_SILK_ONLY);
    }
    const auto frame = static_cast<size_t>(config.frame_samples);
    const auto channels = static_cast<size_t>(config.channels);
    std::vector<int16_t> pcm(frame * channels);
    Bytes encoded(4000);
    bool ok = true;
    for (int p = 0; ok && p < count; ++p) {
        OpusRepacketizer* rp = opus_repacketizer_create();
        std::vector<Bytes> frames;
        for (int f = 0; ok && f < config.frames_per_packet; ++f) {
            for (size_t i = 0; i < frame; ++i) {
                const size_t n =
                    (static_cast<size_t>(p * config.frames_per_packet + f)) * frame + i;
                const double t = static_cast<double>(n) / static_cast<double>(config.rate);
                const double v = 6000.0 * std::sin(2.0 * PI * 330.0 * t) +
                                 2000.0 * std::sin(2.0 * PI * 1210.0 * t);
                for (size_t c = 0; c < channels; ++c) {
                    pcm[i * channels + c] = static_cast<int16_t>(v);
                }
            }
            const int len = opus_encode(enc, pcm.data(), config.frame_samples, encoded.data(),
                                        static_cast<opus_int32>(encoded.size()));
            ok = len > 0;
            if (ok) {
                frames.emplace_back(encoded.begin(), encoded.begin() + len);
                ok = opus_repacketizer_cat(rp, frames.back().data(), len) == OPUS_OK;
            }
        }
        Bytes packet(8000);
        const opus_int32 len =
            ok ? opus_repacketizer_out(rp, packet.data(), static_cast<opus_int32>(packet.size()))
               : -1;
        opus_repacketizer_destroy(rp);
        ok = len > 0;
        if (ok) {
            packet.resize(static_cast<size_t>(len));
            const unsigned config_id = static_cast<unsigned>(packet[0]) >> 3U;
            ok = (config.silk ? config_id < 12U : config_id >= 16U) &&
                 opus_packet_get_samples_per_frame(packet.data(), config.rate) ==
                     config.frame_samples &&
                 opus_packet_get_nb_frames(packet.data(), len) == config.frames_per_packet;
            packets.push_back(packet);
        }
    }
    opus_encoder_destroy(enc);
    return ok;
}

// Units across frame sizes, rates and channel counts: 2.5 and 10 ms CELT frames at 48 kHz stereo,
// and 60 ms (16 kHz) and 40 ms (8 kHz) mono SILK frames, decoded in 20 ms parts. Buffers of one
// unit and 1.5 units allocate nothing; 0.75 units goes through the holding buffer. All match a
// whole-packet decode.
void test_unit_sizes() {
    std::printf("Units across frame sizes, rates and channel counts\n");
    const Config configs[] = {
        {"48 kHz stereo CELT 2.5 ms", 48000, 2, OPUS_APPLICATION_RESTRICTED_LOWDELAY, 120, 8, 0,
         false},
        {"48 kHz stereo CELT 10 ms", 48000, 2, OPUS_APPLICATION_RESTRICTED_LOWDELAY, 480, 6, 0,
         false},
        {"16 kHz mono SILK 60 ms", 16000, 1, OPUS_APPLICATION_VOIP, 960, 2, 12000, true},
        {"8 kHz mono SILK 40 ms", 8000, 1, OPUS_APPLICATION_VOIP, 320, 3, 12000, true},
    };
    constexpr int PACKETS = 3;
    for (const Config& config : configs) {
        std::printf("  %s\n", config.name);
        std::vector<Bytes> packets;
        if (!encode_packets(config, PACKETS, packets)) {
            check(false, "encode the packets");
            continue;
        }
        const auto channels = static_cast<uint8_t>(config.channels);
        const auto rate = static_cast<uint32_t>(config.rate);
        const size_t frame_bytes = static_cast<size_t>(config.channels) * sizeof(int16_t);
        const size_t unit_bytes =
            static_cast<size_t>(std::min(config.frame_samples, config.rate / 50)) * frame_bytes;

        // Reference: each packet whole
        Bytes reference;
        {
            micro_opus::OpusPacketDecoder decoder(rate, channels);
            Bytes whole(decoder.get_pcm_format().max_output_bytes());
            for (const Bytes& packet : packets) {
                size_t written = 0;
                size_t consumed = 0;
                if (decoder.decode(packet.data(), packet.size(), whole.data(), whole.size(),
                                   written, consumed) != micro_opus::OPUS_PACKET_DECODER_SUCCESS) {
                    check(false, "reference decode");
                }
                reference.insert(reference.end(), whole.begin(),
                                 whole.begin() + static_cast<std::ptrdiff_t>(written));
            }
        }

        // Buffers of 3/4, 1 and 3/2 units (whole frames)
        for (const size_t quarters :
             {static_cast<size_t>(3), static_cast<size_t>(4), static_cast<size_t>(6)}) {
            const size_t buffer_bytes = (unit_bytes * quarters / 4) / frame_bytes * frame_bytes;
            micro_opus::OpusPacketDecoder decoder(rate, channels);
            Bytes got;
            // The first packet whole, which allocates the state (and no holding buffer)
            Bytes whole(decoder.get_pcm_format().max_output_bytes());
            size_t written = 0;
            size_t consumed = 0;
            bool ok =
                decoder.decode(packets[0].data(), packets[0].size(), whole.data(), whole.size(),
                               written, consumed) == micro_opus::OPUS_PACKET_DECODER_SUCCESS;
            got.insert(got.end(), whole.begin(),
                       whole.begin() + static_cast<std::ptrdiff_t>(written));
            if (quarters < 4) {
                // Below one unit the holding buffer is needed: the first call that would use it
                // fails when its allocation does, writing and consuming nothing
                Bytes buffer(buffer_bytes);
                micro_opus::OpusPacketResult result = micro_opus::OPUS_PACKET_DECODER_SUCCESS;
                int needed = 0;
                {
                    const FailAllocations fail(1);
                    result = decoder.decode(packets[1].data(), packets[1].size(), buffer.data(),
                                            buffer.size(), written, consumed);
                    needed = fail.used();
                }
                check(needed == 1 &&
                          result == micro_opus::OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED &&
                          written == 0 && consumed == 0,
                      "a buffer below one unit uses the holding buffer");
            }
            int used = 0;
            {
                const FailAllocations fail(quarters >= 4 ? 1 : 0);
                Bytes buffer(buffer_bytes);
                for (size_t p = 1; ok && p < packets.size(); ++p) {
                    ok = decode_split(decoder, packets[p], buffer, got);
                }
                used = fail.used();
            }
            check(ok && got == reference, "split decode matches the whole-packet decode");
            if (quarters >= 4) {
                check(used == 0, "a buffer of at least one unit allocates nothing");
            }
        }
    }
}

// 20, 10 and 20 ms single-frame packets from one 48 kHz stereo encoder; false on failure
bool encode_mixed(std::vector<Bytes>& packets) {
    int err = 0;
    OpusEncoder* enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &err);
    if (enc == nullptr || err != OPUS_OK) {
        return false;
    }
    std::vector<int16_t> pcm(static_cast<size_t>(FRAME_SIZE) * 2);
    Bytes encoded(4000);
    int offset = 0;
    for (const int samples : {FRAME_SIZE, FRAME_SIZE / 2, FRAME_SIZE}) {
        for (int i = 0; i < samples; ++i) {
            const double t = static_cast<double>(offset + i) / 48000.0;
            const auto sample = static_cast<int16_t>(8000.0 * std::sin(2.0 * PI * 440.0 * t));
            pcm[static_cast<size_t>(i) * 2] = sample;
            pcm[static_cast<size_t>(i) * 2 + 1] = sample;
        }
        offset += samples;
        const int len = opus_encode(enc, pcm.data(), samples, encoded.data(),
                                    static_cast<opus_int32>(encoded.size()));
        if (len <= 0) {
            break;
        }
        packets.emplace_back(encoded.begin(), encoded.begin() + len);
    }
    opus_encoder_destroy(enc);
    return packets.size() == 3;
}

// The holding buffer grows for a longer unit only in a call that has written nothing: a 10 ms
// packet through 1000 bytes allocates it for 10 ms, then a 20 ms packet needs it larger. That
// growth failing writes and consumes nothing and keeps the packet in flight; the retry matches.
void test_hold_growth_failure() {
    std::printf("Holding buffer growth failing\n");
    std::vector<Bytes> packets;
    if (!encode_mixed(packets)) {
        check(false, "encode the packets");
        return;
    }

    Bytes reference;
    Bytes got;
    Bytes whole(FRAME_BYTES);
    size_t written = 0;
    size_t consumed = 0;
    micro_opus::OpusPacketDecoder ref_decoder(48000, 2);
    for (const Bytes& packet : packets) {
        check(ref_decoder.decode(packet.data(), packet.size(), whole.data(), whole.size(), written,
                                 consumed) == micro_opus::OPUS_PACKET_DECODER_SUCCESS,
              "reference decode");
        reference.insert(reference.end(), whole.begin(),
                         whole.begin() + static_cast<std::ptrdiff_t>(written));
    }

    micro_opus::OpusPacketDecoder decoder(48000, 2);
    bool ok = decoder.decode(packets[0].data(), packets[0].size(), whole.data(), whole.size(),
                             written, consumed) == micro_opus::OPUS_PACKET_DECODER_SUCCESS;
    got.insert(got.end(), whole.begin(), whole.begin() + static_cast<std::ptrdiff_t>(written));
    Bytes buffer(1000);
    ok = ok && decode_split(decoder, packets[1], buffer, got);  // Allocates 10 ms
    check(ok, "the 10 ms packet decodes through 1000 bytes");
    micro_opus::OpusPacketResult result = micro_opus::OPUS_PACKET_DECODER_SUCCESS;
    int used = 0;
    {
        const FailAllocations fail(1);
        result = decoder.decode(packets[2].data(), packets[2].size(), buffer.data(), buffer.size(),
                                written, consumed);
        used = fail.used();
    }
    check(used == 1 && result == micro_opus::OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED &&
              written == 0 && consumed == 0 && decoder.get_pending_bytes() == FRAME_BYTES,
          "growing for 20 ms fails: nothing written or consumed, packet in flight");
    check(decode_split(decoder, packets[2], buffer, got) && got == reference,
          "the retry matches the reference");
}

// OggOpusDecoder: the same growth failing, a 10 ms packet then a 20 ms one through 1000 bytes.
// The call that reads the 20 ms packet returns ALLOCATION_FAILED with no audio and the packet in
// flight, and the rest of the stream matches a whole-packet decode.
void test_ogg_hold_growth_failure() {
    std::printf("OggOpusDecoder holding buffer growth failing\n");
    std::vector<Bytes> packets;
    if (!encode_mixed(packets)) {
        check(false, "encode the packets");
        return;
    }
    // The 10 ms and the 20 ms packet, one per page
    Bytes stream;
    auto append = [&stream](const Bytes& page) {
        stream.insert(stream.end(), page.begin(), page.end());
    };
    append(make_ogg_page(OGG_FLAG_BOS, 0, SERIAL_NUMBER, 0, make_opus_head_family0(2, 0)));
    append(make_ogg_page(0x00, 0, SERIAL_NUMBER, 1, make_opus_tags()));
    append(make_ogg_page(0x00, FRAME_SIZE / 2, SERIAL_NUMBER, 2, packets[1]));
    append(make_ogg_page(OGG_FLAG_EOS, FRAME_SIZE * 3 / 2, SERIAL_NUMBER, 3, packets[2]));

    OggFeed reference(stream, 0);
    check(reference.finish(FRAME_BYTES), "reference decodes");
    constexpr size_t SMALL = 1000;
    OggFeed feed(stream, 0);
    check(feed.run(SMALL,
                   [&feed] {
                       return feed.pcm().size() == FRAME_BYTES / 2 &&
                              feed.decoder().get_pending_samples() == 0;
                   }),
          "the 10 ms packet decodes through 1000 bytes");  // Holding buffer of 10 ms
    micro_opus::OggOpusResult result = micro_opus::OGG_OPUS_OK;
    int used = 0;
    {
        const FailAllocations fail(1);
        result = feed.step(SMALL);
        used = fail.used();
    }
    check(used == 1 && result == micro_opus::OGG_OPUS_ALLOCATION_FAILED &&
              feed.last_samples() == 0 &&
              feed.decoder().get_pending_samples() == static_cast<size_t>(FRAME_SIZE),
          "growing for 20 ms fails: no audio, packet in flight");
    check(feed.finish(SMALL) && feed.pcm() == reference.pcm(), "the retry matches the reference");
}

// should_stop_filling() for a caller filling one buffer with several decode() calls
void test_should_stop_filling(const Fixture& fx) {
    std::printf("should_stop_filling()\n");
    size_t written = 0;
    size_t consumed = 0;
    {
        // Nothing in flight: the next packet's unit is taken to be 20 ms
        micro_opus::OpusPacketDecoder decoder(48000, 2);
        check(prime(decoder, fx), "first packet decodes");
        check(decoder.should_stop_filling(FRAME_BYTES * 2, 1000),
              "nothing in flight, room below 20 ms, buffer of 20 ms or more: stop");
        check(!decoder.should_stop_filling(FRAME_BYTES * 2, FRAME_BYTES),
              "nothing in flight, room of 20 ms: go on");
        check(decoder.should_stop_filling(1000, 1000),
              "nothing in flight, buffer below 20 ms, no holding buffer yet: stop");
        check(decoder.should_stop_filling(FRAME_BYTES * 2, 2), "room below one frame: stop");
    }
    {
        // A unit in flight, nothing held: 5.5 frames writes five, the sixth waits
        micro_opus::OpusPacketDecoder decoder(48000, 2);
        check(prime(decoder, fx), "first packet decodes");
        Bytes buffer(FRAME_BYTES * 11 / 2);
        check(decoder.decode(fx.packet.data(), fx.packet.size(), buffer.data(), buffer.size(),
                             written, consumed) == micro_opus::OPUS_PACKET_DECODER_SUCCESS &&
                  decoder.get_pending_bytes() == FRAME_BYTES,
              "five frames written, one in flight");
        check(decoder.should_stop_filling(buffer.size(), 1000),
              "the unit doesn't fit the room, the buffer takes it whole: stop");
        check(!decoder.should_stop_filling(buffer.size(), FRAME_BYTES), "the unit fits: go on");
    }
    {
        // Held output, then a holding buffer of 20 ms with nothing in flight
        micro_opus::OpusPacketDecoder decoder(48000, 2);
        check(prime(decoder, fx), "first packet decodes");
        Bytes buffer(1000);
        check(decoder.decode(fx.packet.data(), fx.packet.size(), buffer.data(), buffer.size(),
                             written, consumed) == micro_opus::OPUS_PACKET_DECODER_SUCCESS &&
                  written == 1000,
              "1000 bytes of the first unit written, the rest held");
        check(!decoder.should_stop_filling(1000, 4), "held output, room for a frame: go on");
        check(decoder.should_stop_filling(1000, 2), "held output, room below a frame: stop");
        check(!decoder.should_stop_filling(FRAME_BYTES * 2, 1000),
              "held output, buffer of 20 ms or more, room below a unit: go on");
        Bytes got;
        check(decode_split(decoder, fx.packet, buffer, got), "the packet finishes");
        check(!decoder.should_stop_filling(1000, 1000),
              "nothing in flight, buffer below 20 ms, holding buffer of 20 ms: go on");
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
    test_ogg_rejected_packet_discard(fx);
    test_ogg_hidden_last_packet(fx);
    test_ogg_unit_buffers_allocate_nothing(fx);
    test_reused_holding_buffer(fx);
    test_ogg_state_failure(fx);
    test_concealment_first_unit_failure(fx);
    test_unit_sizes();
    test_hold_growth_failure();
    test_ogg_hold_growth_failure();
    test_should_stop_filling(fx);

    if (g_failures > 0) {
        std::printf("\nFAIL: %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("\nPASS: the holding buffer is used only below one unit, and its failures retry\n");
    return 0;
}
