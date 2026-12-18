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
/// Non-negative values (>= 0) indicate success, negative values indicate errors. Three errors
/// consume nothing (bytes_consumed 0) and keep the current packet:
/// OPUS_PACKET_DECODER_ERROR_OUTPUT_BUFFER_TOO_SMALL (retry with a buffer of at least
/// PcmFormat::min_output_bytes(), 20 ms), OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED for the
/// decoder state or libopus' pseudostack (retry the same call), and
/// OPUS_PACKET_DECODER_ERROR_INPUT_INVALID (the arguments must change: repeating the call repeats
/// the error). INPUT_INVALID also refuses a packet passed again in place of one still in flight (no
/// packet, or another length or TOC; see decode()): pass that packet again, or reset() to give it
/// up; until then every later packet is refused the same way. Any other error discards the current
/// packet (bytes_consumed is its length, as for a packet fully decoded) and leaves the decoder
/// usable for the next one.
///
/// The decoder allocates only its libopus state (on first use, before any audio) and, through
/// libopus, the pseudostack (on the first call on a thread that needs it, such as an encode or
/// decode; once per process in NONTHREADSAFE_PSEUDOSTACK mode). Both are checked before anything
/// else, so OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED changes nothing: retry the same call, with
/// the same packet, and a packet in flight stays in flight.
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
        -1,  // Output buffer smaller than 20 ms (PcmFormat::min_output_bytes())
    OPUS_PACKET_DECODER_ERROR_INPUT_INVALID =
        -2,  // Null/empty packet, invalid arguments, or not the packet in flight passed again
    OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED =
        -3,  // An allocation failed: decoder state (first use) or libopus' pseudostack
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
    /// @brief Output buffer size, in bytes, that holds any packet in one decode() call
    ///
    /// Sized for the Opus worst case, a 120 ms packet. Smaller buffers, down to
    /// min_output_bytes() (20 ms), also work; see OpusPacketDecoder::decode().
    /// @return Output buffer size in bytes (all channels)
    uint32_t max_output_bytes() const {
        constexpr uint32_t MS_PER_SECOND = 1000U;
        constexpr uint32_t MAX_PACKET_DURATION_MS = 120U;  // Opus' largest packet duration
        return (this->sample_rate_ / MS_PER_SECOND * MAX_PACKET_DURATION_MS) * this->num_channels_ *
               this->bytes_per_sample();
    }
    /// @brief Smallest output buffer decode() and conceal_loss() accept, in bytes: 20 ms
    ///
    /// 20 ms is the longest unit the decoder writes (an Opus frame, or a 20 ms part of a 40 or
    /// 60 ms SILK frame), so a buffer of at least this size always makes progress, with no
    /// allocation: 3840 bytes at 48 kHz stereo, 320 at 8 kHz mono.
    /// @return 20 ms of output in bytes (all channels)
    uint32_t min_output_bytes() const {
        constexpr uint32_t UNITS_PER_SECOND = 50U;  // 20 ms
        return (this->sample_rate_ / UNITS_PER_SECOND) * this->num_channels_ *
               this->bytes_per_sample();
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
 *       ESP32 per the OPUS_STATE_MEMORY_PREFERENCE Kconfig. If allocation fails, that call returns
 *       OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED and the decoder stays uninitialized; later
 *       calls retry. libopus' pseudostack is allocated by the first libopus call on each thread
 * that needs it (an encode or decode), so a decoder moved to a new thread can return the same
 *       retryable error there, consuming nothing.
 *
 * @note Memory: the libopus state is the decoder's only allocation (libopus' per-thread
 *       pseudostack aside; see Lazy Allocation), and it lives until the decoder is destroyed.
 *       reset() keeps it, so a decoder reused across streams allocates only after a switch
 *       from mono to stereo. Output goes straight into the caller's buffer: the decoder never
 *       copies a packet or holds decoded audio. To release the memory, destroy the decoder.
 *
 * @note Channels: mono and stereo only (Opus channel mapping family 0). A raw stream provides no
 *       channel mapping table, which multistream (> 2 channels) decoding would require.
 *
 * Usage:
 * 1. Construct with the stream's sample rate and channel count (constructor always succeeds)
 * 2. Size an output buffer of at least get_pcm_format().min_output_bytes() (20 ms), up to
 *    max_output_bytes() (120 ms, any packet in one call)
 * 3. Call decode() with one complete Opus packet per call
 * 4. Check the return value: result < 0 means error; OPUS_PACKET_DECODER_SUCCESS yields
 * bytes_written
 * 5. Move on to the next packet once bytes_consumed is nonzero; until then, pass the same packet
 *    again
 *
 * The contract: pass an output buffer of at least 20 ms on every call and advance the input by
 * bytes_consumed. That always works, with no allocation beyond the decoder state and the
 * pseudostack. A packet longer than the buffer takes several calls, each passing the same packet
 * (bytes_consumed stays 0 until its last unit is decoded); once it is consumed, nothing of it is
 * left. Only concealment longer
 * than the buffer leaves output to drain with decode(nullptr, 0, ...) while get_pending_bytes() is
 * nonzero.
 *
 * Example:
 * @code
 * micro_opus::OpusPacketDecoder decoder(48000, 2);  // 48 kHz stereo
 *
 * const auto& fmt = decoder.get_pcm_format();
 * // int16_t buffer: naturally aligned for the decoder's 16-bit PCM output. The API stays byte-
 * // oriented, so cast to uint8_t* and pass the size in bytes at the call site.
 * // 20 ms, the smallest buffer that always works (3840 bytes here)
 * std::vector<int16_t> pcm(fmt.min_output_bytes() / sizeof(int16_t));
 *
 * for (const Packet& p : packets) {
 *     size_t bytes_consumed = 0;
 *     while (bytes_consumed == 0) {  // A packet longer than 20 ms takes several calls
 *         size_t bytes_written = 0;
 *         auto result = decoder.decode(p.data, p.size, reinterpret_cast<uint8_t*>(pcm.data()),
 *                                      pcm.size() * sizeof(int16_t), bytes_written,
 *                                      bytes_consumed);
 *         if (result == micro_opus::OPUS_PACKET_DECODER_ERROR_DECODE_FAILED) {
 *             break;  // The packet is dropped (bytes_consumed is its length); go on to the next
 *         }
 *         if (result < 0) {
 *             // ALLOCATION_FAILED consumed nothing: the same call can be retried later. Moving
 *             // on to another packet instead leaves this one in flight, and every later packet
 *             // is refused (INPUT_INVALID) until reset().
 *             return handle_error(result);
 *         }
 *         // bytes_written is the total across all channels; e.g. 20 ms of stereo at 48 kHz
 *         // is 960 frames => 1920 samples => 3840 bytes.
 *         process_audio(pcm.data(), bytes_written / sizeof(int16_t));
 *     }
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
    /// packets), the required-output-bytes counter, and any pending output. The configured sample
    /// rate, channel count and output gain, and the allocated memory, are preserved, so the next
    /// decode() does not re-allocate or return OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED (unless
    /// the decoder was never initialized, or it runs on a thread that has no libopus pseudostack
    /// yet). To release the memory, destroy the instance.
    void reset();

    /// @brief Reset for a new stream with a different sample rate or channel count
    ///
    /// As reset(), and also changes the output format; get_pcm_format() reports it at once. The
    /// libopus state is re-initialized for the new format on the next decode() (or
    /// conceal_loss()), in the existing memory when it is large enough: only a switch from mono to
    /// stereo on a decoder that has never decoded stereo grows it, so only that call can return
    /// OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED for the state. The output gain is kept, and
    /// min_output_bytes() follows the new format.
    ///
    /// @param sample_rate Output sample rate in Hz; same values as the constructor
    /// @param channels Output channel count: 1 (mono) or 2 (stereo)
    void reset(uint32_t sample_rate, uint8_t channels);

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
    /// Takes effect on the next decoder initialization, or immediately if the decoder already
    /// exists. The gain is preserved across both reset() overloads.
    ///
    /// @param output_gain Output gain in Q7.8 dB units (0 = unity gain)
    void set_output_gain(int16_t output_gain);

    // ========================================
    // Core Decoding API
    // ========================================

    /// @brief Decode one complete Opus packet to PCM
    ///
    /// Each call that reads input takes exactly one whole Opus packet. The decoder writes 16-bit
    /// signed PCM,
    /// interleaved in channel order.
    ///
    /// The output buffer must hold at least 20 ms (get_pcm_format().min_output_bytes()); a smaller
    /// one is refused with OPUS_PACKET_DECODER_ERROR_OUTPUT_BUFFER_TOO_SMALL, consuming nothing. A
    /// packet that fits is decoded in one call. One that doesn't is decoded unit by unit, straight
    /// into the buffer: a unit is an Opus frame (at most 20 ms) or a 20 ms part of a 40 or 60 ms
    /// SILK frame. Each call decodes whole units while the next one fits the room left, so it
    /// always decodes at least one, and never splits one. While units of the packet are left,
    /// bytes_consumed is 0: pass the same packet again (the same bytes; it may have moved) and each
    /// call writes more of it. The decoder keeps no copy, so the packet's bytes must stay available
    /// until bytes_consumed is nonzero. A different packet in its place is refused with
    /// OPUS_PACKET_DECODER_ERROR_INPUT_INVALID when its length or TOC byte differs; other
    /// differences can't be detected and corrupt the audio. Once bytes_consumed is the packet's
    /// length, all of its audio has been written.
    ///
    /// While concealment from conceal_loss() is left to write, decode() writes it and ignores its
    /// input (bytes_consumed 0): pass the packet it ignored again on the next call, or nullptr with
    /// input_len 0.
    ///
    /// @param input Pointer to the Opus packet (must not be nullptr, except while concealment is
    ///              left to write; see above). Must not overlap output: libopus reads the packet
    ///              while it writes PCM.
    /// @param input_len Number of bytes in the packet (must not be 0, except as above)
    /// @param output Pointer to the output buffer (must not be nullptr). Must be aligned for
    /// int16_t
    ///               access (2-byte alignment); buffers from new/malloc/heap_caps_malloc satisfy
    ///               this.
    /// @param output_size_bytes Number of bytes available in the output buffer (at least
    ///                          get_pcm_format().min_output_bytes(), 20 ms)
    /// @param[out] bytes_written Number of PCM bytes written (total across all channels; e.g. a
    ///                           stereo packet of 960 frames => 1920 samples => 3840 bytes). Set to
    ///                           0 on any error; the buffer's contents are then unspecified.
    /// @param[out] bytes_consumed input_len once the packet is done with (fully decoded, or
    ///                            dropped by an error), else 0: pass the same packet again. See
    ///                            OpusPacketResult for errors.
    ///
    /// @return OPUS_PACKET_DECODER_SUCCESS, or a negative error code; see OpusPacketResult
    ///
    /// @note output_size_bytes and bytes_written are both in bytes, matching the output buffer's
    /// unit.
    /// @note Floating-point builds soft-clip a packet per unit (each Opus frame, or each 20 ms part
    ///       of a 40 or 60 ms SILK frame) when it doesn't fit the buffer, or always when the
    ///       pseudostack is below 69632 bytes or in alloca mode (such a build decodes one unit at
    ///       a time to stay within it), so audio exceeding full scale can differ from a
    ///       whole-packet decode.
    MICRO_OPUS_NODISCARD OpusPacketResult decode(const uint8_t* input, size_t input_len,
                                                 uint8_t* output, size_t output_size_bytes,
                                                 size_t& bytes_written, size_t& bytes_consumed);

    /// @brief Synthesize concealment audio for a lost packet (packet-loss concealment)
    ///
    /// When a packet is known to be lost, call this in its place to let libopus extrapolate one
    /// frame of audio from the decoder's recent history. The decoder state advances as if the lost
    /// packet had been decoded, keeping later packets aligned.
    ///
    /// Spans longer than 20 ms are concealed in 20 ms units (the last may be shorter), so
    /// concealing a long gap needs no more working memory (pseudostack) than 20 ms does, and the
    /// audio matches one libopus call. As with decode(), each call writes whole units while the
    /// next fits the room left; the rest is written by the next decode() calls (pass
    /// decode(nullptr, 0, ...) while get_pending_bytes() is nonzero). Returns
    /// OPUS_PACKET_DECODER_ERROR_INPUT_INVALID while units of a packet or of an earlier
    /// concealment are left.
    ///
    /// OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED (the decoder state or libopus' pseudostack)
    /// conceals nothing and leaves the decoder history as it was, so the same call can be retried.
    ///
    /// @param output Pointer to the output buffer (must not be nullptr), aligned for int16_t access
    /// @param output_size_bytes Number of bytes available in the output buffer (at least
    ///                          get_pcm_format().min_output_bytes(), 20 ms)
    /// @param frame_size_samples Number of samples per channel to synthesize: a multiple of
    ///                           2.5 ms at the configured rate (e.g. 960 for 20 ms at 48 kHz),
    ///                           typically the frame size of the surrounding packets. Must not be
    ///                           0 or longer than 65535 x 20 ms (about 21 minutes).
    /// @param[out] bytes_written Number of PCM bytes written (total across all channels). Set to 0
    ///                           on any error.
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

    /// @brief Get the output buffer size, in bytes, that holds the last packet in one call
    ///
    /// Unlike PcmFormat::max_output_bytes() (a stream-wide upper bound), this is the exact size the
    /// last packet needs, so callers that allocate lazily can grow to fit each packet.
    ///
    /// @return Size in bytes (all channels), or 0 if no packet has been processed yet
    size_t get_required_output_bytes() const {
        return this->required_output_bytes_;
    }

    /// @brief Get the bytes of the packet in flight, or of concealment, not yet written (all
    /// channels)
    ///
    /// Nonzero only when the output buffer was smaller than the packet or concealment span; see
    /// decode(). Nothing is ever pending once a packet is consumed: what is pending is units not
    /// yet decoded, never decoded audio held back.
    ///
    /// @note A packet that doesn't fit the output buffer is decoded one unit at a time, as is
    ///       every packet in floating-point builds with a pseudostack below 69632 bytes or in
    ///       alloca mode. A unit is an Opus frame of 20 ms or less, or a 20 ms part of a 40 or
    ///       60 ms SILK frame. Units left for later calls are decoded from the packet passed again
    ///       (see decode()), never from a copy.
    ///
    /// @return Pending output in bytes, or 0 when nothing is pending
    size_t get_pending_bytes() const;

private:
    // ========================================
    // Decode Pipeline
    // ========================================

    /// @brief Initialize the libopus decoder state on first use, allocating (or growing) its memory
    /// as needed
    OpusPacketResult ensure_decoder();

    /// @brief Write whole units of the packet in flight, or of concealment, while the next one fits
    /// @param packet The caller's packet, or nullptr for concealment
    OpusPacketResult emit(const uint8_t* packet, size_t packet_len, uint8_t* output, size_t usable,
                          size_t& bytes_written);

    /// @brief emit() the caller's packet, setting bytes_consumed once it is done with
    OpusPacketResult emit_packet(const uint8_t* packet, size_t packet_len, uint8_t* output,
                                 size_t usable, size_t& bytes_written, size_t& bytes_consumed);

    /// @brief Decode one unit of the packet in flight into dest
    OpusPacketResult decode_one_unit(const uint8_t* packet, size_t packet_len, uint8_t* dest,
                                     size_t dest_samples, size_t& samples_written);

    /// @brief Drop the packet in flight or the concealment left, keeping the decoder state
    void reset_unit();

    /// @brief Output bytes of the next unit to decode: a frame of the packet in flight, or a
    /// conceal_loss() unit (the last of which may be shorter)
    size_t next_unit_bytes() const {
        if (this->is_plc_ && this->next_unit_ + 1U == this->unit_count_) {
            return this->plc_last_samples_ * this->output_frame_bytes();
        }
        return this->unit_out_bytes_;
    }

    /// @brief Bytes in one output frame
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

    // libopus decoder, initialized in decoder_state_ for the current format; nullptr until the
    // first decode() and after reset(sample_rate, channels)
    OpusDecoder* opus_decoder_{nullptr};

    // Owned, lazily allocated with the OPUS_STATE heap preference (so not unique_ptr). Kept across
    // reset(); grown only when a stream needs more.
    void* decoder_state_{nullptr};  // libopus decoder state (opus_decoder_get_size() bytes)

    // size_t fields

    // Output byte count (all channels) the last packet needs
    size_t required_output_bytes_{0};

    size_t decoder_state_capacity_{0};
    size_t packet_len_{0};      // Length of the packet in flight, checked when it is passed again
    size_t unit_out_bytes_{0};  // Output bytes per unit of the packet in flight
    size_t plc_frame_samples_{0};  // conceal_loss() samples per unit (at most 20 ms)
    size_t plc_last_samples_{0};   // conceal_loss() samples in the last unit (the remainder)

    // 16-bit fields

    // Fixed output gain (Q7.8 dB) applied via OPUS_SET_GAIN; 0 = unity. From set_output_gain().
    int16_t output_gain_{0};

    // Units in the packet in flight (its Opus frames, or the 20 ms parts of its 40 or 60 ms SILK
    // frames), or conceal_loss() units (a long span has many)
    uint16_t unit_count_{0};
    uint16_t next_unit_{0};  // Next unit to decode; == unit_count_ once all are decoded

    // 8-bit fields

    bool is_plc_{false};     // The unit in flight is a conceal_loss() frame
    uint8_t packet_toc_{0};  // TOC byte of the packet in flight, checked when it is passed again
    uint8_t parts_per_frame_{1};  // Units per Opus frame of the packet in flight (1, 2 or 3)
};

}  // namespace micro_opus
