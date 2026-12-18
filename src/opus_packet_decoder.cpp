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

/* Raw Opus Packet Decoder
 * Implementation of OpusPacketDecoder class
 */

#include "micro_opus/opus_packet_decoder.h"

#include "decoder_memory.h"
#include "opus.h"
#include "pseudostack_limits.h"

#include <algorithm>
#include <climits>
#include <cstring>

namespace micro_opus {

namespace {

// RFC 6716 3.2.5: at most 48 frames per packet
constexpr int MAX_FRAMES_PER_PACKET = 48;

// libopus conceals only multiples of 2.5 ms (400 per second), the shortest Opus frame.
// conceal_loss() works in 20 ms units (OpusPacketDecoder::UNITS_PER_SECOND).
constexpr uint32_t OPUS_QUANTA_PER_SECOND = 400U;

}  // namespace

// ============================================================================
// Lifecycle
// ============================================================================

OpusPacketDecoder::OpusPacketDecoder(uint32_t sample_rate, uint8_t channels) {
    this->pcm_format_.sample_rate_ = sample_rate;
    this->pcm_format_.num_channels_ = channels;
}

OpusPacketDecoder::~OpusPacketDecoder() {
    // opus_decoder_ points into decoder_state_, which ensure_decoder() allocated itself
    this->opus_decoder_ = nullptr;
    decoder_buffer_free(this->decoder_state_);
    this->decoder_state_ = nullptr;
    decoder_buffer_free(this->hold_);
    this->hold_ = nullptr;
}

void OpusPacketDecoder::reset() {
    if (this->opus_decoder_ != nullptr) {
        opus_decoder_ctl(this->opus_decoder_, OPUS_RESET_STATE);
    }
    this->required_output_bytes_ = 0;
    this->drop_pending();
}

void OpusPacketDecoder::reset(uint32_t sample_rate, uint8_t channels) {
    this->pcm_format_.sample_rate_ = sample_rate;
    this->pcm_format_.num_channels_ = channels;
    // The next decode() initializes the libopus state for the new format, in the existing
    // allocation when it is large enough. Initializing also clears the inter-packet history.
    this->opus_decoder_ = nullptr;
    this->required_output_bytes_ = 0;
    this->drop_pending();
}

void OpusPacketDecoder::drop_pending() {
    this->packet_len_ = 0;
    this->hold_pos_ = 0;
    this->hold_end_ = 0;
    this->unit_out_bytes_ = 0;
    this->plc_frame_samples_ = 0;
    this->plc_last_samples_ = 0;
    this->unit_count_ = 0;
    this->next_unit_ = 0;
    this->parts_per_frame_ = 1;
    this->packet_toc_ = 0;
    this->is_plc_ = false;
}

bool OpusPacketDecoder::ensure_hold(size_t needed) {
    // Contents are not kept: hold_ only grows when empty
    void* raw = this->hold_;
    const bool ok = decoder_buffer_ensure(raw, this->hold_capacity_, needed);
    this->hold_ = static_cast<uint8_t*>(raw);
    return ok;
}

// ============================================================================
// Output Buffer Helpers
// ============================================================================

bool OpusPacketDecoder::should_stop_filling(size_t buffer_bytes, size_t room_bytes) const {
    if (room_bytes < this->output_frame_bytes()) {
        return true;  // decode() would refuse it
    }
    if (this->hold_pos_ != this->hold_end_) {
        return false;  // Held output goes into any room
    }
    // With no packet in flight the next packet's first unit is unknown: assume the largest, 20 ms
    const bool in_flight = this->next_unit_ < this->unit_count_;
    const size_t unit_bytes = in_flight ? this->next_unit_bytes() : this->max_unit_bytes();
    // A unit is held in a holding buffer of a full unit, so a shorter last concealment unit
    // needs unit_out_bytes_, not its own size
    const size_t hold_bytes = in_flight ? this->unit_out_bytes_ : this->max_unit_bytes();
    return room_bytes < unit_bytes &&
           (buffer_bytes >= unit_bytes || this->hold_capacity_ < hold_bytes);
}

size_t OpusPacketDecoder::get_pending_bytes() const {
    size_t pending = this->hold_end_ - this->hold_pos_;
    if (this->next_unit_ < this->unit_count_) {
        pending +=
            static_cast<size_t>(this->unit_count_ - this->next_unit_) * this->unit_out_bytes_;
        if (this->is_plc_) {
            // The last concealment unit may be shorter than the others
            pending -=
                (this->plc_frame_samples_ - this->plc_last_samples_) * this->output_frame_bytes();
        }
    }
    return pending;
}

// ============================================================================
// Configuration
// ============================================================================

void OpusPacketDecoder::set_output_gain(int16_t output_gain) {
    this->output_gain_ = output_gain;
    // Apply now if the decoder already exists; otherwise ensure_decoder() applies it on creation.
    if (this->opus_decoder_ != nullptr) {
        // OPUS_SET_GAIN casts C-style inside the vendored libopus macro (opus_defines.h), which we
        // can't change; silence -Wold-style-cast for just this call.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
        opus_decoder_ctl(this->opus_decoder_, OPUS_SET_GAIN(static_cast<opus_int32>(output_gain)));
#pragma GCC diagnostic pop
    }
}

// ============================================================================
// Core Decoding API
// ============================================================================

OpusPacketResult OpusPacketDecoder::decode(const uint8_t* input, size_t input_len, uint8_t* output,
                                           size_t output_size_bytes, size_t& bytes_written,
                                           size_t& bytes_consumed) {
    bytes_written = 0;
    bytes_consumed = 0;

    if (output == nullptr) {
        return OPUS_PACKET_DECODER_ERROR_INPUT_INVALID;
    }

    const size_t bytes_per_frame = this->output_frame_bytes();
    if (bytes_per_frame == 0) {
        // Zero channels; let ensure_decoder() report it
        return this->ensure_decoder();
    }
    if (output_size_bytes < bytes_per_frame) {
        return OPUS_PACKET_DECODER_ERROR_OUTPUT_BUFFER_TOO_SMALL;
    }
    const size_t usable = (output_size_bytes / bytes_per_frame) * bytes_per_frame;

    OpusPacketResult init_result = this->ensure_decoder();
    if (init_result < 0) {
        return init_result;
    }
    // libopus allocates its pseudostack on the first call on a thread that needs it; a failure
    // here leaves the input and any packet in flight as they were, for the next call to retry.
    // Output already in hold_, with no units left to decode, is only copied, so it needs none.
    const bool hold_only = this->get_pending_bytes() > 0 && this->next_unit_ >= this->unit_count_;
    if (!hold_only && opus_ensure_pseudostack() != OPUS_OK) {
        return OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED;
    }

    // Pending output goes out first. Units of the packet in flight are decoded from the caller's
    // packet, passed again; the holding buffer and concealment need no input, so it is ignored.
    if (this->get_pending_bytes() > 0) {
        const bool units_left = !this->is_plc_ && this->next_unit_ < this->unit_count_;
        if (!units_left) {
            return this->emit(nullptr, 0, output, usable, bytes_written);
        }
        // The same packet as before (it may have moved): its length and TOC must match
        if (input == nullptr || input_len != this->packet_len_ || input[0] != this->packet_toc_) {
            return OPUS_PACKET_DECODER_ERROR_INPUT_INVALID;
        }
        return this->emit_packet(input, input_len, output, usable, bytes_written, bytes_consumed);
    }

    if (input == nullptr || input_len == 0) {
        return OPUS_PACKET_DECODER_ERROR_INPUT_INVALID;
    }
    this->is_plc_ = false;
    this->plc_frame_samples_ = 0;
    this->plc_last_samples_ = 0;

    int nb_samples =
        opus_packet_get_nb_samples(input, static_cast<opus_int32>(input_len),
                                   static_cast<opus_int32>(this->pcm_format_.sample_rate()));
    if (nb_samples > 0) {
        this->required_output_bytes_ = static_cast<size_t>(nb_samples) * bytes_per_frame;
    }

    // Fast path: the whole packet fits, so decode it in one call with no split. Taken only
    // when the pseudostack has room for a whole-packet decode (pseudostack_limits.h); otherwise the
    // partial path below decodes each unit straight from the input into the caller's buffer, with
    // no hold_.
    if (WHOLE_PACKET_DECODE_FITS_PSEUDOSTACK && nb_samples > 0 &&
        usable >= this->required_output_bytes_) {
        int max_frame_size =
            static_cast<int>(std::min(usable / bytes_per_frame, static_cast<size_t>(INT_MAX)));
        int decoded = opus_decode(this->opus_decoder_, input, static_cast<opus_int32>(input_len),
                                  reinterpret_cast<int16_t*>(output), max_frame_size, 0);
        // Decoded or rejected, the packet is done with. The room was checked above, so any
        // libopus error, OPUS_BUFFER_TOO_SMALL included, is the packet's.
        bytes_consumed = input_len;
        if (decoded < 0) {
            return OPUS_PACKET_DECODER_ERROR_DECODE_FAILED;
        }
        bytes_written = static_cast<size_t>(decoded) * bytes_per_frame;
        return OPUS_PACKET_DECODER_SUCCESS;
    }

    // Partial path: decode the packet one unit at a time: an Opus frame, or a 20 ms part of a 40 or
    // 60 ms SILK frame (opus_decode_single_frame_part.patch). Each unit that fits the space left
    // goes straight into output, and the call stops at the first that doesn't; only a unit larger
    // than the whole buffer is decoded into hold_. Units left for later calls are decoded from the
    // packet the caller passes again, so it is never copied.
    if (nb_samples <= 0) {
        bytes_consumed = input_len;  // A malformed packet is dropped
        return OPUS_PACKET_DECODER_ERROR_DECODE_FAILED;
    }
    const unsigned char* frames[MAX_FRAMES_PER_PACKET];
    opus_int16 frame_sizes[MAX_FRAMES_PER_PACKET];
    unsigned char toc = 0;
    int count = opus_packet_parse(input, static_cast<opus_int32>(input_len), &toc, frames,
                                  frame_sizes, nullptr);
    if (count <= 0) {
        bytes_consumed = input_len;
        return OPUS_PACKET_DECODER_ERROR_DECODE_FAILED;
    }
    // Every frame of a packet shares its TOC, so it splits into the same number of parts
    const int parts = opus_decode_single_frame_parts(toc);
    this->parts_per_frame_ = static_cast<uint8_t>(parts);
    this->unit_count_ = static_cast<uint16_t>(count * parts);
    this->next_unit_ = 0;
    this->unit_out_bytes_ =
        (static_cast<size_t>(nb_samples) / static_cast<size_t>(this->unit_count_)) *
        bytes_per_frame;

    this->packet_len_ = input_len;
    this->packet_toc_ = input[0];
    return this->emit_packet(input, input_len, output, usable, bytes_written, bytes_consumed);
}

OpusPacketResult OpusPacketDecoder::emit_packet(const uint8_t* packet, size_t packet_len,
                                                uint8_t* output, size_t usable,
                                                size_t& bytes_written, size_t& bytes_consumed) {
    const OpusPacketResult result = this->emit(packet, packet_len, output, usable, bytes_written);
    // The packet is done with once every unit is decoded (the last may wait in hold_), or once a
    // decode error dropped it (emit() clears the units). A holding buffer that failed keeps them.
    if (this->next_unit_ >= this->unit_count_) {
        bytes_consumed = packet_len;
    }
    return result;
}

OpusPacketResult OpusPacketDecoder::conceal_loss(uint8_t* output, size_t output_size_bytes,
                                                 size_t frame_size_samples, size_t& bytes_written) {
    bytes_written = 0;

    if (output == nullptr || frame_size_samples == 0) {
        return OPUS_PACKET_DECODER_ERROR_INPUT_INVALID;
    }

    const size_t bytes_per_frame = this->output_frame_bytes();
    if (bytes_per_frame == 0) {
        return this->ensure_decoder();
    }
    if (output_size_bytes < bytes_per_frame) {
        return OPUS_PACKET_DECODER_ERROR_OUTPUT_BUFFER_TOO_SMALL;
    }
    const size_t usable = (output_size_bytes / bytes_per_frame) * bytes_per_frame;

    OpusPacketResult init_result = this->ensure_decoder();
    if (init_result < 0) {
        return init_result;
    }
    // libopus allocates its pseudostack on the first call on a thread that needs it; a failure
    // here conceals nothing and leaves any packet in flight as it was, for the next call to retry
    if (opus_ensure_pseudostack() != OPUS_OK) {
        return OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED;
    }

    if (this->get_pending_bytes() > 0) {
        return OPUS_PACKET_DECODER_ERROR_INPUT_INVALID;
    }

    // Conceal in 20 ms units, like a multi-frame packet, with any remainder as a shorter last
    // unit. One opus_decode() call for the whole span would size its scratch for all of it (a
    // 120 ms stereo float copy is ~46 KB of pseudostack). libopus conceals in the same steps
    // internally (at most 20 ms, in order, the remainder last) and applies no soft clipping to
    // concealment, so the PCM is identical. A span that isn't a multiple of 2.5 ms is refused
    // here: chunked, it would fail only at its last unit, after audio was already output.
    const uint32_t rate = this->pcm_format_.sample_rate();
    const size_t unit_samples = rate / UNITS_PER_SECOND;
    // Ceiling division that can't wrap, so a huge span still fails the limit check
    const size_t units =
        frame_size_samples / unit_samples + ((frame_size_samples % unit_samples != 0) ? 1U : 0U);
    if (frame_size_samples % (rate / OPUS_QUANTA_PER_SECOND) != 0 || units > UINT16_MAX) {
        return OPUS_PACKET_DECODER_ERROR_INPUT_INVALID;
    }

    // The units that fit go straight to the output, and the call stops at the first that doesn't.
    // Only a buffer smaller than the first unit (frame_samples, also when it is the only one) needs
    // hold_. emit() would leave the span in flight if hold_ failed there, but allocate it here
    // instead, so the failure conceals nothing and leaves nothing pending, like the ones above.
    const size_t frame_samples = std::min(frame_size_samples, unit_samples);
    const size_t last_samples = frame_size_samples - (units - 1) * frame_samples;
    const size_t first_unit_bytes = frame_samples * bytes_per_frame;
    if (usable < first_unit_bytes && !this->ensure_hold(first_unit_bytes)) {
        return OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED;
    }

    this->required_output_bytes_ = frame_size_samples * bytes_per_frame;
    this->is_plc_ = true;
    this->plc_frame_samples_ = frame_samples;
    this->plc_last_samples_ = last_samples;
    this->unit_count_ = static_cast<uint16_t>(units);
    this->next_unit_ = 0;
    this->parts_per_frame_ = 1;
    this->unit_out_bytes_ = this->plc_frame_samples_ * bytes_per_frame;
    this->packet_len_ = 0;

    return this->emit(nullptr, 0, output, usable, bytes_written);
}

OpusPacketResult OpusPacketDecoder::emit(const uint8_t* packet, size_t packet_len, uint8_t* output,
                                         size_t usable, size_t& bytes_written) {
    const size_t bytes_per_frame = this->output_frame_bytes();

    for (;;) {
        if (this->hold_pos_ < this->hold_end_) {
            size_t take = std::min(this->hold_end_ - this->hold_pos_, usable - bytes_written);
            std::memcpy(output + bytes_written, this->hold_ + this->hold_pos_, take);
            this->hold_pos_ += take;
            bytes_written += take;
            if (this->hold_pos_ == this->hold_end_) {
                this->hold_pos_ = 0;
                this->hold_end_ = 0;
            }
        }

        const size_t room = usable - bytes_written;
        if (room < bytes_per_frame || this->next_unit_ >= this->unit_count_) {
            if (this->next_unit_ >= this->unit_count_ && this->hold_end_ == 0) {
                this->unit_count_ = 0;
                this->next_unit_ = 0;
                this->packet_len_ = 0;
                this->packet_toc_ = 0;
            }
            return OPUS_PACKET_DECODER_SUCCESS;
        }

        size_t samples_written = 0;
        if (room >= this->next_unit_bytes()) {
            // The unit fits: decode straight into the caller's buffer.
            const OpusPacketResult result =
                this->decode_one_unit(packet, packet_len, output + bytes_written,
                                      room / bytes_per_frame, samples_written);
            if (result < 0) {
                bytes_written = 0;
                this->drop_pending();
                return result;
            }
            bytes_written += samples_written * bytes_per_frame;
        } else if (bytes_written > 0 && this->should_stop_filling(usable, room)) {
            // The unit doesn't fit the room left, and either the next call's buffer can take it
            // whole or hold_ would have to grow: leave the room unused (see should_stop_filling())
            return OPUS_PACKET_DECODER_SUCCESS;
        } else {
            // The unit doesn't fit and the buffer is smaller than it: decode into hold_, and the
            // top of the loop copies out what fits. hold_ is sized for a full unit, so it is reused
            // for every unit of the packet. It grows only in a call that has written nothing yet
            // (should_stop_filling() ends any other first).
            if (!this->ensure_hold(this->unit_out_bytes_)) {
                // Nothing was decoded in this call (bytes_written is 0), so nothing is lost: the
                // packet stays in flight, and the same call can be retried
                return OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED;
            }
            const OpusPacketResult result =
                this->decode_one_unit(packet, packet_len, this->hold_,
                                      this->hold_capacity_ / bytes_per_frame, samples_written);
            if (result < 0) {
                bytes_written = 0;
                this->drop_pending();
                return result;
            }
            this->hold_pos_ = 0;
            this->hold_end_ = samples_written * bytes_per_frame;
        }
        ++this->next_unit_;
    }
}

OpusPacketResult OpusPacketDecoder::decode_one_unit(const uint8_t* packet, size_t packet_len,
                                                    uint8_t* dest, size_t dest_samples,
                                                    size_t& samples_written) {
    samples_written = 0;
    if (dest_samples > static_cast<size_t>(INT_MAX)) {
        dest_samples = static_cast<size_t>(INT_MAX);
    }

    int decoded = 0;
    if (this->is_plc_) {
        const size_t unit = (this->next_unit_ + 1U == this->unit_count_) ? this->plc_last_samples_
                                                                         : this->plc_frame_samples_;
        decoded = opus_decode(this->opus_decoder_, nullptr, 0, reinterpret_cast<int16_t*>(dest),
                              static_cast<int>(std::min(dest_samples, unit)), 0);
    } else {
        // libopus decodes a multi-frame packet as a run of single frames sharing one TOC, so
        // decoding them one at a time with that TOC yields identical PCM.
        const unsigned char* frames[MAX_FRAMES_PER_PACKET];
        opus_int16 frame_sizes[MAX_FRAMES_PER_PACKET];
        unsigned char toc = 0;
        int count = opus_packet_parse(packet, static_cast<opus_int32>(packet_len), &toc, frames,
                                      frame_sizes, nullptr);
        const int parts = this->parts_per_frame_;
        const int frame = this->next_unit_ / parts;
        const int part = this->next_unit_ % parts;
        if (count <= 0 || frame >= count) {
            return OPUS_PACKET_DECODER_ERROR_DECODE_FAILED;
        }
        if (parts > 1) {
            // A 20 ms part of a 40 or 60 ms SILK frame (opus_decode_single_frame_part.patch)
            decoded = opus_decode_single_frame_part(
                this->opus_decoder_, toc, frames[frame],
                static_cast<opus_int32>(frame_sizes[frame]), part == 0 ? 1 : 0,
                reinterpret_cast<int16_t*>(dest), static_cast<int>(dest_samples));
        } else if (count == 1) {
            // A single-frame packet: decode as is
            decoded =
                opus_decode(this->opus_decoder_, packet, static_cast<opus_int32>(packet_len),
                            reinterpret_cast<int16_t*>(dest), static_cast<int>(dest_samples), 0);
        } else {
            // One frame with the packet's TOC (opus_decode_single_frame.patch); reads only
            decoded = opus_decode_single_frame(this->opus_decoder_, toc, frames[frame],
                                               static_cast<opus_int32>(frame_sizes[frame]),
                                               reinterpret_cast<int16_t*>(dest),
                                               static_cast<int>(dest_samples));
        }
    }

    // dest always has room for the unit (emit() checks), so any libopus error,
    // OPUS_BUFFER_TOO_SMALL included, is the packet's: it is dropped (OUTPUT_BUFFER_TOO_SMALL keeps
    // a packet, so it would contradict the consumed packet)
    if (decoded < 0) {
        return OPUS_PACKET_DECODER_ERROR_DECODE_FAILED;
    }
    samples_written = static_cast<size_t>(decoded);
    return OPUS_PACKET_DECODER_SUCCESS;
}

// ============================================================================
// Decode Pipeline
// ============================================================================

OpusPacketResult OpusPacketDecoder::ensure_decoder() {
    if (this->opus_decoder_ != nullptr) {
        return OPUS_PACKET_DECODER_SUCCESS;
    }

    // What opus_decoder_create() does, but with an allocation that outlives reset(): the state
    // is sized for the channel count, and kept (re-initialized in place) while it is big enough.
    const int channels = static_cast<int>(this->pcm_format_.num_channels());
    const int state_bytes = opus_decoder_get_size(channels);
    if (state_bytes <= 0) {
        // Not 1 or 2 channels
        return OPUS_PACKET_DECODER_ERROR_INPUT_INVALID;
    }
    if (!decoder_buffer_ensure(this->decoder_state_, this->decoder_state_capacity_,
                               static_cast<size_t>(state_bytes))) {
        return OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED;
    }
    OpusDecoder* decoder = static_cast<OpusDecoder*>(this->decoder_state_);
    if (opus_decoder_init(decoder, static_cast<opus_int32>(this->pcm_format_.sample_rate()),
                          channels) != OPUS_OK) {
        // An unsupported sample rate (the channel count passed above)
        return OPUS_PACKET_DECODER_ERROR_INPUT_INVALID;
    }
    this->opus_decoder_ = decoder;

    // Apply any gain set before initialization (e.g. a forwarded OpusHead output_gain).
    // Unity gain (0) is the libopus default, so skip the ctl.
    if (this->output_gain_ != 0) {
        // OPUS_SET_GAIN casts C-style inside the vendored libopus macro (opus_defines.h), which we
        // can't change; silence -Wold-style-cast for just this call.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
        opus_decoder_ctl(this->opus_decoder_,
                         OPUS_SET_GAIN(static_cast<opus_int32>(this->output_gain_)));
#pragma GCC diagnostic pop
    }
    return OPUS_PACKET_DECODER_SUCCESS;
}

}  // namespace micro_opus
