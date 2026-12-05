#ifndef AGENTOS_CTX_H
#define AGENTOS_CTX_H

#include <stddef.h>
#include <stdint.h>

#if !defined(AGENTOS_BACKEND_PTHREAD)
#define AGENTOS_BACKEND_PTHREAD 0
#endif

#if !AGENTOS_BACKEND_PTHREAD
#if !defined(AGENTOS_BACKEND_UCONTEXT)
#if defined(__x86_64__) && defined(__ELF__) && !defined(__ILP32__)
#define AGENTOS_BACKEND_ASM 1
#define AGENTOS_BACKEND_UCONTEXT 0
#else
#define AGENTOS_BACKEND_ASM 0
#define AGENTOS_BACKEND_UCONTEXT 1
#endif
#else
#define AGENTOS_BACKEND_ASM 0
#endif

#if AGENTOS_BACKEND_ASM
typedef struct {
    void *sp;
} aos_ctx_t;

int aos_ctx_init(aos_ctx_t *ctx,
                 void *stack,
                 size_t stack_size,
                 void (*entry)(uintptr_t),
                 uintptr_t arg);
void aos_ctx_swap(aos_ctx_t *from, const aos_ctx_t *to);
#else
#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif
#include <ucontext.h>

typedef struct {
    ucontext_t uc;
} aos_ctx_t;

int aos_ctx_init(aos_ctx_t *ctx,
                 void *stack,
                 size_t stack_size,
                 void (*entry)(uintptr_t),
                 uintptr_t arg);
void aos_ctx_swap(aos_ctx_t *from, const aos_ctx_t *to);
#endif
#endif

#endif
