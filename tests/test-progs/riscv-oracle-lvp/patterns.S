/* Space iterations beyond the ROB so each Rename sees the previous value. */
.section .text
.globl _start
_start:
    la s0, series
    li s1, 24
loop:
    lbu a0, 0(s0)
    lbu a1, 24(s0)
    lbu a2, 48(s0)
    lbu a3, 72(s0)
    lbu a4, 96(s0)
    .rept 640
    nop
    .endr
    addi s0, s0, 1
    addi s1, s1, -1
    bnez s1, loop
    li a0, 0
    .word 0x0000006b
.balign 64
series:
    .fill 24, 1, 7
    .byte 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24
    .rept 6
    .byte 1,2,1,3
    .endr
    .byte 1,3,7,9,13,15,19,21,25,27,31,33,37,39,43,45,49,51,55,57,61,63,67,69
    .byte 1,2,3,4,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20
