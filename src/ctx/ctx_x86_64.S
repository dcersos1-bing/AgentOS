#if defined(__x86_64__) && defined(__ELF__) && !defined(__ILP32__)
    .text
    .globl aos_ctx_switch
    .type aos_ctx_switch, @function
aos_ctx_switch:
    pushq %rbx
    pushq %rbp
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    movq %rsp, (%rdi)
    movq %rsi, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbp
    popq %rbx
    retq
    .size aos_ctx_switch, .-aos_ctx_switch

    .globl aos_ctx_trampoline
    .type aos_ctx_trampoline, @function
aos_ctx_trampoline:
    movq %r13, %rdi
    andq $-16, %rsp
    callq *%r12
    ud2
    .size aos_ctx_trampoline, .-aos_ctx_trampoline
#endif

#if defined(__linux__) && defined(__ELF__)
    .section .note.GNU-stack,"",@progbits
#endif
