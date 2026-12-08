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

/// @file opus_packet_decoder.h
/// @brief Raw Opus packet decoder (no Ogg container, no OpusHead)

#pragma once

#include <cstddef>
#include <cstdint>

// Marks functions whose return value must not be ignored (the decoder reports
// errors only through return codes). [[nodiscard]] needs C++17; the linters
// build at the C++11 host floor, so fall back to the GNU attribute there.
// MSVC pins __cplusplus to 199711L unless /Zc:__cplusplus is passed, so the
// language level comes from _MSVC_LANG wherever that macro is defined.
#ifndef MICRO_OPUS_NODISCARD
#if (defined(_MSVC_LANG) && _MSVC_LANG >= 201703L) || \
    (!defined(_MSVC_LANG) && defined(__cplusplus) && __cplusplus >= 201703L)
#define MICRO_OPUS_NODISCARD [[nodiscard]]
#elif defined(__GNUC__)
#define MICRO_OPUS_NODISCARD __attribute__((warn_unused_result))
#else
#define MICRO_OPUS_NODISCARD
#endif
#endif

// Forward declaration of the libopus C decoder handle to avoid exposing opus.h.
struct OpusDecoder;

namespace micro_opus {

// ============================================================================
// Public Types
// ============================================================================

/// @brief Result codes for OpusPacketDecoder operations
///
/// Non-negative values (>= 0) indicate success, negative values indicate errors. One error,
/// OPUS_PACKET_DECODER_ERROR_OUTPUT_BUFFER_TOO_SMALL, is recoverable: pass an output buffer of at
/// least one frame (PcmFormat::min_output_bytes()) and retry the same call; nothing was consumed.
/// Any other error leaves the decoder usable for the next packet but discards the current one.
///
/// This is a pre-framed decoder: the output format is supplied at construction (so there is no
/// "format ready" event), each call is handed exactly one complete packet (so input is never
/// "incomplete"), and there is no container to signal end-of-stream. It therefore returns only
/// OPUS_PACKET_DECODER_SUCCESS or an error; the canonical streaming/informational codes do not
/// apply.
///
/// Error checking pattern:
/// - Use `result < 0` to check for errors
/// - Use `result == OPUS_PACKET_DECODER_SUCCESS` to check for success (then read bytes_written)
enum OpusPacketResult : int8_t {
    // Success / informational (>= 0)
    OPUS_PACKET_DECODER_SUCCESS = 0,  // Audio output (check bytes_written output parameter)

    // Errors (< 0)
    OPUS_PACKET_DECODER_ERROR_OUTPUT_BUFFER_TOO_SMALL =
        -1,  // Output buffer can't hold one frame (num_channels() * 2 bytes)
    OPUS_PACKET_DECODER_ERROR_INPUT_INVALID = -2,  // Null/empty packet or invalid arguments
    OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED =
        -3,                                       // Decoder state allocation failed (first use)
    OPUS_PACKET_DECODER_ERROR_DECODE_FAILED = -4  // libopus rejected the packet (corrupt/invalid)
};

/// @brief Format of the PCM that decode() produces
///
/// Describes the decoder's output, not a source file: a raw Opus stream carries no OpusHead, so the
/// sample rate and channel count come from the constructor. The format is therefore valid
/// immediately after construction (is_valid() is true), before the first decode() call. Bit depth
/// is fixed because the decoder always emits 16-bit signed PCM.
class PcmFormat {
    friend class OpusPacketDecoder;

    // 32-bit fields
    uint32_t sample_rate_{0};  // Output sample rate in Hz (from the constructor)

