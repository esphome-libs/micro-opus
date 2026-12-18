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
 * A C++ wrapper around libopus that handles Ogg container parsing
 * and streaming decoding of Opus audio.
 */

#ifndef OGG_OPUS_DECODER_H
#define OGG_OPUS_DECODER_H

#include <cstddef>
#include <cstdint>
#include <memory>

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

// Forward declarations to avoid exposing implementation details
struct OpusMSDecoder;

// Forward declaration from micro_ogg namespace
namespace micro_ogg {
class OggDemuxer;
struct OggPacket;
enum OggDemuxResult : int8_t;
}  // namespace micro_ogg

namespace micro_opus {

// Opus audio constants
constexpr uint32_t OPUS_DEFAULT_SAMPLE_RATE = 48000;  // Opus always decodes at 48kHz

// Forward declarations
struct OpusHead;
class OpusPacketDecoder;

/**
 * @brief Result codes for OggOpusDecoder operations
 *
 * @note Error Checking Pattern:
 *       - Use `result != 0` to check for errors (standard C convention)
 *       - Use `result == 0` (or `!result`) to check for success
 *       - Use `samples_decoded > 0` to check if samples were decoded
 *       - Use `samples_decoded == 0` to check if more input data is needed
 *
 * Success code: OGG_OPUS_OK (0)
 * Error codes: All negative values (< 0)
 */
enum OggOpusResult : int8_t {
    // Success code
    OGG_OPUS_OK = 0,  ///< Success (check samples_decoded output parameter)

    // Input/Stream errors (invalid Ogg container or stream structure)
    OGG_OPUS_INPUT_INVALID = -1,  ///< Invalid or unsupported Ogg/Opus stream, or the packet in
                                  ///< flight missing from the input

    // Decoder state errors (initialization issues)
    OGG_OPUS_NOT_INITIALIZED = -2,  ///< Decoder not initialized

    // Resource errors (memory and buffer issues)
    OGG_OPUS_ALLOCATION_FAILED = -4,        ///< Memory allocation failed
    OGG_OPUS_OUTPUT_BUFFER_TOO_SMALL = -5,  ///< Output buffer below 20 ms (mono/stereo, nothing
                                            ///< consumed), or below the packet (multistream:
                                            ///< the packet is dropped)

