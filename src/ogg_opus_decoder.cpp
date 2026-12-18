// Copyright 2025 Kevin Ahrendt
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

/* Ogg Opus Streaming Decoder Wrapper for ESP-IDF
 * Implementation of OggOpusDecoder class
 */

#include "micro_opus/ogg_opus_decoder.h"

#include "decoder_memory.h"
#include "micro_opus/opus_packet_decoder.h"
#include "opus.h"
#include "opus_header.h"
#include "opus_multistream.h"
#include "pseudostack_limits.h"
#include <micro_ogg/ogg_demuxer.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#else
#include <cstdio>
#include <cstdlib>
// Host compatibility: map heap_caps functions to standard malloc/free
#define HEAP_CAPS_MALLOC(size, caps) malloc(size)
#define HEAP_CAPS_FREE(ptr) free(ptr)
#define MALLOC_CAP_SPIRAM 0
#define MALLOC_CAP_INTERNAL 0
#endif

#include <algorithm>
#include <climits>
#include <cstring>
#include <functional>

namespace micro_opus {

namespace {
// RFC 3533: Invalid/unknown granule position (-1 in two's complement)
constexpr int64_t INVALID_GRANULE_POSITION = -1;

// RFC 6716 Section 2: Valid Opus sample rates
// Opus supports decoding at these rates: 8000, 12000, 16000, 24000, 48000 Hz
constexpr uint32_t OPUS_SAMPLE_RATE_8K = 8000;
constexpr uint32_t OPUS_SAMPLE_RATE_12K = 12000;
constexpr uint32_t OPUS_SAMPLE_RATE_16K = 16000;
constexpr uint32_t OPUS_SAMPLE_RATE_24K = 24000;
constexpr uint32_t OPUS_SAMPLE_RATE_48K = 48000;  // Native Opus rate

// RFC 7845 Section 3: Opus packet sizes
// "Demuxers SHOULD treat audio packets > 61,440 octets as invalid"
// Typical packets at 128kbps/20ms are ~320 bytes, so start small and grow as needed
const size_t MIN_OPUS_PACKET_SIZE = 1024;   // Initial buffer allocation
const size_t MAX_OPUS_PACKET_SIZE = 61440;  // Maximum per RFC 7845

// RFC 7845 Section 5.2: Maximum OpusTags size
// "OpusTags MUST NOT exceed 125,829,120 octets (120 MB)"
// This prevents memory exhaustion attacks
const size_t MAX_OPUS_TAGS_SIZE = 125829120;

// Stack scratch for decoded samples that are dropped (any size >= one frame)
constexpr size_t DISCARD_SCRATCH_BYTES = 256;

// RFC 7845 Section 5.2: Minimum OpusTags size
// Must contain: magic(8) + vendor_length(4) + user_comment_count(4) = 16 bytes
const size_t MIN_OPUS_TAGS_SIZE = 16;

// Translate a raw-packet-decoder result into the Ogg wrapper's result code.
OggOpusResult map_packet_decoder_result(OpusPacketResult result) {
    switch (result) {
        case OPUS_PACKET_DECODER_SUCCESS:
            return OGG_OPUS_OK;
        case OPUS_PACKET_DECODER_ERROR_OUTPUT_BUFFER_TOO_SMALL:
            return OGG_OPUS_OUTPUT_BUFFER_TOO_SMALL;
        case OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED:
            return OGG_OPUS_ALLOCATION_FAILED;
        case OPUS_PACKET_DECODER_ERROR_INPUT_INVALID:
            return OGG_OPUS_INPUT_INVALID;
        // DECODE_FAILED and any unhandled or future result map to a decode error.
        case OPUS_PACKET_DECODER_ERROR_DECODE_FAILED:
        default:
            return OGG_OPUS_DECODE_ERROR;
    }
}

// Decode and drop the rest of the packet in flight, so the decoder history stays that of the whole
// stream. packet is its bytes while units of it are left to decode, else nullptr; the packet
// decoder ignores it once only output is left. Units over 256 bytes (at 48 kHz, every unit but a
// 2.5 ms mono one; at lower rates fewer) go through the holding buffer, even when the caller's
// output buffer never needs it; this runs only for a packet the stream rejects. On an error nothing
// of the packet is left in flight (a failed holding buffer would keep it there).
OpusPacketResult discard_pending(OpusPacketDecoder& packet_decoder, const uint8_t* packet,
                                 size_t packet_len) {
    alignas(int16_t) uint8_t discard[DISCARD_SCRATCH_BYTES];  // Written as int16_t PCM
    while (packet_decoder.get_pending_bytes() > 0) {
        size_t discarded_bytes = 0;
        size_t consumed = 0;
        OpusPacketResult packet_result =
            packet_decoder.decode(packet, packet != nullptr ? packet_len : 0, discard,
                                  sizeof(discard), discarded_bytes, consumed);
        if (packet_result != OPUS_PACKET_DECODER_SUCCESS) {
            packet_decoder.drop_pending();
            return packet_result;
        }
        if (consumed > 0) {
            packet = nullptr;  // Every unit is decoded
        }
        if (discarded_bytes == 0) {
            break;  // No progress is possible; avoid spinning
        }
    }
    return OPUS_PACKET_DECODER_SUCCESS;
}

// Whether p points into [begin, begin + len), comparing unrelated pointers safely
bool points_into(const uint8_t* p, const uint8_t* begin, size_t len) {
    const std::less<const uint8_t*> lt{};
    return begin != nullptr && !lt(p, begin) && lt(p, begin + len);
}
}  // namespace

OggOpusResult OggOpusDecoder::process_packet(const micro_ogg::OggPacket& packet, uint8_t* output,
                                             size_t output_size, size_t& samples_decoded) {
    // Extract packet data
    const uint8_t* packet_data = packet.data;
    size_t packet_len = packet.length;
    int64_t granule_pos = packet.granule_position;
    bool is_bos = packet.is_bos;
    bool is_eos = packet.is_eos;
    bool is_last_on_page = packet.is_last_on_page;

    // Dispatch to state handler
    switch (state_) {
        case STATE_EXPECT_OPUS_HEAD:
            samples_decoded = 0;
            return handle_opus_head_packet(packet_data, packet_len, granule_pos, is_bos,
                                           is_last_on_page);

        case STATE_EXPECT_OPUS_TAGS:
        case STATE_STREAMING_OPUS_TAGS:
            // OpusTags is handled via streaming in decode(), not here
            return OGG_OPUS_INPUT_INVALID;

        case STATE_DECODING:
            return handle_audio_packet(packet_data, packet_len, granule_pos, is_eos,
                                       is_last_on_page, output, output_size, samples_decoded);
    }

    // Unreachable with valid enum, but satisfy compiler
    return OGG_OPUS_INPUT_INVALID;
}

void OggOpusDecoder::update_page_tracking(bool is_last_on_page) {
    packets_on_current_page_++;
    if (is_last_on_page) {
        packets_on_current_page_ = 0;
    }
}

OggOpusResult OggOpusDecoder::validate_granule_position(int64_t granule_pos, size_t decoded_samples,
                                                        bool is_eos, bool is_last_on_page) {
    if (granule_pos > 0) {
        // RFC 7845 Section 4: First audio data page granule position validation
        if (first_audio_page_samples_ == -1 && last_granule_position_ == 0) {
            first_audio_page_samples_ = 0;
        }

        if (first_audio_page_samples_ >= 0) {
            first_audio_page_samples_ += static_cast<int64_t>(decoded_samples);

            if (is_last_on_page) {
                if (!is_eos && granule_pos < first_audio_page_samples_) {
                    return OGG_OPUS_INPUT_INVALID;
                }
                first_audio_page_samples_ = -1;
            }
        }

        // Validate monotonically increasing granule position
        if (last_granule_position_ > 0) {
            if (granule_pos < last_granule_position_) {
                return OGG_OPUS_INPUT_INVALID;
            }
        }
        last_granule_position_ = granule_pos;
    }
    return OGG_OPUS_OK;
}

OggOpusResult OggOpusDecoder::create_opus_decoder(uint8_t output_channels) {
    // A decoder reused after reset() keeps both backends' memory and sets up the one this stream
    // uses in place; it allocates only for a stream that needs more than any before it.
    if (opus_head_->channel_mapping == 0) {
        // Mono/stereo: delegate decoding to the raw-packet decoder. Neither constructing it nor
        // reconfiguring it allocates or fails; the libopus state is (re)initialized lazily on the
        // first decode(), so an allocation failure surfaces on the first audio packet.
        opus_ms_decoder_ = nullptr;
        if (packet_decoder_) {
            packet_decoder_->reset(sample_rate_, output_channels);
        } else {
            packet_decoder_ = std::make_unique<OpusPacketDecoder>(sample_rate_, output_channels);
        }
        packet_decoder_->set_output_gain(opus_head_->output_gain);
    } else {
        // What opus_multistream_decoder_create() does, but into memory kept across reset(). The
        // state size depends on the stream and coupled-stream counts.
        opus_ms_decoder_ = nullptr;
        const opus_int32 state_bytes =
            opus_multistream_decoder_get_size(opus_head_->stream_count, opus_head_->coupled_count);
        if (state_bytes <= 0) {
            return OGG_OPUS_INPUT_INVALID;
        }
        if (!decoder_buffer_ensure(ms_state_, ms_state_capacity_,
                                   static_cast<size_t>(state_bytes))) {
            return OGG_OPUS_ALLOCATION_FAILED;
        }
        OpusMSDecoder* ms_decoder = static_cast<OpusMSDecoder*>(ms_state_);
        if (opus_multistream_decoder_init(ms_decoder, static_cast<opus_int32>(sample_rate_),
                                          output_channels, opus_head_->stream_count,
                                          opus_head_->coupled_count,
                                          opus_head_->channel_mapping_table) != OPUS_OK) {
            // An unsupported sample rate or channel layout
            return OGG_OPUS_INPUT_INVALID;
        }
        opus_ms_decoder_ = ms_decoder;

        if (opus_head_->output_gain != 0) {
            // OPUS_SET_GAIN casts C-style inside the vendored libopus macro (opus_defines.h), which
            // we can't change; silence -Wold-style-cast for just this call.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
            opus_multistream_decoder_ctl(
                opus_ms_decoder_, OPUS_SET_GAIN(static_cast<opus_int32>(opus_head_->output_gain)));
#pragma GCC diagnostic pop
        }
    }
    return OGG_OPUS_OK;
}

OggOpusResult OggOpusDecoder::handle_opus_head_packet(const uint8_t* packet_data, size_t packet_len,
                                                      int64_t granule_pos, bool is_bos,
                                                      bool is_last_on_page) {
    // First packet should be OpusHead and must have BOS flag
    if (!is_bos || !is_opus_head(packet_data, packet_len)) {
        return OGG_OPUS_INPUT_INVALID;
    }

    // RFC 7845 Section 4: First Ogg page MUST contain only the OpusHead packet
    if (has_seen_opus_head_) {
        return OGG_OPUS_INPUT_INVALID;
    }
    has_seen_opus_head_ = true;

    // RFC 7845 Section 4: OpusHead must be alone on page 0
    if (is_last_on_page && packets_on_current_page_ != 0) {
        return OGG_OPUS_INPUT_INVALID;
    }
    update_page_tracking(is_last_on_page);

    // Lazy allocation: allocate OpusHead structure when needed. A kept one (reused after
    // reset()) is cleared: the parse fills only channel_count mapping entries, and a caller that
    // fixes more output channels than the file has reads the rest, which must not come from an
    // earlier stream.
    if (!opus_head_) {
        opus_head_ = std::make_unique<OpusHead>();
    } else {
        *opus_head_ = OpusHead{};
    }

    OpusHeaderResult header_result = parse_opus_head(packet_data, packet_len, *opus_head_);

    if (header_result != OPUS_HEADER_OK) {
        return OGG_OPUS_INPUT_INVALID;
    }

    // Validate granule position for OpusHead page
    if (granule_pos != 0) {
        return OGG_OPUS_INPUT_INVALID;
    }

    // Every mapping family but 0 decodes through the multistream API, even with one or two
    // channels. If the configured pseudostack is too small for it, libopus would overrun the buffer
    // instead of failing, so reject the stream here, before any audio, and keep rejecting it.
    if (opus_head_->channel_mapping != 0 && !MULTISTREAM_DECODE_FITS_PSEUDOSTACK) {
        stream_rejected_ = true;
        return OGG_OPUS_INPUT_INVALID;
    }

    // Determine output channel count: use configured value or file's channel count. The decoder
    // backend is set up later, by decode() once the headers are done (see there).
    output_channels_ = (channels_ != 0) ? channels_ : opus_head_->channel_count;

    state_ = STATE_EXPECT_OPUS_TAGS;
    return OGG_OPUS_OK;
}

OggOpusResult OggOpusDecoder::stream_opus_tags(const uint8_t* input, size_t input_len,
                                               size_t& bytes_consumed) {
    micro_ogg::OggDemuxState parse_state = ogg_demuxer_->get_next_data(input, input_len);
    bytes_consumed = parse_state.bytes_consumed;

    if (parse_state.result == micro_ogg::OGG_NEED_MORE_DATA) {
        return OGG_OPUS_OK;
    }

    if (parse_state.result != micro_ogg::OGG_OK) {
        return handle_demuxer_error(parse_state.result);
    }

    const uint8_t* data = parse_state.packet.data;
    size_t data_len = parse_state.packet.length;

    if (state_ == STATE_EXPECT_OPUS_TAGS) {
        if (has_seen_opus_tags_) {
            return OGG_OPUS_INPUT_INVALID;
        }

        has_seen_opus_tags_ = true;
        opus_tags_magic_len_ = 0;
        state_ = STATE_STREAMING_OPUS_TAGS;
    }

    // Accumulate magic signature bytes if we haven't collected all 8 yet
    if (opus_tags_magic_len_ < 8) {
        size_t needed = 8 - opus_tags_magic_len_;
        size_t copy_len = (data_len < needed) ? data_len : needed;
        memcpy(opus_tags_magic_buf_ + opus_tags_magic_len_, data, copy_len);
        opus_tags_magic_len_ += static_cast<uint8_t>(copy_len);

        // Validate once we have all 8 bytes
        if (opus_tags_magic_len_ == 8) {
            if (!is_opus_tags(opus_tags_magic_buf_, 8)) {
                return OGG_OPUS_INPUT_INVALID;
            }
        }
    }

    // Track accumulated size (RFC 7845 Section 5.2: max 125,829,120 octets)
    opus_tags_accumulated_size_ += data_len;
    if (opus_tags_accumulated_size_ > MAX_OPUS_TAGS_SIZE) {
        return OGG_OPUS_INPUT_INVALID;
    }

    // RFC 7845 Section 4: Granule position must be 0 on all OpusTags pages.
    // Intermediate continuation pages use -1 (INVALID_GRANULE_POSITION) per RFC 3533.
    if (parse_state.packet.is_last_on_page) {
        int64_t gp = parse_state.packet.granule_position;
        if (gp != 0 && gp != INVALID_GRANULE_POSITION) {
            return OGG_OPUS_INPUT_INVALID;
        }
    }

    // Check if we've reached the end of the OpusTags packet
    if (parse_state.packet.is_end_of_packet) {
        // Validate magic was fully received and matched
        if (opus_tags_magic_len_ < 8 || opus_tags_accumulated_size_ < MIN_OPUS_TAGS_SIZE) {
            return OGG_OPUS_INPUT_INVALID;
        }

        // Reset page tracking for audio decoding.
        // OpusTags was the only packet on its page(s), so start fresh.
        packets_on_current_page_ = 0;

        state_ = STATE_DECODING;
    }

    return OGG_OPUS_OK;
}

OggOpusResult OggOpusDecoder::handle_demuxer_error(micro_ogg::OggDemuxResult result) {
    (void)result;  // May be unused when ESP_PLATFORM is defined
#ifndef ESP_PLATFORM
    const char* error_msg = "Unknown error";
    switch (result) {
        case micro_ogg::OGG_INVALID_CAPTURE:
            error_msg = "Invalid Ogg capture pattern";
            break;
        case micro_ogg::OGG_INVALID_VERSION:
            error_msg = "Unsupported Ogg version";
            break;
        case micro_ogg::OGG_CRC_FAILED:
            error_msg = "CRC checksum validation failed";
            break;
        case micro_ogg::OGG_STREAM_SEQUENCE_ERROR:
            error_msg = "Page sequence number mismatch";
            break;
        case micro_ogg::OGG_STREAM_BOS_ERROR:
            error_msg = "BOS flag violation (invalid placement)";
            break;
        case micro_ogg::OGG_STREAM_EOS_ERROR:
            error_msg = "EOS flag violation (EOS with continued packet)";
            break;
        case micro_ogg::OGG_STREAM_SERIAL_MISMATCH:
            error_msg = "Stream serial mismatch (concatenated stream)";
            break;
        case micro_ogg::OGG_STREAM_CONTINUATION_ERROR:
            error_msg = "Continued packet flag inconsistent with previous page";
            break;
        case micro_ogg::OGG_ALLOCATION_FAILED:
            error_msg = "Memory allocation failed";
            break;
        case micro_ogg::OGG_INVALID_MODE_SWITCH:
            error_msg = "Switched between packet and data reads mid-packet";
            break;
        case micro_ogg::OGG_INVALID_INPUT:
            error_msg = "Null input buffer with non-zero length";
            break;
        default:
            break;
    }
    fprintf(stderr, "OggOpusDecoder: Ogg demuxer error (%d): %s\n", result, error_msg);
#endif
    return OGG_OPUS_INPUT_INVALID;
}

OggOpusResult OggOpusDecoder::handle_audio_packet(const uint8_t* packet_data, size_t packet_len,
                                                  int64_t granule_pos, bool is_eos,
                                                  bool is_last_on_page, uint8_t* output,
                                                  size_t output_size, size_t& samples_decoded) {
    // RFC 7845 Section 3: Mark EOS seen
    if (is_eos) {
        eos_seen_ = true;
    }

    // RFC 7845 Section 4.1: MUST treat zero-octet audio data packet as malformed
    if (packet_len == 0) {
        return OGG_OPUS_INPUT_INVALID;
    }

    // RFC 7845 Section 3: Audio data packets SHOULD NOT exceed 61,440 octets
    if (packet_len > MAX_OPUS_PACKET_SIZE) {
        return OGG_OPUS_INPUT_INVALID;
    }

    const size_t frame_bytes = output_channels_ * sizeof(int16_t);

    // Calculate required buffer size for this packet
    int nb_samples = opus_packet_get_nb_samples(packet_data, static_cast<opus_int32>(packet_len),
                                                static_cast<opus_int32>(sample_rate_));
    if (nb_samples > 0) {
        last_required_buffer_bytes_ = static_cast<size_t>(nb_samples) * frame_bytes;
    }

    // Multistream needs a whole-packet buffer: its self-delimited per-stream packets can't be
    // split on frame boundaries through the public libopus API. opus_ms_decoder_ is set only while
    // the stream is multistream (packet_decoder_ may be left idle from an earlier stream).
    if (opus_ms_decoder_ != nullptr) {
        if (nb_samples > 0 && output_size < last_required_buffer_bytes_) {
            return OGG_OPUS_OUTPUT_BUFFER_TOO_SMALL;
        }
        size_t max_samples = output_size / frame_bytes;
        int max_frame_size = static_cast<int>(std::min(max_samples, static_cast<size_t>(INT_MAX)));
        int decoded_samples_int = opus_multistream_decode(
            opus_ms_decoder_, packet_data, static_cast<opus_int32>(packet_len),
            reinterpret_cast<int16_t*>(output), max_frame_size, 0 /* No FEC */);
        if (decoded_samples_int < 0) {
            return OGG_OPUS_DECODE_ERROR;
        }
        size_t decoded = static_cast<size_t>(decoded_samples_int);

        OggOpusResult window_result =
            open_packet_window(decoded, granule_pos, is_eos, is_last_on_page);
        if (window_result != OGG_OPUS_OK) {
            return window_result;
        }
        // Apply the visible range in place
        if (window_lo_ > 0 && window_hi_ > window_lo_) {
            memmove(output, output + window_lo_ * frame_bytes,
                    (window_hi_ - window_lo_) * frame_bytes);
        }
        samples_decoded = (window_hi_ > window_lo_) ? (window_hi_ - window_lo_) : 0;
        window_lo_ = window_hi_ = window_pos_ = 0;
        return OGG_OPUS_OK;
    }

    // Mono/stereo: the packet decoder supports partial output
    if (packet_decoder_ == nullptr) {
        // Unreachable: decode() sets up a backend before reading any audio packet.
        return OGG_OPUS_NOT_INITIALIZED;
    }
    if (nb_samples <= 0) {
        // Malformed packet
        return OGG_OPUS_DECODE_ERROR;
    }
    // Decode the first piece before the stream bookkeeping, so a packet that fails to decode
    // leaves pre-skip and granule tracking as they were
    const size_t usable = (output_size / frame_bytes) * frame_bytes;
    size_t first_piece_bytes = 0;
    size_t consumed = 0;
    OpusPacketResult packet_result = packet_decoder_->decode(packet_data, packet_len, output,
                                                             usable, first_piece_bytes, consumed);
    // An output buffer smaller than the packet's first unit needs the holding buffer. If that
    // fails, nothing is decoded and the packet decoder keeps the packet in flight: keep it in
    // flight here too (below), so the next call retries it and no audio is lost.
    const bool hold_failed = packet_result == OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED &&
                             consumed == 0 && packet_decoder_->get_pending_bytes() > 0;
    if (packet_result != OPUS_PACKET_DECODER_SUCCESS && !hold_failed) {
        return map_packet_decoder_result(packet_result);
    }
    // Units left for later calls are decoded from the packet's bytes (consumed is 0 until all are)
    const uint8_t* units_from = (consumed == 0) ? packet_data : nullptr;
    OggOpusResult window_result =
        open_packet_window(static_cast<size_t>(nb_samples), granule_pos, is_eos, is_last_on_page);
    if (window_result != OGG_OPUS_OK) {
        // Drop the rest of the rejected packet so the next one starts clean (an error drops it
        // undecoded, so the result doesn't matter)
        static_cast<void>(discard_pending(*packet_decoder_, units_from, packet_len));
        return window_result;
    }
    window_pos_ = 0;
    packet_in_flight_ = true;
    flight_needs_packet_ = consumed == 0;
    if (flight_needs_packet_) {
        flight_packet_len_ = packet_len;
        flight_packet_toc_ = packet_data[0];
    }
    if (hold_failed && window_hi_ > 0) {
        // Resumed by the next call, like any packet in flight. A packet with an empty window
        // (window_hi_ 0) needs no decoding at all, so emit_audio() drops it instead.
        return OGG_OPUS_ALLOCATION_FAILED;
    }
    return emit_audio(first_piece_bytes, units_from, packet_len, output, output_size,
                      samples_decoded);
}

OggOpusResult OggOpusDecoder::open_packet_window(size_t packet_samples, int64_t granule_pos,
                                                 bool is_eos, bool is_last_on_page) {
    update_page_tracking(is_last_on_page);

    OggOpusResult granule_result =
        validate_granule_position(granule_pos, packet_samples, is_eos, is_last_on_page);
    if (granule_result != OGG_OPUS_OK) {
        return granule_result;
    }

    // Track cumulative samples on current page (at output sample rate, before any trimming)
    samples_on_current_page_ += packet_samples;

    // RFC 7845 Section 4: End trimming for gapless playback
    // On the last packet of the EOS page, trim excess samples based on granule position delta
    size_t keep_hi = packet_samples;
    if (is_last_on_page && is_eos && granule_pos > 0 && prev_page_granule_position_ > 0) {
        // Calculate expected samples for this entire page based on granule position delta
        // Granule positions are always at 48kHz (RFC 7845)
        int64_t expected_at_48k = granule_pos - prev_page_granule_position_;

        if (expected_at_48k >= 0) {
            // Convert to output sample rate
            // Keep in 64-bit: expected_at_48k derives from an untrusted granule position and
            // can exceed SIZE_MAX on 32-bit targets. Narrowing only the difference below is safe
            // because it is guarded to be < samples_on_current_page_ (a size_t).
            uint64_t expected_samples_on_page =
                (static_cast<uint64_t>(expected_at_48k) * sample_rate_) / OPUS_SAMPLE_RATE_48K;

            // If we decoded more samples on this page than expected, trim from this packet
            if (samples_on_current_page_ > expected_samples_on_page) {
                size_t samples_to_trim =
                    static_cast<size_t>(samples_on_current_page_ - expected_samples_on_page);

                if (samples_to_trim < keep_hi) {
                    keep_hi -= samples_to_trim;
                } else {
                    // Entire packet should be trimmed (encoder shouldn't do this, but handle it)
                    keep_hi = 0;
                }
            }
        }
    }

    // Update page tracking when page ends
    if (is_last_on_page) {
        if (granule_pos > 0) {
            prev_page_granule_position_ = granule_pos;
        }
        samples_on_current_page_ = 0;
    }

    // RFC 7845 Section 4.2: pre-skip, counted on post-trim samples
    size_t keep_lo = 0;
    if (!pre_skip_applied_ && opus_head_->pre_skip > 0) {
        // Validate sample_rate_ is one of the allowed Opus sample rates
        if (sample_rate_ != OPUS_SAMPLE_RATE_8K && sample_rate_ != OPUS_SAMPLE_RATE_12K &&
            sample_rate_ != OPUS_SAMPLE_RATE_16K && sample_rate_ != OPUS_SAMPLE_RATE_24K &&
            sample_rate_ != OPUS_SAMPLE_RATE_48K) {
            return OGG_OPUS_INPUT_INVALID;
        }

        // Convert pre-skip from 48kHz units to current sample rate
        uint64_t pre_skip_at_sample_rate =
            (static_cast<uint64_t>(opus_head_->pre_skip) * static_cast<uint64_t>(sample_rate_)) /
            OPUS_SAMPLE_RATE_48K;

        if (samples_decoded_total_ + keep_hi <= pre_skip_at_sample_rate) {
            // Every sample of this packet is within the pre-skip range
            keep_lo = keep_hi;
        } else if (samples_decoded_total_ < pre_skip_at_sample_rate) {
            // The packet straddles the end of the pre-skip range
            keep_lo = static_cast<size_t>(pre_skip_at_sample_rate - samples_decoded_total_);
            if (keep_lo > keep_hi) {
                return OGG_OPUS_INPUT_INVALID;
            }
            pre_skip_applied_ = true;
        } else {
            pre_skip_applied_ = true;
        }
    }

    samples_decoded_total_ += keep_hi;
    if (is_eos && is_last_on_page && keep_lo >= keep_hi) {
        // Nothing of the stream's last packet is shown, and no later packet needs the decoder
        // history it would leave (eos_seen_ refuses them): an empty window drops what is left of
        // it after the first decode in handle_audio_packet() undecoded
        keep_lo = 0;
        keep_hi = 0;
    }
    window_lo_ = keep_lo;
    window_hi_ = keep_hi;
    return OGG_OPUS_OK;
}

OggOpusResult OggOpusDecoder::emit_audio(size_t first_piece_bytes, const uint8_t* packet,
                                         size_t packet_len, uint8_t* output, size_t output_size,
                                         size_t& samples_decoded) {
    samples_decoded = 0;

    const size_t frame_bytes = output_channels_ * sizeof(int16_t);
    if (output_size < frame_bytes) {
        return OGG_OPUS_OUTPUT_BUFFER_TOO_SMALL;
    }
    const size_t usable = (output_size / frame_bytes) * frame_bytes;

    size_t written = 0;
    size_t pulled_bytes = first_piece_bytes;
    for (;;) {
        // Keep the part inside the visible range; a piece entirely outside it is overwritten by
        // the next pull.
        const size_t piece_lo = window_pos_;
        const size_t piece_hi = piece_lo + pulled_bytes / frame_bytes;
        window_pos_ = piece_hi;
        const size_t keep_lo = std::max(piece_lo, window_lo_);
        const size_t keep_hi = std::min(piece_hi, window_hi_);
        if (keep_hi > keep_lo) {
            if (keep_lo > piece_lo) {
                memmove(output + written, output + written + (keep_lo - piece_lo) * frame_bytes,
                        (keep_hi - keep_lo) * frame_bytes);
            }
            written += (keep_hi - keep_lo) * frame_bytes;
        }

        if (usable - written < frame_bytes || packet_decoder_->get_pending_bytes() == 0 ||
            window_pos_ >= window_hi_) {
            break;  // The buffer is full, the packet is spent, or the rest is trimmed (below)
        }
        if (written > 0 && packet_decoder_->should_stop_filling(usable, usable - written)) {
            // The next unit doesn't fit the room left, and the next call can take it whole or the
            // holding buffer would have to grow: leave it for the next call. So a buffer of at
            // least 20 ms never needs the holding buffer, and it grows only in a call with no
            // output yet.
            break;
        }
        pulled_bytes = 0;
        size_t consumed = 0;
        OpusPacketResult packet_result =
            packet_decoder_->decode(packet, packet != nullptr ? packet_len : 0, output + written,
                                    usable - written, pulled_bytes, consumed);
        if (packet_result == OPUS_PACKET_DECODER_ERROR_INPUT_INVALID && consumed == 0 &&
            packet_decoder_->get_pending_bytes() > 0) {
            // Defensive: decode() checks the packet's length and TOC before passing it, so the
            // packet decoder doesn't refuse it. If it did, the refusal comes on this call's first
            // pull, before any output: keep the packet in flight and consume nothing.
            return OGG_OPUS_INPUT_INVALID;
        }
        if (packet_result == OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED && consumed == 0 &&
            packet_decoder_->get_pending_bytes() > 0) {
            // The holding buffer failed. Only a pull into a buffer with no output yet needs it
            // (written is 0), and the packet decoder decoded nothing and keeps the packet in
            // flight: keep it in flight here too, consuming nothing, so the next call retries it.
            return OGG_OPUS_ALLOCATION_FAILED;
        }
        if (packet_result != OPUS_PACKET_DECODER_SUCCESS) {
            packet_in_flight_ = false;
            flight_needs_packet_ = false;
            return map_packet_decoder_result(packet_result);
        }
        if (consumed > 0) {
            packet = nullptr;  // Every unit is decoded; the rest needs no input
            flight_needs_packet_ = false;
        }
        if (pulled_bytes == 0) {
            break;  // No progress is possible; avoid spinning
        }
    }

    // Past the visible range, what is left of the packet is end trimming: open_packet_window()
    // shortens the range only for the last packet of the EOS page (to 0 when pre-skip and end
    // trimming leave nothing of it visible). Drop that tail undecoded, so packet_in_flight_ agrees
    // with get_pending_samples(). Nothing needs the decoder history after it: eos_seen_ refuses
    // any later packet, and reset() clears the history for a new stream. So past the first decode
    // of the packet (in handle_audio_packet(), before the window is known), the tail costs no
    // decoding and no holding buffer, which can't fail and lose the visible samples of this call.
    // With nothing pending, the flight flags are cleared below.
    if (window_pos_ >= window_hi_) {
        packet_decoder_->drop_pending();
    }

    packet_in_flight_ = packet_decoder_->get_pending_bytes() > 0;
    if (!packet_in_flight_) {
        flight_needs_packet_ = false;
    }
    samples_decoded = written / frame_bytes;
    return OGG_OPUS_OK;
}

size_t OggOpusDecoder::get_pending_samples() const {
    if (!packet_in_flight_ || !packet_decoder_) {
        return 0;
    }
    const size_t frame_bytes = output_channels_ * sizeof(int16_t);
    if (frame_bytes == 0) {
        return 0;
    }
    const size_t undecoded = packet_decoder_->get_pending_bytes() / frame_bytes;
    const size_t piece_hi = window_pos_ + undecoded;
    const size_t keep_lo = std::max(window_pos_, window_lo_);
    const size_t keep_hi = std::min(piece_hi, window_hi_);
    return (keep_hi > keep_lo) ? (keep_hi - keep_lo) : 0;
}

OggOpusDecoder::OggOpusDecoder(bool enable_crc, uint32_t sample_rate, uint8_t channels)
    : ogg_demuxer_(nullptr),
      opus_head_(nullptr),
      sample_rate_(sample_rate),
      enable_crc_(enable_crc),
      channels_(channels) {
    // Lazy allocation: all resources allocated on first decode() call
    // Constructor guaranteed to succeed
    // Note: sample_rate validation happens at decoder creation time in processPacket()
}

OggOpusDecoder::~OggOpusDecoder() {
    // opus_ms_decoder_ points into ms_state_, which create_opus_decoder() allocated itself
    opus_ms_decoder_ = nullptr;
    decoder_buffer_free(ms_state_);
    ms_state_ = nullptr;

    // packet_decoder_, ogg_demuxer_, and opus_head_ are automatically cleaned up by unique_ptr
}

void OggOpusDecoder::reset() {
    // Keep every allocation: the demuxer's buffers, OpusHead, the raw-packet decoder and the
    // multistream state. The next OpusHead sets up the backend it needs in that memory, growing
    // it only if the new stream needs more. Destroying the decoder is what frees memory.
    if (packet_decoder_) {
        packet_decoder_->reset();
    }

    // The multistream state is re-initialized from the next OpusHead; until then neither backend
    // is active.
    opus_ms_decoder_ = nullptr;
    backend_ready_ = false;
    stream_rejected_ = false;

    if (ogg_demuxer_) {
        ogg_demuxer_->reset();
    }

    state_ = STATE_EXPECT_OPUS_HEAD;
    // Note: sample_rate_ and channels_ are NOT reset - they are configuration values
    output_channels_ = 0;  // Will be set after next OpusHead parsing
    samples_decoded_total_ = 0;
    pre_skip_applied_ = false;
    last_granule_position_ = 0;
    prev_page_granule_position_ = 0;
    samples_on_current_page_ = 0;
    last_required_buffer_bytes_ = 0;
    has_seen_opus_head_ = false;
    has_seen_opus_tags_ = false;
    opus_tags_magic_len_ = 0;
    opus_tags_accumulated_size_ = 0;
    packets_on_current_page_ = 0;
    first_audio_page_samples_ = -1;  // -1 = not yet on first audio page
    eos_seen_ = false;
    packet_in_flight_ = false;
    flight_needs_packet_ = false;
    flight_in_input_ = false;
    flight_packet_ = nullptr;
    flight_packet_len_ = 0;
    flight_packet_toc_ = 0;
    window_lo_ = 0;
    window_hi_ = 0;
    window_pos_ = 0;
}

uint32_t OggOpusDecoder::get_sample_rate() const {
    return (state_ == STATE_DECODING) ? sample_rate_ : 0;
}

uint8_t OggOpusDecoder::get_channels() const {
    return output_channels_;
}

// Constant-returning public accessors, instance methods by API design (mirroring get_channels());
// callers are downstream consumers, so cppcheck sees them as static-able and uncalled in-repo.
// cppcheck-suppress[functionStatic,unusedFunction]
uint8_t OggOpusDecoder::get_bit_depth() const {
    return 16;  // Opus decoder always outputs 16-bit samples
}

// cppcheck-suppress[functionStatic,unusedFunction]
uint8_t OggOpusDecoder::get_bytes_per_sample() const {
    return 2;  // sizeof(int16_t)
}

uint16_t OggOpusDecoder::get_pre_skip() const {
    // Only return valid pre-skip after OpusHead has been parsed
    return (state_ == STATE_DECODING && opus_head_) ? opus_head_->pre_skip : 0;
}

// Public API accessor; callers are downstream consumers.
// cppcheck-suppress unusedFunction
int16_t OggOpusDecoder::get_output_gain() const {
    // Only return valid output gain after OpusHead has been parsed
    return (state_ == STATE_DECODING && opus_head_) ? opus_head_->output_gain : 0;
}

size_t OggOpusDecoder::get_required_output_buffer_size() const {
    return last_required_buffer_bytes_;
}

#ifdef MICRO_OGG_DEMUXER_DEBUG
// Debug-only introspection hook (gated on MICRO_OGG_DEMUXER_DEBUG).
// cppcheck-suppress unusedFunction
void OggOpusDecoder::get_demuxer_debug_state(int& state, bool& assembling, bool& skipping,
                                             size_t& packet_size, size_t& body_consumed,
                                             uint8_t& seg_index, uint8_t& seg_count) const {
    if (ogg_demuxer_) {
        ogg_demuxer_->get_debug_state(state, assembling, skipping, packet_size, body_consumed,
                                      seg_index, seg_count);
    } else {
        state = -1;
        assembling = false;
        skipping = false;
        packet_size = 0;
        body_consumed = 0;
        seg_index = 0;
        seg_count = 0;
    }
}
#endif  // MICRO_OGG_DEMUXER_DEBUG

bool OggOpusDecoder::is_initialized() const {
    return state_ == STATE_DECODING;
}

OggOpusResult OggOpusDecoder::decode(const uint8_t* input, size_t input_len, uint8_t* output,
                                     size_t output_size, size_t& bytes_consumed,
                                     size_t& samples_decoded) {
    // Clear before any early return so callers never see stale counts
    bytes_consumed = 0;
    samples_decoded = 0;

    // A stream rejected at its OpusHead stays rejected until reset(), consuming nothing, so a
    // caller that retries on errors stops at once instead of reading the rest of the stream
    if (stream_rejected_) {
        return OGG_OPUS_INPUT_INVALID;
    }

    // Validate input pointer (null with no bytes drains pending output that needs no input)
    if (!input && input_len > 0) {
        return OGG_OPUS_INPUT_INVALID;
    }

    // Validate output buffer only when decoding audio (not during header parsing)
    if (state_ == STATE_DECODING) {
        if (!output) {
            return OGG_OPUS_INPUT_INVALID;
        }
        if (output_size < static_cast<size_t>(output_channels_) * sizeof(int16_t)) {
            return OGG_OPUS_OUTPUT_BUFFER_TOO_SMALL;
        }
        // libopus allocates its pseudostack on the first call on a thread that needs it. Check it
        // here, before any input is read or a packet in flight is resumed, so a failure consumes
        // nothing and the next call retries (pseudostack_alloc_check.patch). A packet in flight
        // with only held output left is copied out without it.
        const bool hold_only = packet_in_flight_ && !flight_needs_packet_;
        if (!hold_only && opus_ensure_pseudostack() != OPUS_OK) {
            return OGG_OPUS_ALLOCATION_FAILED;
        }
    }

    // Pending output goes out before another packet is read
    if (packet_in_flight_) {
        const uint8_t* packet = nullptr;
        if (flight_needs_packet_) {
            if (!flight_in_input_) {
                packet = flight_packet_;
            } else if (input != nullptr && input_len >= flight_packet_len_ &&
                       input[0] == flight_packet_toc_) {
                packet = input;  // The packet's bytes, left unconsumed at the start of the input
            } else {
                // Not the packet's bytes: refused, consuming nothing, the packet still in flight
                return OGG_OPUS_INPUT_INVALID;
            }
        }
        OggOpusResult result =
            emit_audio(0, packet, flight_packet_len_, output, output_size, samples_decoded);
        if (flight_in_input_ && !flight_needs_packet_) {
            // Decoded, or dropped with an error: consume the packet's bytes at last
            bytes_consumed = flight_packet_len_;
            flight_in_input_ = false;
        }
        return result;
    }

    // RFC 7845 Section 3: Enforce end of stream validation
    // "There MUST NOT be any more pages in an Opus logical bitstream after a page marked 'end of
    // stream'." This is a codec-specific requirement (Opus), not a container requirement (Ogg
    // general).
    if (eos_seen_) {
        return OGG_OPUS_INPUT_INVALID;
    }

    // Set up the decoder backend once the headers are parsed, before the demuxer reads the first
    // audio packet. A multistream allocation failure then consumes no input, so the next call
    // retries it and loses nothing.
    if (state_ == STATE_DECODING && !backend_ready_) {
        OggOpusResult decoder_result = create_opus_decoder(output_channels_);
        if (decoder_result != OGG_OPUS_OK) {
            return decoder_result;
        }
        backend_ready_ = true;
    }

    // Lazy allocation: create demuxer on first use
    if (!ogg_demuxer_) {
        // RFC 7845 Section 3: Typical Opus packets are ~320 bytes
        // Maximum packet size is 61,440 octets per RFC 7845
        micro_ogg::OggDemuxerConfig ogg_config;
        ogg_config.min_buffer_size = MIN_OPUS_PACKET_SIZE;
        ogg_config.max_buffer_size = MAX_OPUS_PACKET_SIZE;
        ogg_config.enable_crc = enable_crc_;

#ifdef ESP_PLATFORM
        // Use preference-aware allocators on ESP32 (configurable via Kconfig)
        struct AllocFns {
            static void* alloc_fn(size_t size) {
#if defined(CONFIG_OPUS_OGG_DECODER_PREFER_PSRAM)
                return heap_caps_malloc_prefer(size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                               MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#elif defined(CONFIG_OPUS_OGG_DECODER_PREFER_INTERNAL)
                return heap_caps_malloc_prefer(size, 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT,
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#elif defined(CONFIG_OPUS_OGG_DECODER_PSRAM_ONLY)
                return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#elif defined(CONFIG_OPUS_OGG_DECODER_INTERNAL_ONLY)
                return heap_caps_malloc(size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#else
                // Default: prefer PSRAM with fallback to internal RAM
                return heap_caps_malloc_prefer(size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                               MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#endif
            }
            static void* realloc_fn(void* ptr, size_t size) {
#if defined(CONFIG_OPUS_OGG_DECODER_PREFER_PSRAM)
                return heap_caps_realloc_prefer(ptr, size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                                MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#elif defined(CONFIG_OPUS_OGG_DECODER_PREFER_INTERNAL)
                return heap_caps_realloc_prefer(ptr, size, 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT,
                                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#elif defined(CONFIG_OPUS_OGG_DECODER_PSRAM_ONLY)
                return heap_caps_realloc(ptr, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#elif defined(CONFIG_OPUS_OGG_DECODER_INTERNAL_ONLY)
                return heap_caps_realloc(ptr, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#else
                // Default: prefer PSRAM with fallback to internal RAM
                return heap_caps_realloc_prefer(ptr, size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                                MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#endif
            }
            static void free_fn(void* ptr) {
                heap_caps_free(ptr);
            }
        };
        ogg_config.alloc = AllocFns::alloc_fn;
        ogg_config.realloc = AllocFns::realloc_fn;
        ogg_config.free = AllocFns::free_fn;
#endif

        ogg_demuxer_ = std::make_unique<micro_ogg::OggDemuxer>(ogg_config);
    }

    // Stream through OpusTags using get_next_data() to avoid buffering
    if (state_ == STATE_EXPECT_OPUS_TAGS || state_ == STATE_STREAMING_OPUS_TAGS) {
        return stream_opus_tags(input, input_len, bytes_consumed);
    }

    // Get next packet from demuxer
    micro_ogg::OggDemuxState parse_state = ogg_demuxer_->get_next_packet(input, input_len);
    bytes_consumed = parse_state.bytes_consumed;

    // Handle demuxer results
    if (parse_state.result == micro_ogg::OGG_NEED_MORE_DATA) {
        return OGG_OPUS_OK;
    }

    if (parse_state.result == micro_ogg::OGG_PACKET_SKIPPED) {
        return OGG_OPUS_OK;
    }

    if (parse_state.result == micro_ogg::OGG_OK) {
        // We have a complete packet - process it
        OggOpusResult result =
            process_packet(parse_state.packet, output, output_size, samples_decoded);
        if (packet_in_flight_ && flight_needs_packet_) {
            // Units are left for later calls, decoded from the packet's bytes, never a copy
            const micro_ogg::OggPacket& packet = parse_state.packet;
            if (points_into(packet.data, input, input_len)) {
                // Zero copy: the packet ends where the demuxer stopped consuming
                // (handle_zero_copy_return()). Leave it unconsumed, so the caller passes it again
                // at the start of the next input.
                if (packet.data + packet.length != input + bytes_consumed) {
                    // Unreachable (handle_zero_copy_return() never returns such a packet). The
                    // input after the packet couldn't stay unconsumed with it, so drop the packet,
                    // its output in this call included, rather than lose those bytes.
                    packet_decoder_->drop_pending();
                    packet_in_flight_ = false;
                    flight_needs_packet_ = false;
                    samples_decoded = 0;
                    return OGG_OPUS_DECODE_ERROR;
                }
                bytes_consumed -= packet.length;
                flight_in_input_ = true;
                flight_packet_ = nullptr;
            } else {
                flight_packet_ = packet.data;  // In the demuxer's buffer
            }
        }
        return result;
    }

    // Demuxer encountered error
    return handle_demuxer_error(parse_state.result);
}

#ifdef MICRO_OGG_DEMUXER_DEBUG
void OggOpusDecoder::get_demuxer_stats(size_t& zero_copy_count, size_t& buffered_count) const {
    if (ogg_demuxer_) {
        ogg_demuxer_->get_stats(zero_copy_count, buffered_count);
    } else {
        zero_copy_count = 0;
        buffered_count = 0;
    }
}

void OggOpusDecoder::get_buffer_stats(size_t& current_capacity, size_t& max_capacity) const {
    if (ogg_demuxer_) {
        ogg_demuxer_->get_buffer_stats(current_capacity, max_capacity);
    } else {
        current_capacity = 0;
        max_capacity = 0;
    }
}
#endif  // MICRO_OGG_DEMUXER_DEBUG

}  // namespace micro_opus