    // 8-bit fields
    uint8_t num_channels_{0};  // Output channel count (from the constructor)

public:
    /// @brief Bits per output sample (always 16; microOpus emits 16-bit signed PCM)
    /// @return Output bit depth in bits (always 16)
    // Public API accessor; callers are downstream consumers.
    // cppcheck-suppress unusedFunction
    uint32_t bits_per_sample() const {
        return 16;
    }
    /// @brief Bytes per output sample (always 2; microOpus emits 16-bit signed PCM)
    /// @return Output bytes per sample (always 2)
    uint32_t bytes_per_sample() const {
        return 2;
    }
    /// @brief Output buffer size, in bytes, that takes any packet's whole output in one call
    ///
    /// Sized for the Opus worst case: a 120 ms packet, which at the output rate is
    /// sample_rate / 1000 * 120 samples per channel. The recommended size: with a buffer this
    /// large, every decode() call outputs a whole packet and nothing is ever left pending; pass it
    /// directly as decode()'s output_size_bytes. Smaller buffers, down to min_output_bytes(), also
    /// work; see OpusPacketDecoder::decode().
    /// @return Output buffer size in bytes (all channels)
    uint32_t max_output_bytes() const {
        constexpr uint32_t MS_PER_SECOND = 1000U;
        constexpr uint32_t MAX_PACKET_DURATION_MS = 120U;  // Opus' largest packet duration
        return (this->sample_rate_ / MS_PER_SECOND * MAX_PACKET_DURATION_MS) * this->num_channels_ *
               this->bytes_per_sample();
    }
    /// @brief Smallest output buffer decode() accepts, in bytes: one frame
    ///
    /// One 16-bit sample per output channel. A buffer below this returns
    /// OPUS_PACKET_DECODER_ERROR_OUTPUT_BUFFER_TOO_SMALL and consumes nothing. This is the floor,
    /// not the recommendation; see max_output_bytes().
    /// @return One frame in bytes (all channels)
    uint32_t min_output_bytes() const {
        return this->num_channels_ * this->bytes_per_sample();
    }
    /// @brief Number of output channels (1 = mono, 2 = stereo)
    /// @return Output channel count
    uint32_t num_channels() const {
        return this->num_channels_;
    }
    /// @brief Output sample rate in Hz (8000, 12000, 16000, 24000, or 48000)
    /// @return Sample rate in Hz
    uint32_t sample_rate() const {
        return this->sample_rate_;
    }
    /// @brief Whether the stream's PCM format is known
    ///
    /// Always true for this decoder: the format is supplied at construction, so it is known as soon
    /// as the object exists.
    /// @return true (the format is always available once constructed)
    bool is_valid() const {
        return true;
    }
};

// ============================================================================
// OpusPacketDecoder
// ============================================================================

/**
 * @brief Raw Opus packet decoder (no Ogg, no OpusHead)
 *
 * Decodes individual, complete Opus packets without any container framing. Each call to decode()
 * must be handed exactly one whole packet (as delivered by a transport that already frames them,
 * e.g. an RTP payload or a length-prefixed application stream). The stream carries no OpusHead, so
 * the caller supplies the output sample rate and channel count at construction.
 *
 * Use this when an upstream layer guarantees packet boundaries. For Ogg-contained Opus files use
 * OggOpusDecoder instead, which parses the container and OpusHead for you.
 *
 * @warning Thread Safety: This class is NOT thread-safe. Each decoder instance must be accessed
 * from only one thread at a time. To decode multiple streams concurrently, create one decoder per
 * thread.
 *
 * @note Lazy Allocation: The constructor always succeeds and does not allocate. The libopus decoder
 *       state is allocated on the first decode() (or conceal_loss()) call, preferring PSRAM on
 * ESP32 per the OPUS_STATE_MEMORY_PREFERENCE Kconfig. If allocation fails, that call returns
 *       OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED and the decoder stays uninitialized; later
 * calls retry. Once allocation succeeds it does not recur.
 *
 * @note Channels: mono and stereo only (Opus channel mapping family 0). A raw stream provides no
 *       channel mapping table, which multistream (> 2 channels) decoding would require.
 *
 * Usage:
 * 1. Construct with the stream's sample rate and channel count (constructor always succeeds)
 * 2. Size an output buffer from get_pcm_format().max_output_bytes() (or grow lazily; see below)
 * 3. Call decode() with one complete Opus packet per call
 * 4. Check the return value: result < 0 means error; OPUS_PACKET_DECODER_SUCCESS yields
 * bytes_written
 *
 * The example sizes the output buffer with max_output_bytes(), so each call outputs a whole
 * packet and nothing is ever pending. A smaller buffer (down to one frame) also works, but then
 * the loop must keep calling for the same packet until get_pending_bytes() is 0 before moving on
 * to the next packet; see decode().
 *
 * Example:
 * @code
 * micro_opus::OpusPacketDecoder decoder(48000, 2);  // 48 kHz stereo
 *
 * const auto& fmt = decoder.get_pcm_format();
 * // int16_t buffer: naturally aligned for the decoder's 16-bit PCM output. The API stays byte-
 * // oriented, so cast to uint8_t* and pass the size in bytes at the call site.
 * std::vector<int16_t> pcm(fmt.max_output_bytes() / sizeof(int16_t));
 *
 * for (const Packet& p : packets) {
 *     size_t bytes_written = 0;
 *     auto result = decoder.decode(p.data, p.size, reinterpret_cast<uint8_t*>(pcm.data()),
 *                                  pcm.size() * sizeof(int16_t), bytes_written);
 *     if (result < 0) {
 *         break;  // With the buffer sized above, OUTPUT_BUFFER_TOO_SMALL never fires
 *     }
 *     // bytes_written is the total across all channels; e.g. a 20 ms stereo packet at 48 kHz
 *     // is 960 frames => 1920 samples => 3840 bytes.
 *     process_audio(pcm.data(), bytes_written / sizeof(int16_t));
 * }
 * @endcode
 */
class OpusPacketDecoder {
public:
    /// @brief Default output sample rate in Hz (the native Opus rate)
    static constexpr uint32_t DEFAULT_SAMPLE_RATE = 48000;