    // Opus decode errors (issues from the Opus decoder itself)
    OGG_OPUS_DECODE_ERROR = -6  ///< Opus decode failed (corrupted/invalid packet)
};

/**
 * @brief Streaming Ogg Opus Decoder
 *
 * This class provides a high-level interface for decoding Opus audio
 * from Ogg container streams. It handles:
 * - Ogg container parsing (pages, packets, segments)
 * - OpusHead and OpusTags header parsing
 * - Streaming decode with user-managed buffers
 * - Minimal internal buffering: only when packets span pages or input is incomplete
 *
 * @warning Thread Safety: This class is NOT thread-safe. Each decoder instance
 *          must be accessed from only one thread at a time. If you need to decode
 *          multiple streams concurrently, create separate decoder instances for
 *          each thread. Do not share a single decoder instance between multiple
 *          threads without external synchronization.
 *
 * @note Lazy Allocation: The constructor always succeeds and does not allocate
 *       any resources. Allocation is deferred to decode() and staged as the
 *       stream is parsed: the OggDemuxer buffers on the first call, OpusHead when
 *       the header is parsed, and the Opus decoder state once audio decoding
 *       begins. For multistream the libopus decoder state is created by the first
 *       decode() call after the headers, before it reads any audio; for mono/stereo
 *       it is created on the first audio packet.
 *
 *       **While allocating**: Any of these early decode() calls may return
 *       OGG_OPUS_ALLOCATION_FAILED if memory allocation fails (PSRAM or internal
 *       RAM). The decoder leaves that resource uninitialized, and subsequent
 *       calls retry the allocation. A multistream state allocation failure
 *       consumes no input (bytes_consumed is 0), so the retry loses no audio. A
 *       mono/stereo one discards the audio packet that call read, so each failed
 *       attempt loses another packet.
 *
 *       **The pseudostack**: libopus allocates its pseudostack on the first
 *       libopus call on a thread that needs it, such as an encode or decode (once
 *       per process in NONTHREADSAFE_PSEUDOSTACK mode). If that fails, decode()
 *       returns OGG_OPUS_ALLOCATION_FAILED before it reads any input or resumes a
 *       packet in flight, consuming nothing, so the retry loses no audio. Any call
 *       after the headers can see this on a thread that has no pseudostack yet,
 *       including after reset() or when the decoder moves to a new thread. To
 *       rule it out, call opus_ensure_pseudostack() (opus.h) on the decoding
 *       thread before decoding.
 *
 *       **Subsequent calls**: Once the decoder state is allocated, decode()
 *       never returns OGG_OPUS_ALLOCATION_FAILED again, except for the
 *       pseudostack on a thread that has none yet. Nothing is allocated for
 *       output, whatever the output buffer size: it goes straight into your
 *       buffer. The Ogg demuxer's buffer can still grow, for a packet split
 *       across pages or input chunks.
 *
 *       **Across reset()**: Allocations live until the decoder is destroyed.
 *       reset() keeps them, and the next stream reuses them, so decoding the
 *       same kind of stream again allocates nothing. Memory grows only when a
 *       later stream needs more than any before it (mono then stereo, or a
 *       multistream layout with more streams), and only then can decode()
 *       return OGG_OPUS_ALLOCATION_FAILED after reset(), apart from the
 *       pseudostack on a thread that has none yet. To release the memory,
 *       destroy the decoder.
 *
 * @note Multistream and the pseudostack: every stream with a channel mapping
 *       family other than 0 decodes through libopus' multistream API, including
 *       a mono or stereo one. That needs more pseudostack than mono/stereo
 *       decoding (40960 bytes fixed-point, 69632 floating-point; see "Pseudostack
 *       Sizing" in the README), and libopus does not bounds-check it. When
 *       the configured size (CONFIG_OPUS_PSEUDOSTACK_SIZE on ESP-IDF,
 *       OPUS_PSEUDOSTACK_SIZE on the host) is smaller, decode() rejects such a stream at
 *       its OpusHead with OGG_OPUS_INPUT_INVALID, before any audio is decoded.
 *       The rejection sticks: every later decode() returns the same error and
 *       consumes nothing until reset(). The alloca allocation mode has no
 *       pseudostack and is not checked.
 *
 * @note Output buffer size: for mono and stereo streams (channel mapping
 *       family 0), pass at least 20 ms of output at the output sample rate on
 *       every call (sample_rate / 50 * get_channels() * 2 bytes) and advance the
 *       input by bytes_consumed. That always works, with no allocation for
 *       output (the decoder state is allocated once, and the demuxer's buffer
 *       grows only for a packet split across pages or input chunks). Before
 *       the OpusHead is parsed the channel count is
 *       unknown; 20 ms of stereo at the output rate (3840 bytes at 48 kHz)
 *       always works for these streams, and calls that only parse headers take
 *       any buffer. Multistream streams (more than two channels, or a channel
 *       mapping family other than 0) are the exception: they decode whole
 *       packets, so the buffer must hold the whole packet: size it for 120 ms
 *       of every channel (sample_rate * 3 / 25 * get_channels() * 2 bytes)
 *       before the first audio. A packet that doesn't fit is consumed and
 *       dropped with OGG_OPUS_OUTPUT_BUFFER_TOO_SMALL, and
 *       get_required_output_buffer_size() then gives the size it needed.
 *
 * Usage:
 * 1. Create decoder instance (constructor always succeeds)
 * 2. Call decode() with chunks of Ogg Opus data and an output buffer of at least 20 ms
 * 3. Check return value using standard C convention: result != 0 means error
 * 4. Check samples_decoded to see if you got audio samples
 * 5. Advance input pointer by bytes_consumed
 * 6. Repeat until stream is complete
 *
 * Example:
 * @code
 * OggOpusDecoder decoder;  // Constructor always succeeds
 * int16_t pcm_buffer[960 * 2];  // 20 ms stereo @ 48 kHz: works for any mono/stereo stream
 *
 * while (have_data) {
 *     size_t consumed, samples;
 *     OggOpusResult result = decoder.decode(
 *         input_ptr, input_len,
 *         reinterpret_cast<uint8_t*>(pcm_buffer), sizeof(pcm_buffer),
 *         consumed, samples
 *     );
 *
 *     // Standard C error checking
 *     if (result != 0) {
 *         // Handle error (allocation failure, invalid stream, etc.)
 *         break;
 *     }
 *
 *     // Success! Check if we got samples
 *     if (samples > 0) {
 *         // Process PCM samples (per channel)
 *         process_audio(pcm_buffer, samples);
 *     }
 *     // else: samples == 0 means need more input data
 *
 *     // Advance only by what was consumed: a packet still being output stays in the input
 *     input_ptr += consumed;
 *     input_len -= consumed;
 * }
 *
 * // At the end of the input, write the rest of the packet in flight
 * while (decoder.get_pending_samples() > 0) {
 *     size_t consumed, samples;
 *     if (decoder.decode(input_len > 0 ? input_ptr : nullptr, input_len,
 *                        reinterpret_cast<uint8_t*>(pcm_buffer), sizeof(pcm_buffer),
 *                        consumed, samples) != 0) {
 *         break;
 *     }
 *     process_audio(pcm_buffer, samples);
 *     input_ptr += consumed;
 *     input_len -= consumed;
 * }
 * @endcode
 */
class OggOpusDecoder {
public:
    /**
     * @brief Construct a new Ogg Opus Decoder
     *
     * The constructor always succeeds and does not allocate any resources.
     * All allocations are deferred to decode() and staged as the stream is
     * parsed (see the class-level Lazy Allocation note).
     *
     * @param enable_crc Enable CRC32 validation of Ogg pages (default false)
     * @param sample_rate Output sample rate in Hz. Must be one of: 8000, 12000,
     *                    16000, 24000, 48000. Default is 48000 (native Opus rate).
     *                    Lower rates reduce CPU usage but lose high-frequency content.
     * @param channels Output channel count. 0 = use file's channel count (default).
     *                 1 = mono, 2 = stereo. The Opus decoder handles mixing/duplication.
     *
     * @note This constructor is guaranteed not to fail. Resource allocation is
     *       deferred to decode(), which can return OGG_OPUS_ALLOCATION_FAILED if
     *       memory allocation fails (see the class-level Lazy Allocation note).
     *
     * @note CRC Validation: When enabled, all Ogg pages are validated
     *       using CRC32 checksums as recommended by RFC 3533. Disabling CRC
     *       validation can provide a performance improvement but sacrifices
     *       data integrity checking. Only disable CRC for trusted sources (local
     *       files) or when performance is critical and corruption detection is
     *       not required.
     */
    explicit OggOpusDecoder(bool enable_crc = false,
                            uint32_t sample_rate = OPUS_DEFAULT_SAMPLE_RATE, uint8_t channels = 0);

