/*
 * Copyright Oliver Kowalke 2009.
 * Distributed under the Boost Software License, Version 1.0.
 * See LICENSE_1_0.txt or http://www.boost.org/LICENSE_1_0.txt.
 */

.text
.globl jump_fcontext
.hidden jump_fcontext
.type jump_fcontext,@function
.align 16
jump_fcontext:
    leaq  -0x40(%rsp), %rsp
    stmxcsr  (%rsp)
    fnstcw   0x4(%rsp)
    movq  %r12, 0x10(%rsp)
    movq  %r13, 0x18(%rsp)
    movq  %r14, 0x20(%rsp)
    movq  %r15, 0x28(%rsp)
    movq  %rbx, 0x30(%rsp)
    movq  %rbp, 0x38(%rsp)
    movq  %rsp, %rax
    movq  %rdi, %rsp
    movq  0x40(%rsp), %r8
    ldmxcsr  (%rsp)
    fldcw    0x4(%rsp)
    movq  0x10(%rsp), %r12
    movq  0x18(%rsp), %r13
    movq  0x20(%rsp), %r14
    movq  0x28(%rsp), %r15
    movq  0x30(%rsp), %rbx
    movq  0x38(%rsp), %rbp
    leaq  0x48(%rsp), %rsp
    movq  %rsi, %rdx
    movq  %rax, %rdi
    jmp   *%r8
.size jump_fcontext,.-jump_fcontext

.globl make_fcontext
.hidden make_fcontext
.type make_fcontext,@function
.align 16
make_fcontext:
    movq  %rdi, %rax
    andq  $-16, %rax
    leaq  -0x48(%rax), %rax
    movq  %rdx, 0x30(%rax)
    stmxcsr  (%rax)
    fnstcw   0x4(%rax)
    leaq  trampoline(%rip), %rcx
    movq  %rcx, 0x40(%rax)
    leaq  finish(%rip), %rcx
    movq  %rcx, 0x38(%rax)
    ret
trampoline:
    pushq %rbp
    jmp   *%rbx
finish:
    xorl  %edi, %edi
    call  _exit@PLT
    hlt
.size make_fcontext,.-make_fcontext

.section .note.GNU-stack,"",%progbits