    // ========================================
    // Lifecycle
    // ========================================

    /// @brief Construct a raw Opus packet decoder
    ///
    /// The constructor always succeeds and does not allocate; the libopus decoder state is created
    /// lazily on the first decode() call. The PCM format is populated immediately, so
    /// get_pcm_format() is usable before decoding.
    ///
    /// @param sample_rate Output sample rate in Hz. Must be one of 8000, 12000, 16000, 24000, or
    ///                    48000 (the rates Opus can decode to); other values are rejected on the
    ///                    first decode() call. Default 48000 (native Opus rate).
    /// @param channels Output channel count: 1 (mono) or 2 (stereo). Default 2.
    explicit OpusPacketDecoder(uint32_t sample_rate = DEFAULT_SAMPLE_RATE, uint8_t channels = 2);

    /// @brief Destroy the decoder and free the libopus decoder state
    ~OpusPacketDecoder();

    // Non-copyable, non-movable: owns a libopus decoder handle (a fixed-in-place resource).
    OpusPacketDecoder(const OpusPacketDecoder&) = delete;
    OpusPacketDecoder& operator=(const OpusPacketDecoder&) = delete;
    OpusPacketDecoder(OpusPacketDecoder&&) = delete;
    OpusPacketDecoder& operator=(OpusPacketDecoder&&) = delete;

    /// @brief Reset the decoder's inter-packet state, ready for a new stream
    ///
    /// Clears the libopus decoder's internal history (the state carried between consecutive
    /// packets), the required-output-bytes counter, and any pending output (the packet in flight is
    /// dropped, undelivered samples included). The configured sample rate and channel count, and
    /// the allocated decoder, packet-copy and pending-output buffers, are preserved, so the next
    /// decode() does not re-allocate or return OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED (unless
    /// the decoder was never initialized). To fully release memory, destroy the instance.
    void reset();

    // ========================================
    // Configuration
    // ========================================

    /// @brief Apply a fixed output gain to all decoded audio (Ogg Opus OpusHead "output gain")
    ///
    /// Sets a gain that libopus applies to every decoded frame, matching the OpusHead output_gain
    /// field (Q7.8 dB: the stored value divided by 256 gives dB). A raw Opus stream carries no such
    /// field, so it defaults to 0 (unity gain); it exists so a container parser like OggOpusDecoder
    /// can forward the header value.
    ///
    /// Takes effect on the next decoder allocation, or immediately if the decoder already exists.
    /// The gain is preserved across reset() (libopus keeps it through OPUS_RESET_STATE).
    ///
    /// @param output_gain Output gain in Q7.8 dB units (0 = unity gain)
    void set_output_gain(int16_t output_gain);

    // ========================================
    // Core Decoding API
    // ========================================