    /**
     * @brief Destroy the decoder and free resources
     */
    ~OggOpusDecoder();

    /**
     * @brief Decode Ogg Opus data and output PCM samples
     *
     * This method processes input data, parsing Ogg pages and packets,
     * and decoding Opus frames to PCM output.
     *
     * For mono and stereo streams the output buffer must hold at least 20 ms (see the
     * class-level Output buffer size note). If a packet does not fit, the call decodes whole
     * units of it (an Opus frame, or a 20 ms part of a 40 or 60 ms SILK frame) while the next
     * one fits, and the rest stays pending. Pre-skip and end trimming apply to each call's
     * output: a call whose decoded audio is all pre-skip keeps decoding the packet into the same
     * buffer, so a call returns no samples only when nothing of the packet is left to show.
     * While get_pending_samples() is nonzero, decode() outputs more of that packet and reads no
     * new packet. Its bytes are not copied: when they are in your input, they stay unconsumed
     * (bytes_consumed stops at the packet's start) until the packet is decoded, so keep passing
     * all of your unconsumed input, as after any call, and it is read from there. Passing at
     * least what you passed before, less bytes_consumed, always does; a prefix shorter than the
     * packet doesn't. After the last input, keep calling, with what is left of the input
     * (nullptr and input_len 0 once it is all consumed), until get_pending_samples() is 0, or
     * the end of the stream is lost. A call that needs the packet's bytes and doesn't get them
     * (too few bytes, or another TOC byte at the start) returns OGG_OPUS_INPUT_INVALID,
     * consuming nothing, with the packet still in flight. Only the length and the TOC byte are
     * checked: other input in the packet's place can't be detected and corrupts the audio.
     *
     * A packet the stream rejects (an invalid granule position, say) is still decoded to its
     * end, into the output buffer, so the decoder history stays the stream's; then the call
     * returns the rejection. The output buffer's contents are unspecified after any error.
     *
     * @note Multistream streams (more than two channels, or a channel mapping family other than
     *       0) are the exception: they decode whole packets, so the buffer must hold the whole
     *       packet (120 ms of every channel holds any). A packet that doesn't fit is consumed and
     *       dropped with OGG_OPUS_OUTPUT_BUFFER_TOO_SMALL; retrying doesn't bring it back.
     *
     * @param input Pointer to input Ogg Opus data (may be nullptr only when input_len is 0).
     *              Must not overlap output: most packets are decoded straight from it.
     * @param input_len Number of bytes available in input
     * @param output Pointer to output buffer for PCM samples (must not be nullptr).
     *               The buffer should be aligned for int16_t access. Currently outputs
     *               16-bit signed PCM samples (int16_t).
     * @param output_size Number of bytes available in output buffer: once decoding begins, at
     *                    least 20 ms (sample rate / 50 * get_channels() * 2 bytes) for mono and
     *                    stereo streams, and the whole packet (up to 120 ms of every channel)
     *                    for multistream ones. Calls that only parse headers take any size.
     * @param bytes_consumed [OUT] Number of input bytes consumed (may be buffered internally).
     *                       A packet still being decoded from the input is left unconsumed.
     * @param samples_decoded [OUT] Number of PCM samples decoded (per channel)
     *
     * @return OggOpusResult result code
     *         - 0 (OGG_OPUS_OK): Success (check samples_decoded to see if you got samples)
     *         - Negative values: Error occurred
     *           - OGG_OPUS_ALLOCATION_FAILED: Memory allocation failed: while setting
     *             up the stream (multistream on the first call after the headers,
     *             mono/stereo on the first audio packet), or for libopus' pseudostack on
     *             a thread that has none yet, consuming nothing. See the class-level Lazy
     *             Allocation note.
     *           - OGG_OPUS_OUTPUT_BUFFER_TOO_SMALL: Output buffer below 20 ms (mono and
     *             stereo; consumes nothing) or below the packet (multistream; the packet
     *             is consumed and dropped)
     *           - OGG_OPUS_INPUT_INVALID: Invalid stream, or one this build can't
     *             decode: an unsupported multistream layout, or a stream that needs the
     *             multistream decoder (channel mapping family other than 0) when the
     *             configured pseudostack is too small for it. The latter is returned by
     *             the call that reads the OpusHead, and then by every call until reset(),
     *             each consuming no input (see the class-level note). Also a call that
     *             doesn't pass the packet in flight left in the input (consuming nothing;
     *             see above).
     *           - OGG_OPUS_DECODE_*: Opus decode errors (see OggOpusResult enum)
     *
     * @note **Lazy Allocation**: decode() allocates internal resources (~128KB
     *       total, preferring PSRAM on ESP32) as the stream is parsed: the demuxer
     *       first, then the Opus decoder state once audio decoding begins
     *       (deferred to the first audio packet for mono/stereo). If an allocation
     *       fails, returns OGG_OPUS_ALLOCATION_FAILED and leaves that resource
     *       uninitialized; subsequent calls retry until it succeeds (for
     *       mono/stereo, the packet that call read is discarded; see the
     *       class-level Lazy Allocation note). libopus' pseudostack is allocated
     *       the same way, once per thread, and a failure there consumes no input.
     *       Advance the input by bytes_consumed before retrying, as after any call.
     *
     * @note **Parameter Validation**: input may be null only when input_len is 0. The output
     *       pointer may be null during header parsing but not once decoding begins.
     *
     * @note The user must advance the input pointer by bytes_consumed before
     *       calling decode() again.
     * @note output_size is in bytes; samples_decoded is per channel.
     * @note Can handle arbitrarily small input chunks (even 1 byte at a time)
     *       thanks to internal header staging buffer.
     */
    MICRO_OPUS_NODISCARD OggOpusResult decode(const uint8_t* input, size_t input_len,
                                              uint8_t* output, size_t output_size,
                                              size_t& bytes_consumed, size_t& samples_decoded);

