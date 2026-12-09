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

#include "probe_shim.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#define PROBE_GSS ((size_t)CONFIG_OPUS_PSEUDOSTACK_SIZE)
#else
/* The host build passes the same value to the library (see CMakeLists.txt). */
#ifndef PROBE_GLOBAL_STACK_SIZE
#error "PROBE_GLOBAL_STACK_SIZE must match the library's GLOBAL_STACK_SIZE"
#endif
#define PROBE_GSS ((size_t)PROBE_GLOBAL_STACK_SIZE)
#endif

/* Defined in patches/thread_local_stack.c */
extern _Thread_local char* scratch_ptr;
extern _Thread_local char* global_stack;

/* 0xA5 is also FreeRTOS's stack fill byte; any byte works since the exact re-run catches a miss. */
#define PROBE_PAINT 0xA5

static _Thread_local jmp_buf* tl_jmp = NULL;
static _Thread_local char* tl_base = NULL;
static _Thread_local const char* tl_msg = "";
static _Thread_local probe_call_status_t tl_status = PROBE_CALL_OK;

size_t probe_global_stack_size(void) {
    return PROBE_GSS;
}

void probe_stack_install(const probe_stack_t* stack) {
    tl_base = stack->base;
    global_stack = stack->base;
    /* PUSH checks size <= scratch_ptr + GLOBAL_STACK_SIZE - stack, i.e. the end of the
     * allocation against base + limit. scratch_ptr is not dereferenced anywhere else. */
    scratch_ptr = stack->base + stack->limit - PROBE_GSS;
}

void probe_stack_paint(char* base, size_t size) {
    memset(base, PROBE_PAINT, size);
}

size_t probe_stack_painted_hwm(const char* base, size_t size) {
    size_t i = size;
    /* Word-at-a-time down to an aligned boundary would be faster; this runs once per case. */
    while (i > 0 && (unsigned char)base[i - 1] == PROBE_PAINT) {
        --i;
    }
    return i;
}

/* Replaces libopus's celt_fatal (OVERRIDE_celt_fatal); only libopus calls it. */
/* cppcheck-suppress unusedFunction */
void celt_fatal(const char* str, const char* file, int line) {
    if (tl_jmp != NULL) {
        tl_msg = str;
        tl_status =
            (strcmp(str, "pseudostack overflow") == 0) ? PROBE_CALL_OVERFLOW : PROBE_CALL_FATAL;
        longjmp(*tl_jmp, 1);
    }
    fprintf(stderr, "Fatal (internal) error in %s, line %d: %s\n", file, line, str);
    abort();
}

probe_call_status_t probe_guarded_call(int (*fn)(void* ctx), void* ctx, int* ret) {
    jmp_buf env;
    jmp_buf* volatile prev = tl_jmp;
    tl_status = PROBE_CALL_OK;
    if (setjmp(env) == 0) {
        tl_jmp = &env;
        int r = fn(ctx);
        tl_jmp = prev;
        if (ret != NULL) {
            *ret = r;
        }
        return PROBE_CALL_OK;
    }
    tl_jmp = prev;
    /* The aborted call never reached RESTORE_STACK */
    global_stack = tl_base;
    return tl_status;
}

const char* probe_last_fatal(void) {
    return tl_msg;
}
