.section .text
.globl _start
_start:
    la s0, data
    li s1, 31
    li s2, 0
1:  lr.d.aq t0, (s0)
    addi t0, t0, 1
    sc.d.rl t1, t0, (s0)
    bnez t1, 1b
    ld t2, 0(s0)
    bne t2, t0, fail
    amoadd.d.aqrl t3, s1, (s0)
    ld t4, 0(s0)
    add t3, t3, s1
    bne t3, t4, fail
    addi s2, s2, 1
    bne s1, s2, 1b
    li a0, 0
    .word 0x0000006b
fail:
    j fail
.balign 64
data:
    .dword 0