    /**
     * @brief Get the sample rate of the decoded audio
     *
     * @return Sample rate in Hz (48000, 24000, 16000, 12000, or 8000)
     *         Returns 0 if header not yet parsed
     *
     * @note This is the decoder's sample rate, not the original input
     *       sample rate (which is stored in OpusHead for informational purposes)
     */
    uint32_t get_sample_rate() const;

    /**
     * @brief Get the number of channels
     *
     * @return Number of channels (1 for mono, 2 for stereo, etc.)
     *         Returns 0 if header not yet parsed
     */
    uint8_t get_channels() const;

    /**
     * @brief Get the bit depth of decoded samples
     *
     * @return Bit depth (always 16 for int16_t output samples)
     */
    uint8_t get_bit_depth() const;

    /**
     * @brief Get the number of bytes per sample
     *
     * @return Bytes per sample (always 2 for int16_t output samples)
     */
    uint8_t get_bytes_per_sample() const;

    /**
     * @brief Get the pre-skip value
     *
     * Pre-skip is the number of samples (at 48kHz) that should be
     * discarded from the beginning of the stream.
     *
     * @return Pre-skip samples at 48kHz, or 0 if header not yet parsed
     */
    uint16_t get_pre_skip() const;

    /**
     * @brief Get the output gain
     *
     * Output gain in Q7.8 dB units. Divide by 256.0 to get dB.
     *
     * @return Output gain, or 0 if header not yet parsed
     */
    int16_t get_output_gain() const;

