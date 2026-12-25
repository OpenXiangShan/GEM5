/* The external counter serializes Oracle Rename until older loads commit. */
.section .text
.globl _start
_start:
    la s0, series
    li s1, 520
loop:
    lbu a0, 0(s0)
    lbu a1, 520(s0)
    lbu a2, 1040(s0)
    rdcycle t0
    addi s0, s0, 1
    addi s1, s1, -1
    bnez s1, loop
    li a0, 0
    .word 0x0000006b
.balign 64
series:
    .fill 520, 1, 0
    .fill 32, 1, 7
    .fill 488, 1, 9
    .rept 8
    .fill 32, 1, 1
    .fill 32, 1, 2
    .endr
    .fill 8, 1, 1
