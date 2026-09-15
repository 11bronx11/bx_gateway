/*
 * Copyright Edward Nevill and Oliver Kowalke 2015.
 * Distributed under the Boost Software License, Version 1.0.
 * See LICENSE_1_0.txt or http://www.boost.org/LICENSE_1_0.txt.
 */

.text
.align 2
.global jump_fcontext
.hidden jump_fcontext
.type jump_fcontext, %function
jump_fcontext:
    sub  sp, sp, #0xb0
    stp  d8, d9, [sp, #0x00]
    stp  d10, d11, [sp, #0x10]
    stp  d12, d13, [sp, #0x20]
    stp  d14, d15, [sp, #0x30]
    stp  x19, x20, [sp, #0x40]
    stp  x21, x22, [sp, #0x50]
    stp  x23, x24, [sp, #0x60]
    stp  x25, x26, [sp, #0x70]
    stp  x27, x28, [sp, #0x80]
    stp  x29, x30, [sp, #0x90]
    str  x30, [sp, #0xa0]
    mov  x4, sp
    mov  sp, x0
    ldp  d8, d9, [sp, #0x00]
    ldp  d10, d11, [sp, #0x10]
    ldp  d12, d13, [sp, #0x20]
    ldp  d14, d15, [sp, #0x30]
    ldp  x19, x20, [sp, #0x40]
    ldp  x21, x22, [sp, #0x50]
    ldp  x23, x24, [sp, #0x60]
    ldp  x25, x26, [sp, #0x70]
    ldp  x27, x28, [sp, #0x80]
    ldp  x29, x30, [sp, #0x90]
    mov  x0, x4
    ldr  x4, [sp, #0xa0]
    add  sp, sp, #0xb0
    ret  x4
.size jump_fcontext, .-jump_fcontext

.align 2
.global make_fcontext
.hidden make_fcontext
.type make_fcontext, %function
make_fcontext:
    and  x0, x0, ~0xF
    sub  x0, x0, #0xb0
    str  x2, [x0, #0xa0]
    adr  x1, finish
    str  x1, [x0, #0x98]
    ret  x30
finish:
    mov  x0, #0
    bl   _exit
.size make_fcontext, .-make_fcontext

.section .note.GNU-stack,"",%progbits
