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

#include "opus.h"

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "sdkconfig.h"
#else
#include <cstdlib>
#endif

#include <algorithm>
#include <climits>
#include <cstring>

namespace micro_opus {

namespace {

// RFC 6716 Section 3.1: the TOC byte's low two bits are the frame-count code. Clearing them turns
// any TOC into a code 0 (single frame) TOC while preserving the configuration and stereo bits.
constexpr uint8_t TOC_FRAME_COUNT_MASK = 0xFCU;

// RFC 6716 Section 3.2.5: at most 48 frames (120 ms of 2.5 ms frames) in one packet.
constexpr int MAX_FRAMES_PER_PACKET = 48;

// Allocate one of the decoder's own buffers. On ESP32 this follows the same Kconfig memory
// preference as the libopus decoder state (patches/custom_support.h), since these buffers are
// decoder state too; on the host it is plain malloc.
void* decoder_buffer_alloc(size_t size) {
#ifdef ESP_PLATFORM
#if defined(CONFIG_OPUS_STATE_PREFER_INTERNAL)
    return heap_caps_malloc_prefer(size, 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT,
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#elif defined(CONFIG_OPUS_STATE_PSRAM_ONLY)
    return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#elif defined(CONFIG_OPUS_STATE_INTERNAL_ONLY)
    return heap_caps_malloc(size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#else
    // CONFIG_OPUS_STATE_PREFER_PSRAM and the unconfigured default
    return heap_caps_malloc_prefer(size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                   MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#endif
#else
    return malloc(size);
#endif
}

void decoder_buffer_free(void* ptr) {
#ifdef ESP_PLATFORM
    heap_caps_free(ptr);
#else
    free(ptr);
#endif
}

}  // namespace

// ============================================================================
// Lifecycle
// ============================================================================

OpusPacketDecoder::OpusPacketDecoder(uint32_t sample_rate, uint8_t channels) {
    this->pcm_format_.sample_rate_ = sample_rate;
    this->pcm_format_.num_channels_ = channels;
}

OpusPacketDecoder::~OpusPacketDecoder() {
    if (this->opus_decoder_ != nullptr) {
        opus_decoder_destroy(this->opus_decoder_);
        this->opus_decoder_ = nullptr;
    }
    decoder_buffer_free(this->packet_copy_);
    this->packet_copy_ = nullptr;
    decoder_buffer_free(this->hold_);
    this->hold_ = nullptr;
}

void OpusPacketDecoder::reset() {
    if (this->opus_decoder_ != nullptr) {
        opus_decoder_ctl(this->opus_decoder_, OPUS_RESET_STATE);
    }
    this->required_output_bytes_ = 0;
    this->reset_unit();
}

void OpusPacketDecoder::reset_unit() {
    // Drop the unit in flight and its undelivered output, keeping the buffers for reuse.
    this->packet_len_ = 0;
    this->hold_pos_ = 0;
    this->hold_end_ = 0;
    this->frame_out_bytes_ = 0;
    this->plc_frame_samples_ = 0;
    this->frame_count_ = 0;
    this->next_frame_ = 0;
    this->is_plc_ = false;
}

bool OpusPacketDecoder::ensure_buffer(uint8_t*& buffer, size_t& capacity, size_t needed) {
    if (capacity >= needed) {
        return true;
    }
    uint8_t* grown = static_cast<uint8_t*>(decoder_buffer_alloc(needed));
    if (grown == nullptr) {
        return false;
    }
    // Nothing in either buffer needs to survive a growth: the pending-output buffer is grown only
    // when empty, and the packet copy is rewritten in full right after.
    decoder_buffer_free(buffer);
    buffer = grown;
    capacity = needed;
    return true;
}

size_t OpusPacketDecoder::get_pending_bytes() const {
    size_t pending = this->hold_end_ - this->hold_pos_;
    if (this->next_frame_ < this->frame_count_) {
        pending +=
            static_cast<size_t>(this->frame_count_ - this->next_frame_) * this->frame_out_bytes_;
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
                                           size_t output_size_bytes, size_t& bytes_written) {
    bytes_written = 0;

    if (output == nullptr) {
        return OPUS_PACKET_DECODER_ERROR_INPUT_INVALID;
    }

    const size_t bytes_per_frame = this->output_frame_bytes();
    if (bytes_per_frame == 0) {
        // Zero channels: rejected by opus_decoder_create() as an unsupported channel count.
        return this->ensure_decoder();
    }
    if (output_size_bytes < bytes_per_frame) {
        return OPUS_PACKET_DECODER_ERROR_OUTPUT_BUFFER_TOO_SMALL;
    }
    // Only whole frames are ever written, so ignore a partial frame's worth of trailing room.
    const size_t usable = (output_size_bytes / bytes_per_frame) * bytes_per_frame;

    OpusPacketResult init_result = this->ensure_decoder();
    if (init_result < 0) {
        return init_result;
    }

    // Output still owed from the unit in flight goes out first; this call's input is ignored.
    if (this->get_pending_bytes() > 0) {
        // The packet is needed only while frames of it are still undecoded, which happens only
        // for a multi-frame packet, and that is always the one held in packet_copy_. Once every
        // frame is decoded the pending output is all in hold_ and no packet is read.
        const bool frames_left = !this->is_plc_ && this->next_frame_ < this->frame_count_;
        if (frames_left && this->packet_copy_ == nullptr) {
            // Unreachable: a packet with frames left was copied when it arrived.
            this->reset_unit();
            return OPUS_PACKET_DECODER_ERROR_DECODE_FAILED;
        }
        const uint8_t* packet = frames_left ? this->packet_copy_ : nullptr;
        return this->emit(packet, this->packet_len_, output, usable, bytes_written);
    }

    if (input == nullptr || input_len == 0) {
        return OPUS_PACKET_DECODER_ERROR_INPUT_INVALID;
    }
    this->is_plc_ = false;
    this->plc_frame_samples_ = 0;

    // An invalid packet makes opus_packet_get_nb_samples() return < 0, leaving the required size
    // at the previous packet's value; both paths below reject it.
    int nb_samples =
        opus_packet_get_nb_samples(input, static_cast<opus_int32>(input_len),
                                   static_cast<opus_int32>(this->pcm_format_.sample_rate()));
    if (nb_samples > 0) {
        this->required_output_bytes_ = static_cast<size_t>(nb_samples) * bytes_per_frame;
    }

    // Whole-packet fast path: when the caller's buffer takes everything, hand the packet to
    // libopus as it stands. This is the original single-call decode, so a caller sized for
    // max_output_bytes() pays nothing for partial output: no packet split, no copy, no buffers.
    if (nb_samples > 0 && usable >= this->required_output_bytes_) {
        int max_frame_size =
            static_cast<int>(std::min(usable / bytes_per_frame, static_cast<size_t>(INT_MAX)));
        int decoded = opus_decode(this->opus_decoder_, input, static_cast<opus_int32>(input_len),
                                  reinterpret_cast<int16_t*>(output), max_frame_size, 0);
        if (decoded < 0) {
            return (decoded == OPUS_BUFFER_TOO_SMALL)
                       ? OPUS_PACKET_DECODER_ERROR_OUTPUT_BUFFER_TOO_SMALL
                       : OPUS_PACKET_DECODER_ERROR_DECODE_FAILED;
        }
        bytes_written = static_cast<size_t>(decoded) * bytes_per_frame;
        return OPUS_PACKET_DECODER_SUCCESS;
    }

    // Partial path: split the packet into its frames and decode them one at a time, so only one
    // frame of PCM ever has to be held. The split needs the packet's sample count, so a packet
    // opus_packet_get_nb_samples() could not read is rejected here rather than handed to
    // opus_decode(), which would reject it too.
    if (nb_samples <= 0) {
        return OPUS_PACKET_DECODER_ERROR_DECODE_FAILED;
    }
    const unsigned char* frames[MAX_FRAMES_PER_PACKET];
    opus_int16 frame_sizes[MAX_FRAMES_PER_PACKET];
    unsigned char toc = 0;
    int count = opus_packet_parse(input, static_cast<opus_int32>(input_len), &toc, frames,
                                  frame_sizes, nullptr);
    if (count <= 0) {
        return OPUS_PACKET_DECODER_ERROR_DECODE_FAILED;
    }
    this->frame_count_ = static_cast<uint8_t>(count);
    this->next_frame_ = 0;
    this->frame_out_bytes_ =
        (static_cast<size_t>(nb_samples) / static_cast<size_t>(count)) * bytes_per_frame;

    // A multi-frame packet always outlives this call here (the fast path above covers every case
    // where the buffer takes the whole packet), and re-framing a frame as a code 0 packet needs a
    // writable packet, so take a copy now. A single-frame packet is already a code 0 packet and
    // leaves no frames behind, so it is decoded from the caller's buffer as it stands.
    const uint8_t* packet = input;
    this->packet_len_ = input_len;
    if (count > 1) {
        if (!ensure_buffer(this->packet_copy_, this->packet_copy_capacity_, input_len)) {
            this->frame_count_ = 0;
            this->packet_len_ = 0;
            return OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED;
        }
        std::memcpy(this->packet_copy_, input, input_len);
        packet = this->packet_copy_;
    }

    return this->emit(packet, this->packet_len_, output, usable, bytes_written);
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

    // A concealment frame cannot be interleaved with a packet that is still being written out.
    if (this->get_pending_bytes() > 0) {
        return OPUS_PACKET_DECODER_ERROR_INPUT_INVALID;
    }

    this->required_output_bytes_ = frame_size_samples * bytes_per_frame;
    this->is_plc_ = true;
    this->plc_frame_samples_ = frame_size_samples;
    this->frame_count_ = 1;
    this->next_frame_ = 0;
    this->frame_out_bytes_ = this->required_output_bytes_;
    this->packet_len_ = 0;

    return this->emit(nullptr, 0, output, usable, bytes_written);
}

OpusPacketResult OpusPacketDecoder::emit(const uint8_t* packet, size_t packet_len, uint8_t* output,
                                         size_t usable, size_t& bytes_written) {
    const size_t bytes_per_frame = this->output_frame_bytes();

    for (;;) {
        // Hand out what an earlier call could not fit.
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
        if (room < bytes_per_frame || this->next_frame_ >= this->frame_count_) {
            // The buffer is full (to within one frame), or the unit in flight is spent.
            if (this->next_frame_ >= this->frame_count_ && this->hold_end_ == 0) {
                this->frame_count_ = 0;
                this->next_frame_ = 0;
                this->packet_len_ = 0;
            }
            return OPUS_PACKET_DECODER_SUCCESS;
        }

        size_t samples_written = 0;
        OpusPacketResult result = OPUS_PACKET_DECODER_SUCCESS;
        if (room >= this->frame_out_bytes_) {
            // The whole frame fits: decode straight into the caller's buffer, no copy.
            result = this->decode_one_frame(packet, packet_len, output + bytes_written,
                                            room / bytes_per_frame, samples_written);
            if (result < 0) {
                bytes_written = 0;
                this->reset_unit();
                return result;
            }
            bytes_written += samples_written * bytes_per_frame;
        } else {
            // Only part of the frame fits. Decode it whole into the holding buffer; the top of the
            // loop writes out as much as there is room for and the rest stays pending.
            if (!ensure_buffer(this->hold_, this->hold_capacity_, this->frame_out_bytes_)) {
                bytes_written = 0;
                this->reset_unit();
                return OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED;
            }
            result =
                this->decode_one_frame(packet, packet_len, this->hold_,
                                       this->hold_capacity_ / bytes_per_frame, samples_written);
            if (result < 0) {
                bytes_written = 0;
                this->reset_unit();
                return result;
            }
            this->hold_pos_ = 0;
            this->hold_end_ = samples_written * bytes_per_frame;
        }
        ++this->next_frame_;
    }
}

OpusPacketResult OpusPacketDecoder::decode_one_frame(const uint8_t* packet, size_t packet_len,
                                                     uint8_t* dest, size_t dest_samples,
                                                     size_t& samples_written) {
    samples_written = 0;
    if (dest_samples > static_cast<size_t>(INT_MAX)) {
        dest_samples = static_cast<size_t>(INT_MAX);
    }

    int decoded = 0;
    if (this->is_plc_) {
        // A null packet asks libopus to synthesize one frame of concealment audio from recent
        // history.
        decoded =
            opus_decode(this->opus_decoder_, nullptr, 0, reinterpret_cast<int16_t*>(dest),
                        static_cast<int>(std::min(dest_samples, this->plc_frame_samples_)), 0);
    } else {
        // Re-frame the wanted frame as a code 0 packet. libopus decodes a multi-frame packet by
        // calling its single-frame path once per frame with the mode, bandwidth, frame size and
        // stream channels taken from the one shared TOC, so decoding the frames in order as code 0
        // packets carries the same inter-frame state and yields the same PCM. The frame's payload
        // already sits in the packet, so the code 0 TOC goes in the byte just before it, which is
        // saved and put back; the byte is the original TOC for the first frame and framing or
        // payload of an earlier frame after that.
        const unsigned char* frames[MAX_FRAMES_PER_PACKET];
        opus_int16 frame_sizes[MAX_FRAMES_PER_PACKET];
        unsigned char toc = 0;
        int count = opus_packet_parse(packet, static_cast<opus_int32>(packet_len), &toc, frames,
                                      frame_sizes, nullptr);
        if (count <= 0 || static_cast<int>(this->next_frame_) >= count) {
            return OPUS_PACKET_DECODER_ERROR_DECODE_FAILED;
        }
        if (count == 1) {
            // Already a single-frame packet: hand it over untouched (and it may be read-only).
            decoded =
                opus_decode(this->opus_decoder_, packet, static_cast<opus_int32>(packet_len),
                            reinterpret_cast<int16_t*>(dest), static_cast<int>(dest_samples), 0);
        } else {
            // Only reachable for a packet held in packet_copy_, which this class owns and may
            // write to, so go through that buffer rather than the const pointers the parse
            // returned. RFC 6716 puts padding at the end of a packet and every frame after at
            // least the TOC byte, so the byte before a frame is always inside the packet.
            const size_t offset = static_cast<size_t>(frames[this->next_frame_] - packet);
            uint8_t* code0 = this->packet_copy_ + offset - 1;
            const uint8_t saved = *code0;
            *code0 = static_cast<uint8_t>(toc & TOC_FRAME_COUNT_MASK);
            decoded =
                opus_decode(this->opus_decoder_, code0,
                            static_cast<opus_int32>(frame_sizes[this->next_frame_]) + 1,
                            reinterpret_cast<int16_t*>(dest), static_cast<int>(dest_samples), 0);
            *code0 = saved;
        }
    }

    if (decoded < 0) {
        return (decoded == OPUS_BUFFER_TOO_SMALL)
                   ? OPUS_PACKET_DECODER_ERROR_OUTPUT_BUFFER_TOO_SMALL
                   : OPUS_PACKET_DECODER_ERROR_DECODE_FAILED;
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

    int error = 0;
    this->opus_decoder_ =
        opus_decoder_create(static_cast<opus_int32>(this->pcm_format_.sample_rate()),
                            static_cast<int>(this->pcm_format_.num_channels()), &error);
    if (this->opus_decoder_ == nullptr) {
        // OPUS_BAD_ARG means an unsupported sample rate or channel count was given to the
        // constructor; anything else (e.g. OPUS_ALLOC_FAIL) is an out-of-memory condition.
        return (error == OPUS_BAD_ARG) ? OPUS_PACKET_DECODER_ERROR_INPUT_INVALID
                                       : OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED;
    }

    // Apply any gain set before allocation (e.g. a forwarded OpusHead output_gain).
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