    /**
     * @brief Get the samples (per channel) of the current packet not yet output
     *
     * Nonzero only when the output buffer was smaller than the packet; see decode(). These are
     * units of the packet not yet decoded, never decoded audio held back. Excludes samples that
     * gapless trimming will drop.
     *
     * @return Pending samples per channel, or 0 when nothing is pending
     */
    size_t get_pending_samples() const;

    /**
     * @brief Get the output buffer size that holds the last packet in one call
     *
     * This method returns the buffer size (in bytes) for the most recently processed audio
     * packet. After a multistream OGG_OPUS_OUTPUT_BUFFER_TOO_SMALL it is the size the dropped
     * packet needed; mono and stereo streams take any buffer of at least 20 ms (see decode()).
     *
     * The returned value accounts for:
     * - Number of samples in the packet (based on frame size and frame count)
     * - Number of output channels
     * - Sample size (sizeof(int16_t) = 2 bytes)
     *
     * @return Required buffer size in bytes, or 0 if no audio packet has been
     *         processed yet (i.e., still parsing headers)
     *
     * @note This value is updated each time an audio packet is processed,
     *       regardless of whether decoding succeeded or failed.
     */
    size_t get_required_output_buffer_size() const;

    /**
     * @brief Check if the stream headers have been parsed
     *
     * @return true once OpusHead and OpusTags are parsed; audio decoding (and, for
     *         multistream, the decoder state allocation) begins on the next decode()
     */
    bool is_initialized() const;

    /**
     * @brief Reset the decoder state
     *
     * Resets all internal state, allowing the decoder to be reused for a new
     * stream, which may have a different channel count or channel mapping. All
     * allocated memory is kept: the demuxer's buffers, the parsed header, and
     * the Opus decoder state, which the next stream's OpusHead sets up again in
     * place. A subsequent decode() allocates, and so can return
     * OGG_OPUS_ALLOCATION_FAILED, only if the new stream needs more memory than
     * any stream before it, or if it runs on a thread that has no libopus
     * pseudostack yet.
     *
     * @note To release the memory, destroy the decoder instance.
     */
    void reset();

#ifdef MICRO_OGG_DEMUXER_DEBUG
    /**
     * @brief Get debug state from demuxer (for debugging only)
     */
    void get_demuxer_debug_state(int& state, bool& assembling, bool& skipping, size_t& packet_size,
                                 size_t& body_consumed, uint8_t& seg_index,
                                 uint8_t& seg_count) const;

    /**
     * @brief Get zero-copy statistics from the internal OggDemuxer
     *
     * @param zero_copy_count Output: number of packets returned via zero-copy
     * @param buffered_count Output: number of packets that required buffering
     *
     * @note These statistics track all packets demuxed, including headers (OpusHead/OpusTags)
     */
    void get_demuxer_stats(size_t& zero_copy_count, size_t& buffered_count) const;

