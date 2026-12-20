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

/* Pseudostack probe shim (measurement tool only, never linked into the component)
 *
 * Lets the probe hand libopus a pseudostack buffer of its own instead of the lazily allocated
 * GLOBAL_STACK_SIZE one, and lets it set where the overflow check fires. It relies on two
 * properties of the THREADSAFE_PSEUDOSTACK patch:
 *
 *  - ALLOC_STACK only allocates when the thread's global_stack is NULL, so presetting
 *    global_stack (and scratch_ptr) makes libopus use our buffer.
 *  - With ENABLE_HARDENING, PUSH aborts through CELT_FATAL once an allocation would end past
 *    scratch_ptr + GLOBAL_STACK_SIZE. Setting scratch_ptr = base + limit - GLOBAL_STACK_SIZE moves
 *    that bound to base + limit, for any limit we like, at run time.
 *
 * The library must be built with ENABLE_HARDENING and OVERRIDE_celt_fatal; this file supplies
 * celt_fatal() and turns an overflow inside a guarded call into a longjmp back to the caller.
 *
 * Every top-level libopus entry point restores global_stack to the value it found, so swapping
 * buffers between calls (probe buffer vs. the auxiliary one used for producing test audio) is safe.
 */
#ifndef PROBE_SHIM_H
#define PROBE_SHIM_H

#include <stddef.h>
#include <stdint.h>

/* probe_shim.c's scratch_ptr, global_stack and celt_fatal get the library's mopus_ names */
#include "opus_symbol_prefix_internal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* GLOBAL_STACK_SIZE the library was compiled with; the bound arithmetic depends on it. */
size_t probe_global_stack_size(void);

/* A pseudostack: a buffer and the offset at which PUSH must fail. */
typedef struct {
    char* base;
    size_t limit;
} probe_stack_t;

/* Make `stack` this thread's pseudostack (global_stack = base, bound = base + limit). */
void probe_stack_install(const probe_stack_t* stack);

/* Fill [base, base + size) with the paint pattern. */
void probe_stack_paint(char* base, size_t size);

/* Bytes from base to the highest byte that no longer holds the paint pattern. */
size_t probe_stack_painted_hwm(const char* base, size_t size);

/* Outcome of a guarded call. */
typedef enum {
    PROBE_CALL_OK = 0,
    PROBE_CALL_OVERFLOW = 1, /* PUSH crossed the installed bound */
    PROBE_CALL_FATAL = 2,    /* some other hardening check fired (a real bug) */
} probe_call_status_t;

/* Run fn(ctx) so that a CELT_FATAL inside it returns here instead of aborting. fn's return value
 * goes to *ret when the call completes. After an overflow or fatal the pseudostack pointer is reset
 * to the installed base, and the libopus object the call was using must be discarded.
 *
 * fn must not own anything with a destructor: the longjmp skips its frame. */
probe_call_status_t probe_guarded_call(int (*fn)(void* ctx), void* ctx, int* ret);

/* Message of the last fatal on this thread (for PROBE_CALL_FATAL reports). */
const char* probe_last_fatal(void);

#ifdef __cplusplus
}
#endif

#endif /* PROBE_SHIM_H */
