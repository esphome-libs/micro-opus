/* Copyright (C) 2025 Xiph.Org Foundation contributors */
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

/* Thread-local pseudostack for THREADSAFE_PSEUDOSTACK mode
 *
 * This module provides:
 * 1. _Thread_local pseudostack pointers (scratch_ptr, global_stack) for zero-overhead access
 * 2. Automatic cleanup via pthread TLS destructor when threads exit
 *
 * The pseudostack pointers are accessed directly by the PUSH/ALLOC macros in stack_alloc.h.
 * Cleanup registration uses pthread TLS solely for the destructor callback.
 */
#ifndef THREAD_LOCAL_STACK_H
#define THREAD_LOCAL_STACK_H

#include <stddef.h>

/* Renames the functions below and the pseudostack pointers to their mopus_ names */
#include "opus_symbol_prefix_internal.h"

/* Register a pseudostack buffer for automatic cleanup when the thread exits.
 * Uses pthread TLS with a destructor callback to free the buffer.
 * Called once per thread, when the pseudostack is allocated.
 */
void register_pseudostack_for_cleanup(char* buffer);

/* Allocate a pseudostack of 'size' bytes and register it for cleanup.
 * Called from the ALLOC_STACK macro if a thread's first libopus call didn't
 * allocate it already (every public entry point does, through
 * opus_try_alloc_pseudostack()); aborts if the allocation fails. ALLOC_STACK owns
 * the sizing so the buffer stays in step with what PUSH consumes: GLOBAL_STACK_SIZE
 * normally, GLOBAL_STACK_SIZE*2 under ENABLE_VALGRIND where PUSH double-sizes for
 * redzones. Returns the allocated scratch_ptr.
 */
char* _opus_alloc_and_register_pseudostack(size_t size);

/* As _opus_alloc_and_register_pseudostack(), but returns NULL if the allocation fails
 * instead of aborting. Used by PSEUDOSTACK_READY() in stack_alloc.h, which stores the
 * result in global_stack.
 */
char* opus_try_alloc_pseudostack(size_t size);

#endif /* THREAD_LOCAL_STACK_H */