    /// @brief Decode one complete Opus packet to PCM, or output the pending part of the last one
    ///
    /// Each call must provide exactly one whole Opus packet. The decoder writes 16-bit signed PCM,
    /// interleaved in channel order.
    ///
    /// The output buffer must hold at least one frame (one 16-bit sample per output channel,
    /// get_pcm_format().min_output_bytes()); a smaller one returns
    /// OPUS_PACKET_DECODER_ERROR_OUTPUT_BUFFER_TOO_SMALL and decodes nothing. A buffer of
    /// get_pcm_format().max_output_bytes() is recommended: it takes every packet's whole output in
    /// one call, so nothing is ever left pending.
    ///
    /// Each call outputs at most one packet's worth: as many whole frames of the current packet as
    /// fit. It never starts the next packet in the same call, so a call that outputs either fills
    /// the buffer (to within one frame) or finishes the packet. Output that did not fit stays
    /// pending and goes out first on the following calls: while get_pending_bytes() is nonzero,
    /// decode() ignores input and continues the packet in flight, so the next packet must wait
    /// until the pending output is drained. Those calls do not re-decode; a packet is decoded one
    /// Opus frame at a time, and only the frame a call actually needs is decoded.
    ///
    /// @param input Pointer to the Opus packet (must not be nullptr, except while output is
    ///              pending, when input is ignored and may be nullptr with input_len 0)
    /// @param input_len Number of bytes in the packet (must not be 0, except as above)
    /// @param output Pointer to the output buffer (must not be nullptr). Must be aligned for
    /// int16_t
    ///               access (2-byte alignment); buffers from new/malloc/heap_caps_malloc satisfy
    ///               this.
    /// @param output_size_bytes Number of bytes available in the output buffer (at least
    ///                          min_output_bytes())
    /// @param[out] bytes_written Number of PCM bytes written (total across all channels; e.g. a
    ///                           stereo packet of 960 frames => 1920 samples => 3840 bytes). Always
    ///                           a whole number of frames. Set to 0 on any error.
    ///
    /// @return OPUS_PACKET_DECODER_SUCCESS, or a negative error code; see OpusPacketResult
    ///
    /// @note output_size_bytes and bytes_written are both in bytes, matching the output buffer's
    /// unit.
    /// @note With a buffer smaller than one Opus frame, the decoder holds that frame's undelivered
    ///       samples internally; see get_pending_bytes() for the memory this costs.
    /// @note Floating-point builds only, and only for multi-frame packets: libopus' soft clipper
    ///       runs once per opus_decode() call and fits its curve to the peak it finds in that
    ///       call's samples. A multi-frame packet decoded frame by frame is clipped per Opus frame
    ///       rather than per packet, so where a clipped half-wave crosses a frame boundary each
    ///       side is fitted to its own, smaller peak. Near such a peak the result can differ from a
    ///       whole-packet decode by a large fraction of full scale (thousands of LSB), though the
    ///       output stays continuous and within +/-1.0. Content that never exceeds +/-1.0 is
    ///       unaffected, as are single-frame packets (one opus_decode() call either way) and
    ///       fixed-point builds, which are bit-exact.
    MICRO_OPUS_NODISCARD OpusPacketResult decode(const uint8_t* input, size_t input_len,
                                                 uint8_t* output, size_t output_size_bytes,
                                                 size_t& bytes_written);

    /// @brief Synthesize concealment audio for a lost packet (packet-loss concealment)
    ///
    /// When a packet is known to be lost, call this in its place to let libopus extrapolate one
    /// frame of audio from the decoder's recent history. The decoder state advances as if the lost
    /// packet had been decoded, keeping later packets aligned.
    ///
    /// Like decode(), the output buffer may be as small as one frame; the concealment frame is then
    /// output across several calls (see get_pending_bytes()). Any pending output from an earlier
    /// packet must be drained first: calling this while get_pending_bytes() is nonzero returns
    /// OPUS_PACKET_DECODER_ERROR_INPUT_INVALID and synthesizes nothing.
    ///
    /// @param output Pointer to the output buffer (must not be nullptr), aligned for int16_t access
    /// @param output_size_bytes Number of bytes available in the output buffer (at least
    ///                          get_pcm_format().min_output_bytes())
    /// @param frame_size_samples Number of samples per channel to synthesize. Must be a valid Opus
    ///                           frame size at the configured rate (a multiple of 2.5 ms, e.g. 960
    ///                           for 20 ms at 48 kHz); typically the frame size of the surrounding
    ///                           packets. Must not be 0.
    /// @param[out] bytes_written Number of PCM bytes written (total across all channels). Set to 0
    /// on
    ///                           any error.
    ///
    /// @return OPUS_PACKET_DECODER_SUCCESS, or a negative error code; see OpusPacketResult
    MICRO_OPUS_NODISCARD OpusPacketResult conceal_loss(uint8_t* output, size_t output_size_bytes,
                                                       size_t frame_size_samples,
                                                       size_t& bytes_written);

    // ========================================
    // PCM Format
    // ========================================

    /// @brief Get the format of the PCM that decode() produces
    ///
    /// Valid immediately after construction (the format comes from the constructor, not a header).
    ///
    /// @return Reference to the PcmFormat struct
    const PcmFormat& get_pcm_format() const {
        return this->pcm_format_;
    }

    // ========================================
    // Output Buffer Helpers
    // ========================================

    /// @brief Get the output buffer size, in bytes, that takes the last packet's whole output
    ///
    /// Returns the byte count (across all channels) of the most recently processed packet's whole
    /// output: a buffer this size receives it in one decode() call. Smaller buffers, down to one
    /// frame, receive it across several calls instead (see decode()), so this is a sizing aid, not
    /// a requirement. Unlike PcmFormat::max_output_bytes() (a stream-wide upper bound), this is the
    /// exact size the last packet needs, so callers that allocate lazily can grow to fit each
    /// packet.
    ///
    /// @return Size in bytes (all channels), or 0 if no packet has been processed yet
    size_t get_required_output_bytes() const {
        return this->required_output_bytes_;
    }

