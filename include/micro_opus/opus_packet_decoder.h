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
/// PcmFormat::min_output_bytes()), OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED (retry the same
/// call), and OPUS_PACKET_DECODER_ERROR_INPUT_INVALID (the arguments must change: repeating the
/// call repeats the error). INPUT_INVALID also refuses a packet passed again in place of one still
/// in flight (no packet, or another length or TOC; see decode()): pass that packet again, or give
/// it up with drop_pending() (or reset(), which also clears the decoder history); until then every
/// later packet is refused the same way. Any other error discards the current packet
/// (bytes_consumed is its length, as for a packet fully decoded) and leaves the decoder usable for
/// the next one.
///
/// OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED for the decoder state (on first use, before any
/// audio) can be retried with the same packet. So can one for libopus' pseudostack, which libopus
/// allocates on the first call on a thread that needs it, such as an encode or decode (once per
/// process in NONTHREADSAFE_PSEUDOSTACK mode): it is checked before anything else, so a packet in
/// flight stays in flight. So can one for the holding buffer (see get_pending_bytes()): it is
/// allocated only in a call that has written nothing yet, so the call writes nothing and the packet
/// stays in flight (bytes_consumed 0). Either pass it again, or give it up with drop_pending(). The
/// cases differ in what is pending afterwards: get_pending_bytes() is nonzero only when the packet
/// stayed in flight, and then decode() refuses any other packet until it is resumed or dropped.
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
    OPUS_PACKET_DECODER_ERROR_INPUT_INVALID =
        -2,  // Null/empty packet, invalid arguments, or not the packet in flight passed again
    OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED =
        -3,  // An allocation failed: decoder state (first use), pseudostack, or holding buffer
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
    /// min_output_bytes(), also work; see OpusPacketDecoder::decode().
    /// @return Output buffer size in bytes (all channels)
    uint32_t max_output_bytes() const {
        constexpr uint32_t MS_PER_SECOND = 1000U;
        constexpr uint32_t MAX_PACKET_DURATION_MS = 120U;  // Opus' largest packet duration
        return (this->sample_rate_ / MS_PER_SECOND * MAX_PACKET_DURATION_MS) * this->num_channels_ *
               this->bytes_per_sample();
    }
    /// @brief Smallest output buffer decode() accepts, in bytes: one sample per channel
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
 *       ESP32 per the OPUS_STATE_MEMORY_PREFERENCE Kconfig. If allocation fails, that call returns
 *       OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED and the decoder stays uninitialized; later
 *       calls retry. libopus' pseudostack is allocated by the first libopus call on each thread
 * that needs it (an encode or decode), so a decoder moved to a new thread can return the same
 *       retryable error there, consuming nothing.
 *
 * @note Memory: Allocations live until the decoder is destroyed. reset() keeps them, so a decoder
 *       reused across streams allocates only when something needs more than before: the state
 *       after a switch from mono to stereo, or the holding buffer, which only an output buffer
 *       smaller than one unit (at most 20 ms) needs (see get_pending_bytes()). The decoder never
 *       copies a packet. To release the memory, destroy the decoder.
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
 * 5. Move on to the next packet once bytes_consumed is nonzero; until then, pass the same packet
 *    again
 *
 * A buffer smaller than max_output_bytes() also works: a packet that doesn't fit takes several
 * calls, each passing the same packet (bytes_consumed stays 0 until all of its units are
 * decoded). Once the last packet is consumed, drain what is still pending with
 * decode(nullptr, 0, ...) while get_pending_bytes() is nonzero.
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
 *     size_t bytes_consumed = 0;
 *     auto result = decoder.decode(p.data, p.size, reinterpret_cast<uint8_t*>(pcm.data()),
 *                                  pcm.size() * sizeof(int16_t), bytes_written, bytes_consumed);
 *     if (result < 0) {
 *         break;  // With the buffer sized above, OUTPUT_BUFFER_TOO_SMALL never fires
 *     }
 *     // With the buffer sized above, every packet is consumed in one call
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
    /// packets), the required-output-bytes counter, and any pending output (a packet in flight is
    /// given up, as with drop_pending()). The configured sample rate, channel count and output
    /// gain, and the allocated memory (the decoder state and the holding buffer), are preserved, so
    /// the next decode() does not re-allocate or return OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED
    /// (unless the decoder was never initialized, it runs on a thread that has no libopus
    /// pseudostack yet, or an output buffer smaller than a unit meets a longer unit than the
    /// holding buffer has held). To release the memory, destroy the instance.
    void reset();

    /// @brief Reset for a new stream with a different sample rate or channel count
    ///
    /// As reset(), and also changes the output format; get_pcm_format() reports it at once. The
    /// libopus state is re-initialized for the new format on the next decode() (or
    /// conceal_loss()), in the existing memory when it is large enough: only a switch from mono to
    /// stereo on a decoder that has never decoded stereo grows it, so only that call can return
    /// OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED for the state. (With an output buffer smaller
    /// than one unit, the holding buffer grows as it would for any larger unit.) The output gain
    /// is kept.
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
    /// signed PCM, interleaved in channel order.
    ///
    /// If the packet does not fit in the output buffer, the call writes as many whole units as fit
    /// (see get_pending_bytes()) and the rest stays pending: the room after the last whole unit is
    /// left unused, and the next call starts with the next unit. Only a buffer smaller than a unit
    /// takes part of one, through the holding buffer, and then every call fills it except near the
    /// packet's end (see get_pending_bytes()). While units of the packet are left to decode,
    /// bytes_consumed is 0: pass the same packet again (the same bytes; it may have moved) and each
    /// call writes more of it. The decoder keeps no copy, so the packet's bytes must stay available
    /// until bytes_consumed is nonzero. A different packet in its place is refused with
    /// OPUS_PACKET_DECODER_ERROR_INPUT_INVALID when its length or TOC byte differs; other
    /// differences can't be detected and corrupt the audio.
    ///
    /// Once every unit of the packet is decoded, bytes_consumed is its length, even if output is
    /// still pending (the last unit, waiting in the holding buffer, or concealment from
    /// conceal_loss()). Such output needs no input: decode() writes it and ignores its input
    /// (bytes_consumed 0), so pass the packet it ignored again on the next call, or nullptr with
    /// input_len 0 at the end of the stream.
    ///
    /// @param input Pointer to the Opus packet (must not be nullptr, except while only output that
    ///              needs no input is pending; see above). Must not overlap output: libopus reads
    ///              the packet while it writes PCM.
    /// @param input_len Number of bytes in the packet (must not be 0, except as above)
    /// @param output Pointer to the output buffer (must not be nullptr). Must be aligned for
    /// int16_t
    ///               access (2-byte alignment); buffers from new/malloc/heap_caps_malloc satisfy
    ///               this.
    /// @param output_size_bytes Number of bytes available in the output buffer (at least
    ///                          get_pcm_format().min_output_bytes())
    /// @param[out] bytes_written Number of PCM bytes written (total across all channels; e.g. a
    ///                           stereo packet of 960 frames => 1920 samples => 3840 bytes). Set to
    ///                           0 on any error.
    /// @param[out] bytes_consumed input_len once the packet is done with (fully decoded, or
    ///                            dropped by an error), else 0: pass the same packet again. Not
    ///                            every error drops it: OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED
    ///                            for the holding buffer keeps it in flight. See OpusPacketResult.
    ///
    /// @return OPUS_PACKET_DECODER_SUCCESS, or a negative error code; see OpusPacketResult
    ///
    /// @note output_size_bytes and bytes_written are both in bytes, matching the output buffer's
    /// unit.
    /// @note Floating-point builds soft-clip a packet per unit (each Opus frame, or each 20 ms part
    ///       of a 40 or 60 ms SILK frame) when it is split across calls, or always when the
    ///       pseudostack is below 69632 bytes (such a build decodes one unit at a time to stay
    ///       within it), so audio exceeding full scale can differ from a whole-packet decode.
    MICRO_OPUS_NODISCARD OpusPacketResult decode(const uint8_t* input, size_t input_len,
                                                 uint8_t* output, size_t output_size_bytes,
                                                 size_t& bytes_written, size_t& bytes_consumed);

    /// @brief Synthesize concealment audio for a lost packet (packet-loss concealment)
    ///
    /// When a packet is known to be lost, call this in its place to let libopus extrapolate one
    /// frame of audio from the decoder's recent history. The decoder state advances as if the lost
    /// packet had been decoded, keeping later packets aligned.
    ///
    /// As with decode(), output that does not fit stays pending. Returns
    /// OPUS_PACKET_DECODER_ERROR_INPUT_INVALID if output from an earlier packet is still pending.
    ///
    /// OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED (the decoder state, libopus' pseudostack, or the
    /// holding buffer this call needs, all allocated before anything is concealed) conceals nothing
    /// and leaves the decoder history as it was, so the same call can be retried. As with decode(),
    /// only an output buffer smaller than a 20 ms unit (or the whole span, if shorter) needs the
    /// holding buffer. One that fails on a later call that drains the rest of the span writes
    /// nothing and leaves the rest pending, so that call can be retried too.
    ///
    /// @param output Pointer to the output buffer (must not be nullptr), aligned for int16_t access
    /// @param output_size_bytes Number of bytes available in the output buffer (at least
    ///                          get_pcm_format().min_output_bytes())
    /// Spans longer than 20 ms are concealed in 20 ms steps, so concealing a long gap needs no
    /// more working memory (pseudostack) than 20 ms does, and the audio matches one libopus call.
    ///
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

    /// @brief Get the bytes of the current packet not yet written (all channels)
    ///
    /// Nonzero only when the output buffer was smaller than the packet; see decode().
    ///
    /// @note A packet that doesn't fit the output buffer is decoded one unit at a time, as is
    ///       every packet in floating-point builds with a pseudostack below 69632 bytes or in
    ///       alloca mode. A unit is an Opus frame of 20 ms or less, or a 20 ms part of a 40 or
    ///       60 ms SILK frame. A call writes whole units and stops at the first that doesn't fit
    ///       the space left, leaving that space unused. Only an output buffer smaller than a unit
    ///       takes part of one, through a holding buffer of one unit, at most 20 ms (3840 bytes at
    ///       48 kHz stereo). Such a buffer is filled on every call except near the end: the call
    ///       that writes the packet's last bytes, and for conceal_loss(), whose last unit can be
    ///       shorter, the call before it when the buffer holds that last unit. A buffer of at least
    ///       20 ms at the output rate never allocates the holding buffer, which is allocated (or
    ///       grown) only in a call that has written nothing yet. That allocation can fail with
    ///       OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED, which writes nothing and keeps the packet
    ///       in flight for a retry (see OpusPacketResult). Units left for later calls are decoded
    ///       from the packet passed again (see decode()), never from a copy.
    ///
    /// @return Pending output in bytes, or 0 when nothing is pending
    size_t get_pending_bytes() const;

    /// @brief Give up the packet in flight and any pending output, keeping the decoder history
    ///
    /// For a caller that won't retry a packet left in flight, such as after
    /// OPUS_PACKET_DECODER_ERROR_ALLOCATION_FAILED for the holding buffer: the next decode() takes
    /// a new packet. Unlike reset(), the libopus history is kept. It includes every unit decoded so
    /// far, also one whose output was still waiting in the holding buffer and is discarded here;
    /// the units not yet decoded are skipped, so the next packet follows a gap in the audio, as
    /// after a lost packet. A no-op when nothing is pending.
    void drop_pending();

    /// @brief Whether to stop filling a buffer instead of making another decode() call into it
    ///
    /// For a caller that writes several decode() calls into one buffer, each given the room the
    /// ones before left (as OggOpusDecoder does). Each call decides for itself and can't see the
    /// output before it, so check this before every call after the first. True means the next call
    /// can't write anything (room_bytes is below get_pcm_format().min_output_bytes()), or the next
    /// unit doesn't fit room_bytes, so the call would split it through the holding buffer although
    /// the whole buffer can take it on the next fill, or although the holding buffer would have to
    /// grow (decode() makes that allocation only with nothing written, so its failure loses
    /// nothing). With no packet in flight the next packet's first unit is not known yet, so it is
    /// taken to be 20 ms, the largest: with a buffer of at least 20 ms (or a holding buffer too
    /// small for 20 ms), a call for a new packet is never made into room below 20 ms, even when
    /// that packet's units would have fit. decode() itself stops by the same rule within one call.
    ///
    /// @param buffer_bytes Size of the whole buffer being filled
    /// @param room_bytes Bytes left in it
    /// @return true to hand the buffer on now; false when another call writes more of the output
    ///         without allocating
    MICRO_OPUS_NODISCARD bool should_stop_filling(size_t buffer_bytes, size_t room_bytes) const;

