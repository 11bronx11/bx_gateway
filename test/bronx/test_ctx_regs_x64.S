.text
.globl test_fcontext_callee_saved
.type test_fcontext_callee_saved,@function
.align 16

test_fcontext_callee_saved:
    subq $0x108, %rsp
    movq %r12, 0x00(%rsp)
    movq %r13, 0x08(%rsp)
    movq %r14, 0x10(%rsp)
    movq %r15, 0x18(%rsp)
    movq %rbx, 0x20(%rsp)
    movq %rbp, 0x28(%rsp)
    stmxcsr 0x30(%rsp)
    fnstcw  0x34(%rsp)
    movq %rdi, 0xe0(%rsp)
    movq %rsi, 0xe8(%rsp)

    movq $0x2121, %r12
    movq $0x2222, %r13
    movq $0x2323, %r14
    movq $0x2424, %r15
    movq $0x1919, %rbx
    movq $0x2020, %rbp
    movl $0x5f80, 0x38(%rsp)
    ldmxcsr 0x38(%rsp)
    movw $0x0f7f, 0x3c(%rsp)
    fldcw 0x3c(%rsp)

    movq 0xe0(%rsp), %rdi
    xorl %esi, %esi
    call jump_fcontext

    movq 0xe8(%rsp), %rsi
    movq %rbx, 0(%rsi)
    movq %rbp, 8(%rsi)
    movq %r12, 16(%rsi)
    movq %r13, 24(%rsi)
    movq %r14, 32(%rsi)
    movq %r15, 40(%rsi)
    movq $0, 48(%rsi)
    movq $0, 56(%rsi)
    movq $0, 64(%rsi)
    movq $0, 72(%rsi)
    movq $0, 80(%rsi)
    movq $0, 88(%rsi)
    stmxcsr 88(%rsi)
    movq $0, 96(%rsi)
    fnstcw 96(%rsi)
    movq $0, 104(%rsi)
    movq $0, 112(%rsi)
    movq $0, 120(%rsi)
    movq $0, 128(%rsi)
    movq $0, 136(%rsi)
    movq $0, 144(%rsi)

    movq 0x00(%rsp), %r12
    movq 0x08(%rsp), %r13
    movq 0x10(%rsp), %r14
    movq 0x18(%rsp), %r15
    movq 0x20(%rsp), %rbx
    movq 0x28(%rsp), %rbp
    ldmxcsr 0x30(%rsp)
    fldcw 0x34(%rsp)
    addq $0x108, %rsp
    ret
.size test_fcontext_callee_saved,.-test_fcontext_callee_saved

.section .note.GNU-stack,"",%progbits
