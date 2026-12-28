/* Constant, positive, negative and broken strides with no overlap. */
.section .text
.globl _start
_start:
    la s0, series
    li s1, 520
loop:
    ld a0, 0(s0)
    ld a1, 8(s0)
    ld a2, 16(s0)
    ld a3, 24(s0)
    rdcycle t0
    addi s0, s0, 32
    addi s1, s1, -1
    bnez s1, loop
    /* Same-PC loads overlap here. */
    la s0, series
    li s1, 520
tight:
    ld a4, 8(s0)
    addi s0, s0, 32
    addi s1, s1, -1
    bnez s1, tight
    li a0, 0
    .word 0x0000006b
.balign 64
series:
    .set n, 0
    .rept 520
    .quad 7, 2*n, 3-3*n, n+(n/260)*100
    .set n, n+1
    .endr
