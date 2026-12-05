#include "ctx/ctx.h"

#if !AGENTOS_BACKEND_PTHREAD

#if AGENTOS_BACKEND_ASM
extern void aos_ctx_switch(void **from_sp, void *to_sp);
extern void aos_ctx_trampoline(void);

int aos_ctx_init(aos_ctx_t *ctx,
                 void *stack,
                 size_t stack_size,
                 void (*entry)(uintptr_t),
                 uintptr_t arg) {
    if (ctx == NULL || stack == NULL || stack_size < 64u || entry == NULL) {
        return -1;
    }
    uintptr_t top = ((uintptr_t)stack + stack_size) & ~(uintptr_t)15u;
    uint64_t *sp = (uint64_t *)top;
    /* Frame layout expected by aos_ctx_switch (pop r15..rbx, ret -> aos_ctx_trampoline): */
    *(--sp) = (uint64_t)(uintptr_t)aos_ctx_trampoline; /* ret addr */
    *(--sp) = 0;                                      /* rbx */
    *(--sp) = 0;                                      /* rbp */
    *(--sp) = (uint64_t)(uintptr_t)entry;             /* r12 */
    *(--sp) = (uint64_t)arg;                          /* r13 */
    *(--sp) = 0;                                      /* r14 */
    *(--sp) = 0;                                      /* r15 */
    ctx->sp = sp;
    return 0;
}

void aos_ctx_swap(aos_ctx_t *from, const aos_ctx_t *to) {
    aos_ctx_switch(&from->sp, to->sp);
}

#else
int aos_ctx_init(aos_ctx_t *ctx,
                 void *stack,
                 size_t stack_size,
                 void (*entry)(uintptr_t),
                 uintptr_t arg) {
    if (ctx == NULL || stack == NULL || stack_size == 0 || entry == NULL) {
        return -1;
    }
    if (getcontext(&ctx->uc) == -1) {
        return -1;
    }
    ctx->uc.uc_stack.ss_sp = stack;
    ctx->uc.uc_stack.ss_size = stack_size;
    ctx->uc.uc_link = NULL;
    makecontext(&ctx->uc, (void (*)(void))entry, 1, arg);
    return 0;
}

void aos_ctx_swap(aos_ctx_t *from, const aos_ctx_t *to) {
    swapcontext(&from->uc, &to->uc);
}
#endif

#endif