    /// @brief Get the decoded output not yet written, in bytes
    ///
    /// Nonzero only after decode() was given an output buffer smaller than the current packet's
    /// output. The next decode() calls write these bytes first, ignoring their input, so a new
    /// packet must wait until this reaches 0. reset() drops them. Counted in bytes, like decode()'s
    /// bytes_written, across all output channels and always a whole number of frames.
    ///
    /// Two internal buffers back this, both allocated lazily and only on the first call that is
    /// handed less than one Opus frame of room; callers that pass max_output_bytes() never pay for
    /// either. The first holds one Opus frame of PCM, which is what a frame boundary costs: at
    /// 48 kHz stereo, 3840 bytes for the usual 20 ms frames and 11520 bytes for a stream that uses
    /// 60 ms frames. The second is a copy of the packet in flight, needed only for a multi-frame
    /// packet, and grows to the largest such packet seen (a few hundred bytes for typical
    /// bitrates).
    ///
    /// @return Pending output in bytes, or 0 when nothing is pending
    size_t get_pending_bytes() const;

private:
    // ========================================
    // Decode Pipeline
    // ========================================

    /// @brief Create the libopus decoder state on first use (lazy allocation)
    OpusPacketResult ensure_decoder();

    /// @brief Write the packet in flight, one Opus frame at a time, until the buffer or packet ends
    ///
    /// @param packet The packet in flight (packet_copy_ for a multi-frame packet, the caller's
    ///               buffer for a single-frame one, nullptr for packet-loss concealment)
    OpusPacketResult emit(const uint8_t* packet, size_t packet_len, uint8_t* output, size_t usable,
                          size_t& bytes_written);

    /// @brief Decode one Opus frame of the packet in flight into dest
    OpusPacketResult decode_one_frame(const uint8_t* packet, size_t packet_len, uint8_t* dest,
                                      size_t dest_samples, size_t& samples_written);

    /// @brief Grow one of the decoder's own buffers to at least needed bytes
    static bool ensure_buffer(uint8_t*& buffer, size_t& capacity, size_t needed);

    /// @brief Drop the unit in flight and its undelivered output, keeping the buffers
    void reset_unit();

    /// @brief Bytes in one output frame: one 16-bit sample per output channel
    size_t output_frame_bytes() const {
        return static_cast<size_t>(this->pcm_format_.num_channels()) *
               this->pcm_format_.bytes_per_sample();
    }

    // ========================================
    // Member Variables
    // ========================================

    // Struct fields

    // Output PCM format (populated by the constructor)
    PcmFormat pcm_format_{};

    // Pointer fields

    // libopus decoder handle (created lazily on first decode; nullptr until then)
    OpusDecoder* opus_decoder_{nullptr};

    // Copy of the packet in flight, kept only while a multi-frame packet has frames left to
    // decode. Owned by this class (not a unique_ptr: allocated with the configured heap
    // preference on ESP32). nullptr until the first packet that needs it.
    uint8_t* packet_copy_{nullptr};

    // One Opus frame of decoded PCM the caller's buffer could not take, waiting to be written.
    // Owned by this class. nullptr until the first output buffer smaller than an Opus frame.
    uint8_t* hold_{nullptr};

    // size_t fields

    // Output byte count (all channels) the last packet needs
    size_t required_output_bytes_{0};

    // Allocated size of packet_copy_ and the length of the packet it holds
    size_t packet_copy_capacity_{0};
    size_t packet_len_{0};

    // Allocated size of hold_, and the undelivered byte range [hold_pos_, hold_end_) within it
    size_t hold_capacity_{0};
    size_t hold_pos_{0};
    size_t hold_end_{0};

    // Output bytes (all channels) one Opus frame of the packet in flight produces
    size_t frame_out_bytes_{0};

    // Samples per channel to synthesize for a concealment frame (conceal_loss only)
    size_t plc_frame_samples_{0};

    // 16-bit fields

    // Fixed output gain (Q7.8 dB) applied via OPUS_SET_GAIN; 0 = unity. From set_output_gain().
    int16_t output_gain_{0};

    // 8-bit fields

    // Frames in the packet in flight, and the next one to decode. next_frame_ == frame_count_
    // means every frame has been decoded (output may still be held in hold_).
    uint8_t frame_count_{0};
    uint8_t next_frame_{0};

    // Set while the unit in flight is a concealment frame rather than a packet
    bool is_plc_{false};
};

}  // namespace micro_opus
