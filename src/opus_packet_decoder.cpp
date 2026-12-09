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
#include <cstdio>
// <cstdio> goes first: ESP-IDF's newlib stdio.h wrapper uses #include_next, which -Wpedantic
// rejects unless the wrapper is first entered from a system header (esp_err.h includes it too).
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

// RFC 6716 3.1: clearing the TOC's frame-count bits makes it a code 0 (single frame) TOC
constexpr uint8_t TOC_FRAME_COUNT_MASK = 0xFCU;

// RFC 6716 3.2.5: at most 48 frames per packet
constexpr int MAX_FRAMES_PER_PACKET = 48;

// conceal_loss() works in 20 ms units (50 per second). libopus conceals only multiples of
// 2.5 ms (400 per second), the shortest Opus frame.
constexpr uint32_t PLC_UNITS_PER_SECOND = 50U;
constexpr uint32_t OPUS_QUANTA_PER_SECOND = 400U;

// Same Kconfig memory preference as the libopus decoder state (patches/custom_support.h)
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
    // CONFIG_OPUS_STATE_PREFER_PSRAM and the default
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
    this->packet_len_ = 0;
    this->hold_pos_ = 0;
    this->hold_end_ = 0;
    this->frame_out_bytes_ = 0;
    this->plc_frame_samples_ = 0;
    this->plc_last_samples_ = 0;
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
    // Contents are not kept: hold_ only grows when empty, and packet_copy_ is rewritten after.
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
                                           size_t output_size_bytes, size_t& bytes_written) {
    bytes_written = 0;

    if (output == nullptr) {
        return OPUS_PACKET_DECODER_ERROR_INPUT_INVALID;
    }

    const size_t bytes_per_frame = this->output_frame_bytes();
    if (bytes_per_frame == 0) {
        // Zero channels; let opus_decoder_create() report it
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

    // Pending output goes out first; input is ignored until it is drained.
    if (this->get_pending_bytes() > 0) {
        // Only a multi-frame packet can have frames left, and it is always in packet_copy_
        const bool frames_left = !this->is_plc_ && this->next_frame_ < this->frame_count_;
        if (frames_left && this->packet_copy_ == nullptr) {
            // Unreachable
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
    this->plc_last_samples_ = 0;

    int nb_samples =
        opus_packet_get_nb_samples(input, static_cast<opus_int32>(input_len),
                                   static_cast<opus_int32>(this->pcm_format_.sample_rate()));
    if (nb_samples > 0) {
        this->required_output_bytes_ = static_cast<size_t>(nb_samples) * bytes_per_frame;
    }

    // Fast path: the whole packet fits, so decode it in one call with no split or copy.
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

    // Partial path: decode the packet one Opus frame at a time.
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
    this->frame_count_ = static_cast<uint16_t>(count);
    this->next_frame_ = 0;
    this->frame_out_bytes_ =
        (static_cast<size_t>(nb_samples) / static_cast<size_t>(count)) * bytes_per_frame;

    // A multi-frame packet outlives this call and is re-framed in place, so it needs a writable
    // copy. A single-frame packet is decoded in full on this call, straight from the input.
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
    const size_t unit_samples = rate / PLC_UNITS_PER_SECOND;
    // Ceiling division that can't wrap, so a huge span still fails the limit check
    const size_t units =
        frame_size_samples / unit_samples + ((frame_size_samples % unit_samples != 0) ? 1U : 0U);
    if (frame_size_samples % (rate / OPUS_QUANTA_PER_SECOND) != 0 || units > UINT16_MAX) {
        return OPUS_PACKET_DECODER_ERROR_INPUT_INVALID;
    }

    this->required_output_bytes_ = frame_size_samples * bytes_per_frame;
    this->is_plc_ = true;
    this->plc_frame_samples_ = std::min(frame_size_samples, unit_samples);
    this->plc_last_samples_ = frame_size_samples - (units - 1) * this->plc_frame_samples_;
    this->frame_count_ = static_cast<uint16_t>(units);
    this->next_frame_ = 0;
    this->frame_out_bytes_ = this->plc_frame_samples_ * bytes_per_frame;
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
        if (room < bytes_per_frame || this->next_frame_ >= this->frame_count_) {
            if (this->next_frame_ >= this->frame_count_ && this->hold_end_ == 0) {
                this->frame_count_ = 0;
                this->next_frame_ = 0;
                this->packet_len_ = 0;
            }
            return OPUS_PACKET_DECODER_SUCCESS;
        }

        size_t samples_written = 0;
        OpusPacketResult result = OPUS_PACKET_DECODER_SUCCESS;
        if (room >= this->next_unit_bytes()) {
            // The frame fits: decode straight into the caller's buffer.
            result = this->decode_one_frame(packet, packet_len, output + bytes_written,
                                            room / bytes_per_frame, samples_written);
            if (result < 0) {
                bytes_written = 0;
                this->reset_unit();
                return result;
            }
            bytes_written += samples_written * bytes_per_frame;
        } else {
            // Only part fits: decode into hold_, and the top of the loop copies out what fits.
            // hold_ is sized for a full unit, so it is reused for every unit of the packet.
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
        const size_t unit = (this->next_frame_ + 1U == this->frame_count_)
                                ? this->plc_last_samples_
                                : this->plc_frame_samples_;
        decoded = opus_decode(this->opus_decoder_, nullptr, 0, reinterpret_cast<int16_t*>(dest),
                              static_cast<int>(std::min(dest_samples, unit)), 0);
    } else {
        // Decode the frame as a code 0 packet. libopus decodes a multi-frame packet as a run of
        // single frames sharing one TOC, so doing the same here yields identical PCM. The code 0
        // TOC is written into the byte before the frame, then restored.
        const unsigned char* frames[MAX_FRAMES_PER_PACKET];
        opus_int16 frame_sizes[MAX_FRAMES_PER_PACKET];
        unsigned char toc = 0;
        int count = opus_packet_parse(packet, static_cast<opus_int32>(packet_len), &toc, frames,
                                      frame_sizes, nullptr);
        if (count <= 0 || static_cast<int>(this->next_frame_) >= count) {
            return OPUS_PACKET_DECODER_ERROR_DECODE_FAILED;
        }
        if (count == 1) {
            // Already code 0 (and possibly read-only): decode as is
            decoded =
                opus_decode(this->opus_decoder_, packet, static_cast<opus_int32>(packet_len),
                            reinterpret_cast<int16_t*>(dest), static_cast<int>(dest_samples), 0);
        } else {
            // packet is packet_copy_ here. Every frame follows at least the TOC byte, so the byte
            // before it is inside the packet.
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
