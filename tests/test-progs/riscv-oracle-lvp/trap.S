.section .text
.globl _start
_start:
    la s0, data
    la t0, trap
    csrw mtvec, t0
    csrw medeleg, zero
    li t0, 42
    sd t0, 0(s0)
    ecall
    ld t0, 0(s0)
    li t1, 43
    bne t0, t1, fail
    li a0, 0
    .word 0x0000006b
fail:
    j fail
.balign 4
trap:
    ld t2, 0(s0)
    addi t2, t2, 1
    sd t2, 0(s0)
    csrr t0, mepc
    addi t0, t0, 4
    csrw mepc, t0
    mret
.balign 64
data:
    .dword 0
