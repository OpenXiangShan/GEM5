/* Serialized pairs and a repeating sequence with overlapping instances. */
.section .text
.globl _start
_start:
    la s0, series
    li s1, 520
loop:
    ld a0, 0(s0)
    ld a1, 8(s0)
    ld a2, 16(s0)
    rdcycle t0
    addi s0, s0, 24
    addi s1, s1, -1
    bnez s1, loop
    la s0, series
    li s1, 520
tight:
    ld a3, 8(s0)
    addi s0, s0, 24
    addi s1, s1, -1
    bnez s1, tight
    li a0, 0
    .word 0x0000006b
.balign 64
series:
    .set n, 0
    .rept 520
    .quad 7, n%3, n%3+(n/519)*100
    .set n, n+1
    .endr
