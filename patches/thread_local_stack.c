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

/* Thread-local pseudostack implementation
 *
 * This module provides:
 * 1. The _Thread_local pseudostack pointers (scratch_ptr, global_stack)
 * 2. Automatic cleanup of pseudostack buffers when threads exit via pthread TLS
 */
#include "thread_local_stack.h"

#include <pthread.h>
#include <stddef.h>

#ifdef ESP_PLATFORM
#include "custom_support.h" /* For opus_alloc_scratch() */
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "sdkconfig.h"
/* Delegate to opus_alloc_scratch() in custom_support.h so the Kconfig->caps
 * mapping lives in exactly one place. In particular that mapping ORs in
 * MALLOC_CAP_8BIT on every path: without it the internal fallback can be
 * satisfied from the IRAM heap (INTERNAL|32BIT|EXEC, no 8BIT) once DRAM is
 * tight, and the first byte/halfword store into the pseudostack would then
 * raise a LoadStoreError. */
#define OPUS_ALLOC_SCRATCH(size) opus_alloc_scratch(size)
#define OPUS_FREE(ptr) heap_caps_free(ptr)
#define LOG_D(tag, fmt, ...) ESP_LOGD(tag, fmt, ##__VA_ARGS__)
#define LOG_E(tag, fmt, ...) ESP_LOGE(tag, fmt, ##__VA_ARGS__)
#else
#include <stdio.h>
#include <stdlib.h>
#ifdef MICRO_OPUS_TEST_HOOKS
/* The host test build overrides opus_alloc_scratch() in custom_support.h to inject failures */
#include "custom_support.h"
#define OPUS_ALLOC_SCRATCH(size) opus_alloc_scratch(size)
#else
#define OPUS_ALLOC_SCRATCH(size) malloc(size)
#endif
#define OPUS_FREE(ptr) free(ptr)
#define LOG_D(tag, fmt, ...)
#define LOG_E(tag, fmt, ...) fprintf(stderr, "[ERROR] " fmt "\n", ##__VA_ARGS__)
#endif

/* GLOBAL_STACK_SIZE is defined in arch.h (included via stack_alloc.h) */
#include "arch.h"
#include "custom_support.h" /* For CELT_FATAL()/celt_fatal() */

static const char* TAG = "opus_tls";

/*
 * Thread-local pseudostack pointers
 * These are the actual storage for scratch_ptr and global_stack, accessed
 * directly from the PUSH/ALLOC/SAVE_STACK/RESTORE_STACK macros for zero overhead.
 */
_Thread_local char* scratch_ptr = NULL;
_Thread_local char* global_stack = NULL;
#ifdef ENABLE_VALGRIND
/* End of the pseudostack for the valgrind redzone macros, shared like global_stack */
_Thread_local char* global_stack_top = NULL;
#endif

/* Global pthread TLS key for cleanup tracking */
static pthread_key_t opus_cleanup_key;

/* One-time initialization control */
static pthread_once_t init_once = PTHREAD_ONCE_INIT;

/* Flag to track if initialization succeeded */
static int tls_initialized = 0;

/* Destructor function - automatically called when thread exits */
static void pseudostack_destructor(void* data) {
    char* buffer = (char*)data;
    if (buffer) {
        OPUS_FREE(buffer);
        LOG_D(TAG, "Auto-freed pseudostack buffer for exiting thread");
    }
}

/* One-time initialization function */
static void init_pthread_key(void) {
    int ret = pthread_key_create(&opus_cleanup_key, pseudostack_destructor);
    if (ret == 0) {
        tls_initialized = 1;
        LOG_D(TAG, "pthread TLS key created for pseudostack cleanup");
    } else {
        LOG_E(TAG, "Failed to create pthread TLS key: %d", ret);
    }
}

void register_pseudostack_for_cleanup(char* buffer) {
    /* Ensure one-time initialization has been done */
    pthread_once(&init_once, init_pthread_key);

    if (!tls_initialized) {
        LOG_E(TAG, "pthread TLS initialization failed, cleanup not registered");
        return;
    }

    /* Register the buffer pointer with pthread TLS for automatic cleanup */
    int ret = pthread_setspecific(opus_cleanup_key, buffer);
    if (ret != 0) {
        LOG_E(TAG, "Failed to register pseudostack for cleanup: %d", ret);
    } else {
        LOG_D(TAG, "Registered pseudostack buffer %p for cleanup", (void*)buffer);
    }
}

/* Allocate pseudostack and register for cleanup, returning NULL if the allocation
 * fails. Called from PSEUDOSTACK_READY() (stack_alloc.h, pseudostack_alloc_check.patch),
 * which every public libopus entry point tests before it uses the pseudostack, turning a
 * failure into OPUS_ALLOC_FAIL for the caller to retry. The size is GLOBAL_STACK_SIZE
 * (doubled under ENABLE_VALGRIND, as in ALLOC_STACK). */
char* opus_try_alloc_pseudostack(size_t size) {
    scratch_ptr = (char*)OPUS_ALLOC_SCRATCH(size);
    if (scratch_ptr != NULL) {
        register_pseudostack_for_cleanup(scratch_ptr);
    }
    return scratch_ptr;
}

/* Allocate pseudostack and register for cleanup - called from ALLOC_STACK macro.
 * ALLOC_STACK passes the size so the buffer matches what PUSH consumes (see the
 * ENABLE_VALGRIND redzone doubling in stack_alloc.h).
 *
 * The public entry points allocate first through PSEUDOSTACK_READY(), so ALLOC_STACK
 * only gets here if one was missed; external code may also call it directly (its name
 * and signature are kept for that). */
char* _opus_alloc_and_register_pseudostack(size_t size) {
    if (opus_try_alloc_pseudostack(size) == NULL) {
        /* Out of memory allocating the per-thread pseudostack. Abort instead of
         * returning NULL: ALLOC_STACK has no way to report it, and a NULL base leaves
         * nothing to catch the overrun. Without ENABLE_HARDENING, PUSH has no bounds
         * check and Opus writes through NULL on the first allocation; with it, the check
         * degrades to size <= GLOBAL_STACK_SIZE at a NULL base (scratch_ptr +
         * GLOBAL_STACK_SIZE - stack == GLOBAL_STACK_SIZE) and lets every sub-stack-size
         * allocation through anyway. */
        CELT_FATAL("pseudostack allocation failed");
    }
    return scratch_ptr;
}