    /**
     * @brief Get buffer statistics from the internal OggDemuxer
     *
     * @param current_capacity Output: current internal buffer capacity in bytes
     * @param max_capacity Output: maximum internal buffer capacity reached in bytes
     */
    void get_buffer_stats(size_t& current_capacity, size_t& max_capacity) const;
#endif  // MICRO_OGG_DEMUXER_DEBUG

private:
    // Disable copy and assignment
    OggOpusDecoder(const OggOpusDecoder&) = delete;
    OggOpusDecoder& operator=(const OggOpusDecoder&) = delete;

    // Internal packet processing
    OggOpusResult process_packet(const micro_ogg::OggPacket& packet, uint8_t* output,
                                 size_t output_size, size_t& samples_decoded);

    // Page boundary tracking for RFC 7845 packet isolation validation
    void update_page_tracking(bool is_last_on_page);

    // Granule position validation helper (RFC 7845 compliance)
    OggOpusResult validate_granule_position(int64_t granule_pos, size_t decoded_samples,
                                            bool is_eos, bool is_last_on_page);

    // Per-packet bookkeeping; sets the packet's visible range (pre-skip and end trimming)
    OggOpusResult open_packet_window(size_t packet_samples, int64_t granule_pos, bool is_eos,
                                     bool is_last_on_page);

    // Write the packet in flight within its visible range. first_piece_bytes is what the packet's
    // first decode already wrote to the start of output (0 when resuming). packet is the packet's
    // bytes, which the packet decoder reads while units of it are left to decode.
    OggOpusResult emit_audio(size_t first_piece_bytes, const uint8_t* packet, size_t packet_len,
                             uint8_t* output, size_t output_size, size_t& samples_decoded);

    // Smallest output buffer an audio call takes: 20 ms for mono/stereo, one frame for multistream
    // (which checks each packet against get_required_output_buffer_size())
    size_t min_output_bytes() const;

    // Set up the decoder backend for the parsed OpusHead. decode() calls it once the headers are
    // done and before it reads any audio, so a failure consumes no input and is retried.
    OggOpusResult create_opus_decoder(uint8_t output_channels);

    // Stream through OpusTags using get_next_data() to avoid internal buffering
    OggOpusResult stream_opus_tags(const uint8_t* input, size_t input_len, size_t& bytes_consumed);

    // Convert demuxer error to OggOpusResult with optional error logging
    OggOpusResult handle_demuxer_error(micro_ogg::OggDemuxResult result);

    // State handlers
    OggOpusResult handle_opus_head_packet(const uint8_t* packet_data, size_t packet_len,
                                          int64_t granule_pos, bool is_bos, bool is_last_on_page);
    OggOpusResult handle_audio_packet(const uint8_t* packet_data, size_t packet_len,
                                      int64_t granule_pos, bool is_eos, bool is_last_on_page,
                                      uint8_t* output, size_t output_size, size_t& samples_decoded);

    // Internal state machine
    enum State : uint8_t {
        STATE_EXPECT_OPUS_HEAD,
        STATE_EXPECT_OPUS_TAGS,
        STATE_STREAMING_OPUS_TAGS,  // Streaming through OpusTags via get_next_data()
        STATE_DECODING
    };

    // =======================================================================
    // Member variables ordered by size (largest to smallest) to minimize padding
    // =======================================================================

    // --- Pointer-sized members (8 bytes on 64-bit) ---

    // Ogg demuxer
    std::unique_ptr<micro_ogg::OggDemuxer> ogg_demuxer_;

    // Opus header info
    std::unique_ptr<OpusHead> opus_head_;

    // Opus decode backends. Only one is active at a time, selected by channel mapping family:
    // - packet_decoder_ for channel_mapping == 0 (mono/stereo), via the raw-packet decoder
    // - opus_ms_decoder_ for channel_mapping != 0 (multistream with a channel mapping table);
    //   nullptr whenever the current stream is not multistream
    // Both are kept across reset(), so a stream of the other kind leaves one idle.
    std::unique_ptr<OpusPacketDecoder> packet_decoder_;
    OpusMSDecoder* opus_ms_decoder_{nullptr};  // Points into ms_state_ once initialized

