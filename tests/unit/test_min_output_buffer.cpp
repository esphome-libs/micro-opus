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

// The output buffer contract: a caller that passes an output buffer of at least 20 ms on every
// call, and advances its input by bytes_consumed, always gets the audio of a whole-packet decode,
// byte for byte, and the decoders allocate nothing after their state.
//
// The headline test is an application loop with exactly 20 ms of output per call, at every output
// rate (8 to 48 kHz), to mono and stereo output, over streams of 2.5, 5, 10 and 20 ms CELT frames,
// 10 and 20 ms hybrid frames, and 40 and 60 ms SILK frames (decoded in 20 ms parts), most packed
// into 120 ms packets. OggOpusDecoder runs it with no pre-skip, pre-skip within one packet and
// across several, end trimming, and a fully hidden last packet, with the whole stream as input
// (packets decoded straight from it) and in small chunks (packets from the demuxer's buffer).
// Both decoders run it with the allocation hooks (src/test_hooks.h) armed once the decoder state
// exists: after the first audio (OpusPacketDecoder) or the first audio packet (OggOpusDecoder,
// so the calls that window pre-skip are covered too). The hooks catch the decoders' allocator
// (decoder_buffer_alloc()) and libopus' pseudostack, not plain malloc/new or stack buffers.
// The reference is raw libopus, one opus_decode() per packet, windowed by the same pre-skip and
// end trimming rules.
//
// Also: buffers below 20 ms are refused, consuming nothing, also with a packet in flight; a
// packet the stream rejects is decoded to its end, so the packets after it match a stream without
// the rejection (also a 40 or 60 ms SILK packet rejected partway); end trimming inside a 40 or
// 60 ms SILK frame ends the stream, and after reset() another SILK stream decodes as on a fresh
// decoder. Each packet of a test stream has its own length (opus_packet_pad), so a packet wrongly
// taken for the one in flight is refused instead of silently matching.
//
// Built against the fixed- and floating-point libraries.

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
#include <vector>

