.text
.align 2
.global test_fcontext_callee_saved
.type test_fcontext_callee_saved, %function

test_fcontext_callee_saved:
    sub  sp, sp, #0x100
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
    str  x0, [sp, #0xe0]
    str  x1, [sp, #0xe8]

    mov  x19, #0x1919
    mov  x20, #0x2020
    mov  x21, #0x2121
    mov  x22, #0x2222
    mov  x23, #0x2323
    mov  x24, #0x2424
    mov  x25, #0x2525
    mov  x26, #0x2626
    mov  x27, #0x2727
    mov  x28, #0x2828
    mov  x29, #0x2929

    mov  x16, #0xd808
    fmov d8, x16
    mov  x16, #0xd909
    fmov d9, x16
    mov  x16, #0xda0a
    fmov d10, x16
    mov  x16, #0xdb0b
    fmov d11, x16
    mov  x16, #0xdc0c
    fmov d12, x16
    mov  x16, #0xdd0d
    fmov d13, x16
    mov  x16, #0xde0e
    fmov d14, x16
    mov  x16, #0xdf0f
    fmov d15, x16

    ldr  x0, [sp, #0xe0]
    mov  x1, #0
    bl   jump_fcontext

    ldr  x16, [sp, #0xe8]
    str  x19, [x16, #0]
    str  x20, [x16, #8]
    str  x21, [x16, #16]
    str  x22, [x16, #24]
    str  x23, [x16, #32]
    str  x24, [x16, #40]
    str  x25, [x16, #48]
    str  x26, [x16, #56]
    str  x27, [x16, #64]
    str  x28, [x16, #72]
    str  x29, [x16, #80]
    str  d8,  [x16, #88]
    str  d9,  [x16, #96]
    str  d10, [x16, #104]
    str  d11, [x16, #112]
    str  d12, [x16, #120]
    str  d13, [x16, #128]
    str  d14, [x16, #136]
    str  d15, [x16, #144]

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
    add  sp, sp, #0x100
    ret
.size test_fcontext_callee_saved, .-test_fcontext_callee_saved

.section .note.GNU-stack,"",%progbits