    // Bytes of the packet in flight when they are in the demuxer's buffer (see
    // packet_in_flight_)
    const uint8_t* flight_packet_{nullptr};

    // Multistream decoder memory (OPUS_STATE heap preference), kept across reset() and grown only
    // for a stream with more streams or coupled streams than any before it
    void* ms_state_{nullptr};

    // --- 64-bit members ---

    // Pre-skip tracking
    uint64_t samples_decoded_total_{0};

    // Granule position tracking for validation (RFC 7845 Section 4)
    int64_t last_granule_position_{0};

    // End trimming: granule position from previous page (for calculating page sample delta)
    int64_t prev_page_granule_position_{0};

    // End trimming: cumulative samples decoded on current page (at output sample rate)
    size_t samples_on_current_page_{0};

    // RFC 7845 Section 4: Total size across all continuation pages
    size_t opus_tags_accumulated_size_{0};

    // Required output buffer size for the last audio packet (in bytes)
    size_t last_required_buffer_bytes_{0};

    // Bytes allocated at ms_state_
    size_t ms_state_capacity_{0};

    // Length of the packet in flight, which the packet decoder needs passed again while units of
    // it are left (packet_in_flight_): checked against the input here, and exactly what is
    // consumed once the packet no longer needs its bytes
    size_t flight_packet_len_{0};

    // Packet in flight, in samples per channel: visible range [window_lo_, window_hi_) and the
    // samples pulled from the Opus decoder so far
    size_t window_lo_{0};
    size_t window_hi_{0};
    size_t window_pos_{0};

    // RFC 7845 Section 4: First audio data page granule position validation
    // Tracks total samples that complete on the first audio data page
    // -1 = not yet on first audio page, 0+ = accumulating samples, validated after first page
    // completes
    int64_t first_audio_page_samples_{-1};

    // --- 32-bit members ---

    State state_{STATE_EXPECT_OPUS_HEAD};

    // Decoder parameters
    uint32_t sample_rate_{OPUS_DEFAULT_SAMPLE_RATE};

    // --- 8-bit / bool members ---

    // Ogg demuxer configuration
    bool enable_crc_;  // CRC validation setting (passed to OggDemuxer)

    // Output channel count (0 = use file's channel count)
    uint8_t channels_{0};

    // Resolved output channel count (set after OpusHead parsing)
    uint8_t output_channels_{0};

    // Pre-skip tracking
    bool pre_skip_applied_{false};

    // Units of a packet are left to decode, from its bytes: at flight_packet_ (the demuxer's
    // buffer, untouched until the next packet is read) or, with flight_in_input_, at the start of
    // the caller's input, left unconsumed until the packet is decoded. No new packet is read until
    // it clears.
    bool packet_in_flight_{false};
    bool flight_in_input_{false};  // The packet's bytes are at the start of the caller's input

    // TOC byte of the packet in flight, checked against the input that should start with it.
    // The packet decoder checks it too, but this decoder must check the input before passing it
    // on, so that a refusal consumes nothing.
    uint8_t flight_packet_toc_{0};

    // The backend for the current stream is set up (decode() does it once the headers are parsed,
    // retrying until it succeeds). Separate from the backend pointers, which survive reset().
    bool backend_ready_{false};

    // The stream's OpusHead needs the multistream decoder and the configured pseudostack is too
    // small for it. decode() returns OGG_OPUS_INPUT_INVALID without consuming input until reset().
    bool stream_rejected_{false};

    // RFC 7845 Section 4: Track header packets
    bool has_seen_opus_head_{false};
    bool has_seen_opus_tags_{false};

    // OpusTags magic signature staging buffer for streaming validation
    // Accumulates the first 8 bytes ("OpusTags") across get_next_data() calls
    uint8_t opus_tags_magic_buf_[8]{};
    uint8_t opus_tags_magic_len_{0};

    // RFC 7845 Section 4: Track packets per page for isolation validation
    uint8_t packets_on_current_page_{0};

    // RFC 7845 Section 3: End of stream validation
    // "There MUST NOT be any more pages in an Opus logical bitstream after a page marked 'end of
    // stream'."
    bool eos_seen_{false};
};

}  // namespace micro_opus

#endif  // OGG_OPUS_DECODER_H
