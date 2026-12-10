/* Bare-metal L2 prefetch smoke. Each cache line contains its successor's
 * address. A bad value parks until the harness instruction limit.
 * Link at 0x80000000 with the adjacent riscv-smt-rar/link.ld.
 */
.section .text.init
.globl _start
_start:
    la s0, lines
    li s1, 4
pass:
    mv t0, s0
    li t1, 16384
line:
    ld t2, 0(t0)
    addi t0, t0, 64
    bne t0, t2, bad_data
    addi t1, t1, -1
    bnez t1, line
    addi s1, s1, -1
    bnez s1, pass
    li a0, 0
    .word 0x0000006b
bad_data:
    j bad_data

.section .data
.balign 64
lines:
.rept 16384
    .dword . + 64
    .zero 56
.endr
