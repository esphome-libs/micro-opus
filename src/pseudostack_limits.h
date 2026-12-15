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

/* Pseudostack limits
 * The pseudostack size this build was configured with and what the decoders need from it, so a
 * stream that would overflow it is rejected before any audio is decoded, and a decode path that
 * would overflow it is not taken (libopus never checks).
 *
 * The size comes from GLOBAL_STACK_SIZE: CONFIG_OPUS_PSEUDOSTACK_SIZE on ESP-IDF
 * (cmake/esp-idf.cmake), OPUS_PSEUDOSTACK_SIZE on the host (cmake/host.cmake). The needs are the
 * measured sizes in the README's "Pseudostack Sizing" table; keep the two in step.
 */

#pragma once

#include <cstddef>

namespace micro_opus {

#if defined(THREADSAFE_PSEUDOSTACK) || defined(NONTHREADSAFE_PSEUDOSTACK)

#ifdef GLOBAL_STACK_SIZE
constexpr size_t PSEUDOSTACK_SIZE = GLOBAL_STACK_SIZE;
#else
// Both micro-opus builds define GLOBAL_STACK_SIZE; this mirrors libopus' own fallback (celt/arch.h)
// for a build that doesn't.
constexpr size_t PSEUDOSTACK_SIZE = 120000;
#endif

// "Decode through the multistream API" in the README's Pseudostack Sizing table. OggOpusDecoder
// takes that path for every channel mapping family other than 0, whatever the channel count.
#ifdef FIXED_POINT
constexpr size_t MULTISTREAM_DECODE_PSEUDOSTACK_NEED = 40960;
#else
constexpr size_t MULTISTREAM_DECODE_PSEUDOSTACK_NEED = 69632;
#endif

constexpr bool MULTISTREAM_DECODE_FITS_PSEUDOSTACK =
    PSEUDOSTACK_SIZE >= MULTISTREAM_DECODE_PSEUDOSTACK_NEED;

// "Decode a whole 120 ms packet in one call" in the README's Pseudostack Sizing table: what
// OpusPacketDecoder's fast path (one opus_decode() call for a packet that fits the output buffer)
// needs. In floating point opus_decode() converts through a float copy of everything it decodes,
// so the need grows with the packet; below this size OpusPacketDecoder always decodes one Opus
// frame at a time, which needs only the "Decode to mono or stereo output" row. In fixed point the
// rows are the same and the Kconfig minimum covers them, so the fast path is always taken.
#ifdef FIXED_POINT
constexpr bool WHOLE_PACKET_DECODE_FITS_PSEUDOSTACK = true;
#else
constexpr size_t WHOLE_PACKET_DECODE_PSEUDOSTACK_NEED = 69632;
constexpr bool WHOLE_PACKET_DECODE_FITS_PSEUDOSTACK =
    PSEUDOSTACK_SIZE >= WHOLE_PACKET_DECODE_PSEUDOSTACK_NEED;
#endif

#else

// alloca / VAR_ARRAYS: working memory comes from the calling task's stack, which micro-opus can't
// see, so there is nothing to check. Multistream streams are decoded. The decode path is the
// cheaper one, though: floating point decodes one Opus frame at a time, so the README's decode rows
// size the task stack whatever the output buffer (a whole 120 ms packet would put its ~46 KB float
// copy there).
constexpr bool MULTISTREAM_DECODE_FITS_PSEUDOSTACK = true;
#ifdef FIXED_POINT
constexpr bool WHOLE_PACKET_DECODE_FITS_PSEUDOSTACK = true;
#else
constexpr bool WHOLE_PACKET_DECODE_FITS_PSEUDOSTACK = false;
#endif

#endif

}  // namespace micro_opus
