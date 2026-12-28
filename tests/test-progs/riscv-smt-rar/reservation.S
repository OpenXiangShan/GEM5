/* Both harts share L1D. Hart 0 consumes its reservation, then hart 1
 * executes LR on the same line. Hart 0's second SC must fail even while
 * hart 1 has a live reservation. A failed SC to a different line must
 * also consume the issuing hart's reservation. Link with link.ld.
 */
.section .text.init
.globl _start
_start:
    la s0, value
    la s1, phase
    csrr t0, mhartid
    bnez t0, peer
    li s2, 1
1:  lr.d t1, (s0)
    sc.d t2, s2, (s0)
    bnez t2, 1b
    fence rw,rw
    sd s2, (s1)
    li s3, 2
2:  ld t0, (s1)
    bne t0, s3, 2b
    fence rw,rw
    sc.d t2, s3, (s0)
    beqz t2, fail_peer
    ld t1, (s0)
    bne t1, s2, fail_peer
    lr.d t1, (s0)
    la t3, other
    sc.d t2, s3, (t3)
    beqz t2, fail_consumed
    sc.d t2, s3, (s0)
    beqz t2, fail_consumed
    la a0, ok
    j print
peer:
    li s2, 1
3:  ld t0, (s1)
    bne t0, s2, 3b
    fence rw,rw
    lr.d t1, (s0)
    fence rw,rw
    li s3, 2
    sd s3, (s1)
4:  j 4b
fail_peer:
    la a0, bad_peer
    j print
fail_consumed:
    la a0, bad_consumed
print:
    li t4, 0x40600004
5:  lbu t1, (a0)
    beqz t1, 6f
    sb t1, (t4)
    addi a0, a0, 1
    j 5b
6:  fence rw,rw
    li a0, 0
    .word 0x0000006b
    j 4b

.section .rodata
ok: .asciz "SMT_RESERVATION_PASS\n"
bad_peer: .asciz "SMT_RESERVATION_FAIL peer\n"
bad_consumed: .asciz "SMT_RESERVATION_FAIL consumed\n"
.section .data
.balign 64
value: .dword 0
.balign 64
phase: .dword 0
.balign 64
other: .dword 0