namespace {

using Bytes = std::vector<uint8_t>;
using micro_opus_test::make_ogg_page;
using micro_opus_test::make_opus_head_family0;
using micro_opus_test::make_opus_tags;
using micro_opus_test::OGG_FLAG_BOS;
using micro_opus_test::OGG_FLAG_EOS;

constexpr uint32_t SERIAL = 0x2020;
constexpr double PI = 3.14159265358979323846;  // M_PI is not standard C++
constexpr size_t MAX_CALLS = 100000;
constexpr uint32_t RATES[] = {8000, 12000, 16000, 24000, 48000};

// opus_private.h, which the public headers don't export
constexpr int FORCE_MODE_REQUEST = 11002;  // OPUS_SET_FORCE_MODE_REQUEST
constexpr opus_int32 MODE_SILK_ONLY = 1000;
constexpr opus_int32 MODE_HYBRID = 1001;
constexpr opus_int32 MODE_CELT_ONLY = 1002;

int g_failures = 0;

void check(bool condition, const char* message) {
    if (!condition) {
        std::printf("  FAIL: %s\n", message);
        ++g_failures;
    }
}

// Arms injected failures for every decoder allocation and every pseudostack allocation for one
// scope, and reports how many were used. Only real allocations use one, so a decode that allocates
// nothing leaves them all armed.
class FailAllocations {
public:
    FailAllocations() {
        micro_opus::test_hooks::fail_decoder_allocations = ARMED;
        micro_opus_fail_scratch_allocations = ARMED;
    }
    ~FailAllocations() {
        micro_opus::test_hooks::fail_decoder_allocations = 0;
        micro_opus_fail_scratch_allocations = 0;
    }
    FailAllocations(const FailAllocations&) = delete;
    FailAllocations& operator=(const FailAllocations&) = delete;
    // Reads the hooks, so not static despite touching no member
    // cppcheck-suppress functionStatic
    int used() const {
        return (ARMED - micro_opus::test_hooks::fail_decoder_allocations) +
               (ARMED - micro_opus_fail_scratch_allocations);
    }

private:
    static constexpr int ARMED = 1000;
};

// ============================================================================
// Encoded streams
// ============================================================================

enum class Mode : uint8_t { CELT, HYBRID, SILK };

struct Config {
    const char* name;
    opus_int32 rate;  // Encoder rate
    int channels;     // Encoded channels
    Mode mode;
    int frame_samples;      // Per frame, at the encoder rate
    int frames_per_packet;  // Repacketized into one packet
    opus_int32 bitrate;
    opus_int32 bandwidth;
};

const Config CONFIGS[] = {
    {"CELT 2.5 ms x 48", 48000, 2, Mode::CELT, 120, 48, 128000, OPUS_BANDWIDTH_FULLBAND},
    {"CELT 5 ms x 4", 48000, 2, Mode::CELT, 240, 4, 96000, OPUS_BANDWIDTH_FULLBAND},
    {"CELT 10 ms x 12", 48000, 1, Mode::CELT, 480, 12, 64000, OPUS_BANDWIDTH_FULLBAND},
    {"CELT 20 ms x 6", 48000, 2, Mode::CELT, 960, 6, 96000, OPUS_BANDWIDTH_FULLBAND},
    {"hybrid 10 ms x 3", 48000, 1, Mode::HYBRID, 480, 3, 24000, OPUS_BANDWIDTH_SUPERWIDEBAND},
    {"hybrid 20 ms x 6", 48000, 2, Mode::HYBRID, 960, 6, 32000, OPUS_BANDWIDTH_SUPERWIDEBAND},
    {"SILK 40 ms x 3", 16000, 1, Mode::SILK, 640, 3, 16000, OPUS_BANDWIDTH_WIDEBAND},
    {"SILK 60 ms x 2", 16000, 2, Mode::SILK, 960, 2, 24000, OPUS_BANDWIDTH_WIDEBAND},
    {"SILK 40 ms, 8 kHz", 8000, 1, Mode::SILK, 320, 1, 12000, OPUS_BANDWIDTH_NARROWBAND},
    {"SILK 60 ms, 8 kHz", 8000, 1, Mode::SILK, 480, 1, 12000, OPUS_BANDWIDTH_NARROWBAND},
};

// A test stream: its packets (each with its own length) and their shared duration
struct Stream {
    const Config* config{nullptr};
    std::vector<Bytes> packets;
    int packet_samples_48k{0};  // Per packet
};

// Whether the packet's TOC is the mode asked for (RFC 6716 3.1: SILK configs 0-11, hybrid 12-15)
bool toc_mode_is(const Bytes& packet, Mode mode) {
    const unsigned config_id = static_cast<unsigned>(packet[0]) >> 3U;
    switch (mode) {
        case Mode::SILK:
            return config_id < 12U;
        case Mode::HYBRID:
            return config_id >= 12U && config_id < 16U;
        case Mode::CELT:
        default:
            return config_id >= 16U;
    }
}

// Encode `count` packets of config's frames, then pad them so no two have the same length.
// Padding leaves the audio as it is. False (with a message) on any failure, or if a packet isn't
// the mode, frame size and frame count asked for.
bool encode_stream(const Config& config, int count, Stream& out) {
    out.config = &config;
    out.packets.clear();
    out.packet_samples_48k =
        config.frame_samples * config.frames_per_packet * (48000 / config.rate);
    int err = 0;
    OpusEncoder* enc = opus_encoder_create(
        config.rate, config.channels,
        config.mode == Mode::CELT ? OPUS_APPLICATION_RESTRICTED_LOWDELAY : OPUS_APPLICATION_AUDIO,
        &err);
    if (enc == nullptr || err != OPUS_OK) {
        std::printf("  ERROR: opus_encoder_create returned %d\n", err);
        return false;
    }
    const opus_int32 mode = config.mode == Mode::SILK     ? MODE_SILK_ONLY
                            : config.mode == Mode::HYBRID ? MODE_HYBRID
                                                          : MODE_CELT_ONLY;
    opus_encoder_ctl(enc, FORCE_MODE_REQUEST, mode);
    opus_encoder_ctl(enc, OPUS_SET_BITRATE_REQUEST, config.bitrate);
    opus_encoder_ctl(enc, OPUS_SET_BANDWIDTH_REQUEST, config.bandwidth);
    opus_encoder_ctl(enc, OPUS_SET_FORCE_CHANNELS_REQUEST,
                     static_cast<opus_int32>(config.channels));
    opus_encoder_ctl(enc, OPUS_SET_VBR_REQUEST, static_cast<opus_int32>(0));

    const auto frame = static_cast<size_t>(config.frame_samples);
    const auto channels = static_cast<size_t>(config.channels);
    std::vector<int16_t> pcm(frame * channels);
    Bytes encoded(4000);
    bool ok = true;
    for (int p = 0; ok && p < count; ++p) {
        OpusRepacketizer* rp = opus_repacketizer_create();
        std::vector<Bytes> frames;  // Kept alive: the repacketizer points into them
        for (int f = 0; ok && f < config.frames_per_packet; ++f) {
            for (size_t i = 0; i < frame; ++i) {
                const size_t n = static_cast<size_t>(p * config.frames_per_packet + f) * frame + i;
                const double t = static_cast<double>(n) / static_cast<double>(config.rate);
                for (size_t c = 0; c < channels; ++c) {
                    // Moderate levels: no soft clipping, so floating point matches too
                    const double v =
                        6000.0 * std::sin(2.0 * PI * (330.0 + 110.0 * static_cast<double>(c)) * t) +
                        2000.0 * std::sin(2.0 * PI * 1210.0 * t);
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
        Bytes packet(16000);
        const opus_int32 len =
            ok ? opus_repacketizer_out(rp, packet.data(), static_cast<opus_int32>(packet.size()))
               : -1;
        opus_repacketizer_destroy(rp);
        ok = len > 0;
        if (ok) {
            packet.resize(static_cast<size_t>(len));
            ok = toc_mode_is(packet, config.mode) &&
                 opus_packet_get_samples_per_frame(packet.data(), config.rate) ==
                     config.frame_samples &&
                 opus_packet_get_nb_frames(packet.data(), len) == config.frames_per_packet;
            out.packets.push_back(packet);
        }
    }
    opus_encoder_destroy(enc);
    if (!ok) {
        std::printf("  ERROR: encoding %s failed or gave other packets\n", config.name);
        return false;
    }

    size_t longest = 0;
    for (const Bytes& packet : out.packets) {
        longest = std::max(longest, packet.size());
    }
    for (size_t p = 0; p < out.packets.size(); ++p) {
        Bytes& packet = out.packets[p];
        const size_t len = packet.size();
        const size_t padded = longest + 1 + p;
        packet.resize(padded);
        if (opus_packet_pad(packet.data(), static_cast<opus_int32>(len),
                            static_cast<opus_int32>(padded)) != OPUS_OK) {
            std::printf("  ERROR: opus_packet_pad failed\n");
            return false;
        }
    }
    return true;
}

// Ogg Opus stream of the packets, one per page. Granule positions count every sample (pre-skip
// included); the last page's is end_trim short. bad_page, if set, gets a granule position that
// goes backwards, which the stream rejects.
Bytes make_ogg(const Stream& stream, uint16_t pre_skip, int end_trim, int bad_page = -1) {
    Bytes ogg;
    auto append = [&ogg](const Bytes& page) { ogg.insert(ogg.end(), page.begin(), page.end()); };
    append(make_ogg_page(
        OGG_FLAG_BOS, 0, SERIAL, 0,
        make_opus_head_family0(static_cast<uint8_t>(stream.config->channels), pre_skip)));
    append(make_ogg_page(0x00, 0, SERIAL, 1, make_opus_tags()));
    const size_t count = stream.packets.size();
    for (size_t p = 0; p < count; ++p) {
        const bool last = p + 1 == count;
        uint64_t granule =
            static_cast<uint64_t>(p + 1) * static_cast<uint64_t>(stream.packet_samples_48k);
        if (last) {
            granule -= static_cast<uint64_t>(end_trim);
        }
        if (static_cast<int>(p) == bad_page) {
            granule = 1;
        }
        append(make_ogg_page(last ? OGG_FLAG_EOS : 0x00, granule, SERIAL,
                             static_cast<uint32_t>(p + 2), stream.packets[p]));
    }
    return ogg;
}

// ============================================================================
// References: raw libopus, one opus_decode() per packet
// ============================================================================

// Each packet decoded whole at rate, to `channels`, in order; empty on failure
Bytes libopus_decode(const std::vector<Bytes>& packets, uint32_t rate, int channels) {
    int err = 0;
    OpusDecoder* dec = opus_decoder_create(static_cast<opus_int32>(rate), channels, &err);
    if (dec == nullptr || err != OPUS_OK) {
        return Bytes{};
    }
    const int max_samples = static_cast<int>(rate / 1000U * 120U);
    std::vector<int16_t> out(static_cast<size_t>(max_samples) * static_cast<size_t>(channels));
    Bytes pcm;
    for (const Bytes& packet : packets) {
        const int n = opus_decode(dec, packet.data(), static_cast<opus_int32>(packet.size()),
                                  out.data(), max_samples, 0);
        if (n <= 0) {
            pcm.clear();
            break;
        }
        const auto* bytes = reinterpret_cast<const uint8_t*>(out.data());
        pcm.insert(pcm.end(), bytes,
                   bytes + static_cast<size_t>(n) * static_cast<size_t>(channels) * 2U);
    }
    opus_decoder_destroy(dec);
    return pcm;
}

// What OggOpusDecoder must output for make_ogg(stream, pre_skip, end_trim) at rate, to channels:
// the whole-packet decode without the first pre_skip samples and with the last packet cut to its
// granule position (both converted to rate as the decoder does)
Bytes ogg_reference(const Stream& stream, uint32_t rate, int channels, uint16_t pre_skip,
                    int end_trim) {
    const Bytes all = libopus_decode(stream.packets, rate, channels);
    const size_t frame_bytes = static_cast<size_t>(channels) * 2U;
    const size_t packet_samples = static_cast<size_t>(stream.packet_samples_48k) * rate / 48000U;
    const size_t last_kept =
        static_cast<size_t>(stream.packet_samples_48k - end_trim) * rate / 48000U;
    const size_t total = (stream.packets.size() - 1) * packet_samples + last_kept;
    const size_t skip = static_cast<size_t>(pre_skip) * rate / 48000U;
    if (all.size() < total * frame_bytes || skip > total) {
        return Bytes{};
    }
    return Bytes(all.begin() + static_cast<std::ptrdiff_t>(skip * frame_bytes),
                 all.begin() + static_cast<std::ptrdiff_t>(total * frame_bytes));
}

// 20 ms of output in bytes
size_t twenty_ms(uint32_t rate, int channels) {
    return static_cast<size_t>(rate / 50U) * static_cast<size_t>(channels) * 2U;
}

// ============================================================================
// Drivers
// ============================================================================

// Feeds an Ogg stream to an OggOpusDecoder like an application: the input grows by `chunk` bytes a
// call (all of it when chunk is 0), each call passes all of the input not yet consumed, and the
// output buffer is buffer_bytes. Checks every call against the contract.
class OggFeed {
public:
    OggFeed(const Bytes& stream, size_t chunk, uint32_t rate, int channels)
        : stream_(stream),
          chunk_(chunk),
          decoder_(true, rate, static_cast<uint8_t>(channels)),
          frame_bytes_(static_cast<size_t>(channels) * 2U) {}

    // One decode() call, appending its PCM; returns its result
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
        this->pcm_.insert(
            this->pcm_.end(), buffer.begin(),
            buffer.begin() + static_cast<std::ptrdiff_t>(this->last_samples_ * frame_bytes_));
        return result;
    }

    // Decodes to the end of the stream with buffer_bytes of output per call, checking that every
    // call succeeds and that a call made with output pending writes some. With arm_hooks, every
    // call after the first audio packet (pre-skip included) runs with the allocation hooks armed,
    // and *allocs counts what they caught. False on an error or a runaway loop.
    bool finish(size_t buffer_bytes, bool arm_hooks = false, int* allocs = nullptr) {
        bool armed = false;
        for (size_t calls = 0; calls < MAX_CALLS; ++calls) {
            if (this->finished()) {
                return true;
            }
            const bool pending = this->decoder_.get_pending_samples() > 0;
            micro_opus::OggOpusResult result = micro_opus::OGG_OPUS_OK;
            if (armed) {
                const FailAllocations fail;
                result = this->step(buffer_bytes);
                if (allocs != nullptr) {
                    *allocs += fail.used();
                }
            } else {
                result = this->step(buffer_bytes);
            }
            if (result != micro_opus::OGG_OPUS_OK) {
                std::printf("  ERROR: decode() returned %d at byte %zu\n", static_cast<int>(result),
                            this->pos_);
                return false;
            }
            if (pending && this->last_samples_ == 0) {
                std::printf("  ERROR: a call with output pending wrote none\n");
                return false;
            }
            if (this->last_used_ == 0 && this->last_samples_ == 0) {
                std::printf("  ERROR: a call made no progress at byte %zu\n", this->pos_);
                return false;
            }
            armed = armed || (arm_hooks && this->audio_started());
        }
        return false;
    }

    // An audio packet was read, so the decoder state exists (pre-skip may still hide everything)
    bool audio_started() const {
        return this->decoder_.get_required_output_buffer_size() > 0;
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
    // Feed another stream from its start, to the same decoder (after its reset())
    void restart(const Bytes& stream) {
        this->stream_ = stream;
        this->pcm_.clear();
        this->pos_ = 0;
        this->avail_ = 0;
    }
    size_t last_used() const {
        return this->last_used_;
    }
    size_t last_samples() const {
        return this->last_samples_;
    }

private:
    Bytes stream_;
    size_t chunk_;
    micro_opus::OggOpusDecoder decoder_;
    size_t frame_bytes_;
    Bytes pcm_;
    size_t pos_{0};
    size_t avail_{0};
    size_t last_used_{0};
    size_t last_samples_{0};
};

// ============================================================================
// Tests
// ============================================================================

// OpusPacketDecoder with exactly 20 ms of output per call, passing each packet until it is
// consumed. Every call writes whole units while the next fits: a 120 ms packet of 48 2.5 ms
// frames takes 6 calls, not 48. Nothing is allocated after the first call.
void test_packet_decoder(const Stream& stream, uint32_t rate, int channels) {
    const Config& config = *stream.config;
    const Bytes reference = libopus_decode(stream.packets, rate, channels);
    check(!reference.empty(), "reference decodes");

    micro_opus::OpusPacketDecoder decoder(rate, static_cast<uint8_t>(channels));
    const size_t buffer_bytes = decoder.get_pcm_format().min_output_bytes();
    check(buffer_bytes == twenty_ms(rate, channels), "min_output_bytes() is 20 ms");
    Bytes buffer(buffer_bytes);
    Bytes got;

    // A unit is a frame of 20 ms or less, or a 20 ms part of a longer SILK frame
    const int frame_48k = config.frame_samples * (48000 / config.rate);
    const int unit_48k = std::min(frame_48k, 960);
    const int units_per_call = 960 / unit_48k;
    const int units = stream.packet_samples_48k / unit_48k;
    const int expected_calls = (units + units_per_call - 1) / units_per_call;

    bool ok = true;
    int allocs = 0;
    bool armed = false;
    for (const Bytes& packet : stream.packets) {
        size_t consumed = 0;
        int calls = 0;
        while (ok && consumed == 0 && calls < 100) {
            size_t written = 0;
            micro_opus::OpusPacketResult result = micro_opus::OPUS_PACKET_DECODER_SUCCESS;
            if (armed) {
                const FailAllocations fail;
                result = decoder.decode(packet.data(), packet.size(), buffer.data(), buffer.size(),
                                        written, consumed);
                allocs += fail.used();
            } else {
                result = decoder.decode(packet.data(), packet.size(), buffer.data(), buffer.size(),
                                        written, consumed);
            }
            armed = true;
            ++calls;
            ok = result == micro_opus::OPUS_PACKET_DECODER_SUCCESS && written > 0 &&
                 written <= buffer_bytes && (consumed == 0 || consumed == packet.size());
            got.insert(got.end(), buffer.begin(),
                       buffer.begin() + static_cast<std::ptrdiff_t>(written));
        }
        ok = ok && decoder.get_pending_bytes() == 0;
        if (ok && calls != expected_calls) {
            std::printf("  ERROR: %d calls for a packet, expected %d\n", calls, expected_calls);
            ok = false;
        }
    }
    check(ok, "every call succeeds, writes, and the packets take the expected calls");
    check(got == reference, "matches a whole-packet decode");
    check(allocs == 0, "nothing allocated after the first call");
}

// Concealment of 125 ms after a packet, through 20 ms: six 20 ms units, then 5 ms, one call each,
// drained with decode(nullptr, 0, ...). Matches one libopus call over the span.
void test_concealment(const Stream& stream, uint32_t rate, int channels) {
    const size_t span = static_cast<size_t>(rate) / 8U;  // 125 ms
    Bytes expected;
    {
        int err = 0;
        OpusDecoder* dec = opus_decoder_create(static_cast<opus_int32>(rate), channels, &err);
        const size_t max_samples = static_cast<size_t>(rate) / 1000U * 125U;
        std::vector<int16_t> out(max_samples * static_cast<size_t>(channels));
        const Bytes& packet = stream.packets[0];
        const bool decoded = dec != nullptr &&
                             opus_decode(dec, packet.data(), static_cast<opus_int32>(packet.size()),
                                         out.data(), static_cast<int>(max_samples), 0) > 0 &&
                             opus_decode(dec, nullptr, 0, out.data(), static_cast<int>(span), 0) ==
                                 static_cast<int>(span);
        if (dec != nullptr) {
            opus_decoder_destroy(dec);
        }
        check(decoded, "reference concealment");
        const auto* bytes = reinterpret_cast<const uint8_t*>(out.data());
        expected.assign(bytes, bytes + span * static_cast<size_t>(channels) * 2U);
    }

    micro_opus::OpusPacketDecoder decoder(rate, static_cast<uint8_t>(channels));
    Bytes buffer(decoder.get_pcm_format().min_output_bytes());
    size_t written = 0;
    size_t consumed = 0;
    bool ok = true;
    while (ok && consumed == 0) {
        ok = decoder.decode(stream.packets[0].data(), stream.packets[0].size(), buffer.data(),
                            buffer.size(), written,
                            consumed) == micro_opus::OPUS_PACKET_DECODER_SUCCESS;
    }
    Bytes got;
    std::vector<size_t> sizes;
    int allocs = 0;
    {
        const FailAllocations fail;
        ok = ok && decoder.conceal_loss(buffer.data(), buffer.size(), span, written) ==
                       micro_opus::OPUS_PACKET_DECODER_SUCCESS;
        for (int guard = 0; ok && guard < 20; ++guard) {
            got.insert(got.end(), buffer.begin(),
                       buffer.begin() + static_cast<std::ptrdiff_t>(written));
            sizes.push_back(written);
            if (decoder.get_pending_bytes() == 0) {
                break;
            }
            ok = decoder.decode(nullptr, 0, buffer.data(), buffer.size(), written, consumed) ==
                     micro_opus::OPUS_PACKET_DECODER_SUCCESS &&
                 consumed == 0;
        }
        allocs = fail.used();
    }
    const size_t unit = buffer.size();
    check(ok && got == expected, "concealment through 20 ms matches one libopus call");
    check(sizes == std::vector<size_t>{unit, unit, unit, unit, unit, unit, unit / 4},
          "concealment: one 20 ms unit per call, then the 5 ms rest");
    check(allocs == 0, "concealment allocates nothing");
}

struct OggCase {
    const char* name;
    uint16_t pre_skip;  // 48 kHz samples
    int end_trim;       // 48 kHz samples
};

// The cases for a stream: pre-skip within the first packet and across two and a half, end
// trimming within the last packet and of all of it. Multiples of 12, exact at every rate.
std::vector<OggCase> ogg_cases(const Stream& stream) {
    const int packet = stream.packet_samples_48k;
    return {
        {"no trimming", 0, 0},
        {"pre-skip within a packet", static_cast<uint16_t>(packet * 3 / 4 / 12 * 12), 0},
        {"pre-skip across packets", static_cast<uint16_t>(packet * 5 / 2 / 12 * 12), 0},
        {"end trimming", 312, packet * 5 / 8 / 12 * 12},
        {"hidden last packet", 0, packet},
    };
}

// OggOpusDecoder with exactly 20 ms of output per call: every case, whole input and 61-byte
// chunks, matching the windowed whole-packet decode, allocating nothing after the first audio
// packet
void test_ogg_decoder(const Stream& stream, uint32_t rate, int channels) {
    for (const OggCase& c : ogg_cases(stream)) {
        const Bytes ogg = make_ogg(stream, c.pre_skip, c.end_trim);
        const Bytes reference = ogg_reference(stream, rate, channels, c.pre_skip, c.end_trim);
        for (const size_t chunk : {static_cast<size_t>(0), static_cast<size_t>(61)}) {
            OggFeed feed(ogg, chunk, rate, channels);
            int allocs = 0;
            const bool finished = feed.finish(twenty_ms(rate, channels), true, &allocs);
            if (!finished || feed.pcm() != reference || allocs != 0) {
                std::printf("  FAIL: %s, %s input: %s\n", c.name, chunk == 0 ? "whole" : "chunked",
                            !finished                 ? "decode failed"
                            : feed.pcm() != reference ? "output differs from the reference"
                                                      : "allocated after the first audio packet");
                ++g_failures;
            }
        }
    }
}

// Larger buffers obey the same rules: 20 ms and one frame, 30 ms and 50 ms, through pre-skip
// within and across packets and end trimming, with the whole stream as input
void test_ogg_other_buffers(const Stream& stream, uint32_t rate, int channels) {
    const size_t frame_bytes = static_cast<size_t>(channels) * 2U;
    const size_t base = twenty_ms(rate, channels);
    for (const OggCase& c : ogg_cases(stream)) {
        const Bytes ogg = make_ogg(stream, c.pre_skip, c.end_trim);
        const Bytes reference = ogg_reference(stream, rate, channels, c.pre_skip, c.end_trim);
        for (const size_t buffer_bytes : {base + frame_bytes, base * 3 / 2, base * 5 / 2}) {
            OggFeed feed(ogg, 0, rate, channels);
            if (!feed.finish(buffer_bytes) || feed.pcm() != reference) {
                std::printf("  FAIL: %s through %zu bytes\n", c.name, buffer_bytes);
                ++g_failures;
            }
        }
    }
}

// The 20 ms application loop over every stream, rate and channel count
void test_twenty_ms_loop(const std::vector<Stream>& streams) {
    std::printf("Exactly 20 ms of output per call\n");
    for (const Stream& stream : streams) {
        for (const uint32_t rate : RATES) {
            for (const int channels : {1, 2}) {
                std::printf("  %s to %u Hz %s\n", stream.config->name, static_cast<unsigned>(rate),
                            channels == 1 ? "mono" : "stereo");
                test_packet_decoder(stream, rate, channels);
                test_concealment(stream, rate, channels);
                test_ogg_decoder(stream, rate, channels);
                if (rate == 48000 || rate == 16000) {
                    test_ogg_other_buffers(stream, rate, channels);
                }
            }
        }
    }
}

// Buffers below 20 ms are refused, consuming nothing: by OpusPacketDecoder's decode() and
// conceal_loss(), also with a packet in flight (which then goes on as if the call never happened),
// and by OggOpusDecoder once audio begins (headers take any buffer), also with a packet in flight
void test_below_twenty_ms(const Stream& stream) {
    std::printf("Output buffers below 20 ms\n");
    const Bytes& packet = stream.packets[0];
    for (const uint32_t rate : RATES) {
        for (const int channels : {1, 2}) {
            const size_t min = twenty_ms(rate, channels);
            const size_t frame_bytes = static_cast<size_t>(channels) * 2U;
            micro_opus::OpusPacketDecoder decoder(rate, static_cast<uint8_t>(channels));
            Bytes small(min - frame_bytes);
            Bytes buffer(min);
            size_t written = 99;
            size_t consumed = 99;
            check(decoder.decode(packet.data(), packet.size(), small.data(), small.size(), written,
                                 consumed) ==
                          micro_opus::OPUS_PACKET_DECODER_ERROR_OUTPUT_BUFFER_TOO_SMALL &&
                      written == 0 && consumed == 0 && decoder.get_pending_bytes() == 0,
                  "decode() below 20 ms: refused, nothing written or consumed");
            written = 99;
            check(decoder.conceal_loss(small.data(), small.size(), rate / 50U, written) ==
                          micro_opus::OPUS_PACKET_DECODER_ERROR_OUTPUT_BUFFER_TOO_SMALL &&
                      written == 0 && decoder.get_pending_bytes() == 0,
                  "conceal_loss() below 20 ms: refused, nothing written");
            // The packet in flight, then refused, then resumed: matches the reference
            Bytes got;
            check(decoder.decode(packet.data(), packet.size(), buffer.data(), buffer.size(),
                                 written, consumed) == micro_opus::OPUS_PACKET_DECODER_SUCCESS &&
                      consumed == 0,
                  "a 120 ms packet through 20 ms is in flight");
            got.insert(got.end(), buffer.begin(),
                       buffer.begin() + static_cast<std::ptrdiff_t>(written));
            const size_t pending = decoder.get_pending_bytes();
            written = 99;
            consumed = 99;
            check(decoder.decode(packet.data(), packet.size(), small.data(), small.size(), written,
                                 consumed) ==
                          micro_opus::OPUS_PACKET_DECODER_ERROR_OUTPUT_BUFFER_TOO_SMALL &&
                      written == 0 && consumed == 0 && decoder.get_pending_bytes() == pending,
                  "below 20 ms with a packet in flight: refused, the packet still in flight");
            for (int guard = 0; consumed == 0 && guard < 20; ++guard) {
                if (decoder.decode(packet.data(), packet.size(), buffer.data(), buffer.size(),
                                   written, consumed) != micro_opus::OPUS_PACKET_DECODER_SUCCESS) {
                    break;
                }
                got.insert(got.end(), buffer.begin(),
                           buffer.begin() + static_cast<std::ptrdiff_t>(written));
            }
            check(got == libopus_decode({packet}, rate, channels),
                  "the refused call changed nothing");
        }
    }

    // OggOpusDecoder, to the stream's own channel count; 20 ms of stereo works for any stream
    for (const uint32_t rate : RATES) {
        const Bytes ogg = make_ogg(stream, 0, 0);
        const int channels = stream.config->channels;
        const size_t min = twenty_ms(rate, channels);
        const size_t frame_bytes = static_cast<size_t>(channels) * 2U;
        OggFeed feed(ogg, 0, rate, channels);
        // The headers through a 2-byte buffer
        bool headers = true;
        for (int guard = 0; headers && !feed.decoder().is_initialized() && guard < 10; ++guard) {
            headers = feed.step(2) == micro_opus::OGG_OPUS_OK;
        }
        check(headers && feed.decoder().is_initialized(), "headers parse through 2 bytes");
        check(feed.step(min - frame_bytes) == micro_opus::OGG_OPUS_OUTPUT_BUFFER_TOO_SMALL &&
                  feed.last_used() == 0 && feed.last_samples() == 0,
              "Ogg: first audio below 20 ms: refused, nothing consumed");
        check(feed.step(min) == micro_opus::OGG_OPUS_OK && feed.last_samples() > 0 &&
                  feed.decoder().get_pending_samples() > 0,
              "Ogg: 20 ms decodes, a packet in flight");
        const size_t pending = feed.decoder().get_pending_samples();
        check(feed.step(min - frame_bytes) == micro_opus::OGG_OPUS_OUTPUT_BUFFER_TOO_SMALL &&
                  feed.last_used() == 0 && feed.last_samples() == 0 &&
                  feed.decoder().get_pending_samples() == pending,
              "Ogg: below 20 ms with a packet in flight: refused, still in flight");
        check(feed.finish(twenty_ms(rate, 2)) &&
                  feed.pcm() == ogg_reference(stream, rate, channels, 0, 0),
              "Ogg: 20 ms of stereo works for any stream, and the output matches");
    }
}

// A packet the stream rejects (its granule position goes backwards) is decoded to its end into
// the output buffer and dropped, so the decoder history is the stream's: the packets after it
// match a stream that showed it. With 20 ms of output, a 40 or 60 ms SILK packet is rejected after
// its first 20 ms part, so the rest of its frame must be decoded too.
void test_rejected_packet(const Stream& stream, uint32_t rate, int channels) {
    constexpr int BAD = 2;
    const Bytes bad = make_ogg(stream, 0, 0, BAD);
    const Bytes all = ogg_reference(stream, rate, channels, 0, 0);
    const size_t packet_bytes = static_cast<size_t>(stream.packet_samples_48k) * rate / 48000U *
                                static_cast<size_t>(channels) * 2U;
    Bytes expected(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(BAD * packet_bytes));
    expected.insert(expected.end(),
                    all.begin() + static_cast<std::ptrdiff_t>((BAD + 1) * packet_bytes), all.end());

    for (const size_t chunk : {static_cast<size_t>(0), static_cast<size_t>(61)}) {
        OggFeed feed(bad, chunk, rate, channels);
        int rejections = 0;
        int allocs = 0;
        bool armed = false;
        bool ok = true;
        for (size_t calls = 0; ok && !feed.finished() && calls < MAX_CALLS; ++calls) {
            micro_opus::OggOpusResult result = micro_opus::OGG_OPUS_OK;
            if (armed) {
                // The rejected packet's rest is decoded into the output buffer, never a scratch one
                const FailAllocations fail;
                result = feed.step(twenty_ms(rate, channels));
                allocs += fail.used();
            } else {
                result = feed.step(twenty_ms(rate, channels));
                armed = feed.audio_started();
            }
            if (result == micro_opus::OGG_OPUS_INPUT_INVALID) {
                ++rejections;
                ok = feed.last_samples() == 0 && feed.decoder().get_pending_samples() == 0;
            } else {
                ok = result == micro_opus::OGG_OPUS_OK;
            }
        }
        check(ok && feed.finished() && rejections == 1,
              "the bad packet is rejected once, leaving nothing in flight, and the stream ends");
        check(allocs == 0, "nothing is allocated after the first audio packet");
        check(feed.pcm() == expected, "the packets after it match the stream's history");
    }
}

// End trimming inside a 40 or 60 ms SILK frame, with 20 ms of output: the stream ends once its
// last visible sample is out (the rest of the frame left undecoded), the next call hits the end of
// the stream, and after reset() another SILK stream decodes as on a fresh decoder
void test_trimmed_silk_end(const Stream& stream, const Stream& next, uint32_t rate, int channels,
                           int keep_48k) {
    // Keep keep_48k samples of the last packet's last 40 or 60 ms frame
    const int frame_48k = stream.config->frame_samples * (48000 / stream.config->rate);
    const int trim = frame_48k - keep_48k;
    const Bytes ogg = make_ogg(stream, 312, trim);
    OggFeed feed(ogg, 0, rate, channels);
    int allocs = 0;
    check(feed.finish(twenty_ms(rate, channels), true, &allocs) &&
              feed.pcm() == ogg_reference(stream, rate, channels, 312, trim) && allocs == 0,
          "the trimmed stream matches, allocating nothing after the first audio packet");
    Bytes buffer(twenty_ms(rate, channels));
    size_t consumed = 99;
    size_t samples = 99;
    check(feed.decoder().decode(nullptr, 0, buffer.data(), buffer.size(), consumed, samples) ==
                  micro_opus::OGG_OPUS_INPUT_INVALID &&
              consumed == 0 && samples == 0,
          "the next call reaches the end of the stream");

    feed.decoder().reset();
    const Bytes next_ogg = make_ogg(next, 0, 0);
    feed.restart(next_ogg);
    check(feed.finish(twenty_ms(rate, channels)) &&
              feed.pcm() == ogg_reference(next, rate, channels, 0, 0),
          "after reset() another SILK stream decodes as on a fresh decoder");
}

}  // namespace

int main() {
    std::printf("Output buffers of at least 20 ms\n\n");
    std::vector<Stream> streams;
    for (const Config& config : CONFIGS) {
        Stream stream;
        if (!encode_stream(config, 5, stream)) {
            std::printf("FAILED: could not encode %s\n", config.name);
            return 1;
        }
        streams.push_back(stream);
    }
    const Stream& silk_40ms_mono = streams[6];
    const Stream& silk_60ms_stereo = streams[7];
    const Stream& silk_60ms_8k = streams[9];

    test_twenty_ms_loop(streams);
    test_below_twenty_ms(silk_40ms_mono);  // 120 ms packets of a mono stream

    std::printf("Rejected packets\n");
    for (const Stream& stream : streams) {
        if (stream.config->mode == Mode::CELT && stream.config->frame_samples != 960) {
            continue;
        }
        std::printf("  %s\n", stream.config->name);
        test_rejected_packet(stream, 48000, 2);
        test_rejected_packet(stream, 16000, 1);
    }

    std::printf("End trimming inside a SILK frame, then reset()\n");
    for (const Stream& stream : streams) {
        if (stream.config->mode != Mode::SILK) {
            continue;
        }
        std::printf("  %s\n", stream.config->name);
        // Keeping 15 ms leaves the frame's later 20 ms parts undecoded in 40 and 60 ms frames;
        // keeping 25 ms leaves one only in a 60 ms frame (a 40 ms frame's two parts both show)
        for (const int keep_48k : {720, 1200}) {
            for (const uint32_t rate : RATES) {
                test_trimmed_silk_end(stream, silk_60ms_8k, rate, 1, keep_48k);
                test_trimmed_silk_end(stream, silk_60ms_stereo, rate, 2, keep_48k);
            }
        }
    }

    if (g_failures > 0) {
        std::printf("\nFAILED: %d check(s)\n", g_failures);
        return 1;
    }
    std::printf("\nAll 20 ms output buffer checks passed\n");
    return 0;
}