private:
    // ========================================
    // Decode Pipeline
    // ========================================

    /// @brief Initialize the libopus decoder state on first use, allocating (or growing) its memory
    /// as needed
    OpusPacketResult ensure_decoder();

    /// @brief Write the packet in flight unit by unit until the buffer or the packet ends
    /// @param packet The caller's packet, or nullptr when no units of a packet are left (only
    /// hold_ or concealment)
    OpusPacketResult emit(const uint8_t* packet, size_t packet_len, uint8_t* output, size_t usable,
                          size_t& bytes_written);

    /// @brief emit() the caller's packet, setting bytes_consumed once it is done with
    OpusPacketResult emit_packet(const uint8_t* packet, size_t packet_len, uint8_t* output,
                                 size_t usable, size_t& bytes_written, size_t& bytes_consumed);

    /// @brief Decode one unit of the packet in flight into dest
    OpusPacketResult decode_one_unit(const uint8_t* packet, size_t packet_len, uint8_t* dest,
                                     size_t dest_samples, size_t& samples_written);

    /// @brief Grow hold_ to at least needed bytes (contents are not kept)
    bool ensure_hold(size_t needed);

    /// @brief Output bytes of the next unit to decode: a frame of the packet in flight, or a
    /// conceal_loss() unit (the last of which may be shorter)
    size_t next_unit_bytes() const {
        if (this->is_plc_ && this->next_unit_ + 1U == this->unit_count_) {
            return this->plc_last_samples_ * this->output_frame_bytes();
        }
        return this->unit_out_bytes_;
    }

    /// @brief Units per second at their largest: a unit is at most 20 ms, and conceal_loss()
    /// conceals in units of exactly 20 ms (but the last)
    static constexpr uint32_t UNITS_PER_SECOND = 50U;

    /// @brief Output bytes of the largest unit, 20 ms at the output rate
    size_t max_unit_bytes() const {
        return (this->pcm_format_.sample_rate() / UNITS_PER_SECOND) * this->output_frame_bytes();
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
    uint8_t* hold_{nullptr};        // Decoded unit the caller's buffer could not take

    // size_t fields

    // Output byte count (all channels) the last packet needs
    size_t required_output_bytes_{0};

    size_t decoder_state_capacity_{0};
    size_t packet_len_{0};  // Length of the packet in flight, checked when it is passed again
    size_t hold_capacity_{0};
    size_t hold_pos_{0};  // Undelivered bytes are [hold_pos_, hold_end_)
    size_t hold_end_{0};
    size_t unit_out_bytes_{0};     // Output bytes per unit of the packet in flight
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
