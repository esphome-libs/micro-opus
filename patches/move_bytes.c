/* Copyright (C) 2026 Xiph.Org Foundation contributors */
/*
   Redistribution and use in source and binary forms, with or without
   modification, are permitted provided that the following conditions
   are met:

   - Redistributions of source code must retain the above copyright
   notice, this list of conditions and the following disclaimer.

   - Redistributions in binary form must reproduce the above copyright
   notice, this list of conditions and the following disclaimer in the
   documentation and/or other materials provided with the distribution.

   THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
   ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
   LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
   A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER
   OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
   EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
   PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
   PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
   LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
   NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
   SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*/

#include "move_bytes.h"

#include <stdint.h>
#include <string.h>

#define OPUS_MOVE_MIN_PIECE 64 /* Below this distance, leave the move to memmove() */

/* Regions that overlap are copied in pieces no longer than the distance between them: a piece never
 * overlaps its own source, and the order of the pieces reads each part of the source before it is
 * overwritten.
 */
void opus_move_bytes(void* dst, const void* src, size_t size) {
    unsigned char* to = (unsigned char*)dst;
    const unsigned char* from = (const unsigned char*)src;
    const int down = (uintptr_t)to < (uintptr_t)from;
    const size_t distance =
        down ? (uintptr_t)from - (uintptr_t)to : (uintptr_t)to - (uintptr_t)from;

    if (distance < size && distance < OPUS_MOVE_MIN_PIECE) {
        memmove(to, from, size);
        return;
    }
    while (size > distance) {
        size -= distance;
        if (down) {
            memcpy(to, from, distance);
            to += distance;
            from += distance;
        } else {
            memcpy(to + size, from + size, distance);
        }
    }
    memcpy(to, from, size);
}
