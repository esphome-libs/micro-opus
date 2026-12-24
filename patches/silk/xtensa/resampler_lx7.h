/***********************************************************************
Copyright (C) 2025 Xiph.Org Foundation and contributors.
Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions
are met:
- Redistributions of source code must retain the above copyright notice,
this list of conditions and the following disclaimer.
- Redistributions in binary form must reproduce the above copyright
notice, this list of conditions and the following disclaimer in the
documentation and/or other materials provided with the distribution.
- Neither the name of Internet Society, IETF or IETF Trust, nor the
names of specific contributors, may be used to endorse or promote
products derived from this software without specific prior written
permission.
THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
POSSIBILITY OF SUCH DAMAGE.
***********************************************************************/

#ifndef SILK_RESAMPLER_LX7_H
#define SILK_RESAMPLER_LX7_H

#include <xtensa/config/core-isa.h>

/* The ESP32-S2 has no MAC16 unit and keeps the C macros */
#if XCHAL_HAVE_MAC16

/* Sums of 16-bit products on the MAC16 unit, for the resampler's FIR filter. GCC uses these
   instructions itself, but not with a factor that stays in a register across the loop, and never
   with the high half of one. "A" is the accumulator: GCC still schedules the instructions and
   assigns the registers. Only for sums, as reading the accumulator takes an instruction. */

#undef silk_SMULBB
static OPUS_INLINE opus_int32 silk_SMULBB_lx7(opus_int32 a32, opus_int32 b32) {
    opus_int32 res;
    __asm__("mul.aa.ll %1, %2\n\t" : "=A"(res) : "r"(a32), "r"(b32));
    return res;
}
#define silk_SMULBB(a32, b32) (silk_SMULBB_lx7(a32, b32))

#undef silk_SMLABB
static OPUS_INLINE opus_int32 silk_SMLABB_lx7(opus_int32 a32, opus_int32 b32, opus_int32 c32) {
    __asm__("mula.aa.ll %1, %2\n\t" : "+A"(a32) : "r"(b32), "r"(c32));
    return a32;
}
#define silk_SMLABB(a32, b32, c32) (silk_SMLABB_lx7(a32, b32, c32))

#undef silk_SMLABT
static OPUS_INLINE opus_int32 silk_SMLABT_lx7(opus_int32 a32, opus_int32 b32, opus_int32 c32) {
    __asm__("mula.aa.lh %1, %2\n\t" : "+A"(a32) : "r"(b32), "r"(c32));
    return a32;
}
#define silk_SMLABT(a32, b32, c32) (silk_SMLABT_lx7(a32, b32, c32))

#endif /* XCHAL_HAVE_MAC16 */

#endif /* SILK_RESAMPLER_LX7_H */
