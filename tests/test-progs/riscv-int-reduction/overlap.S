/* Assemble with -march=rv64gcv and link at 0x80000000. VLEN is 128. */
.option norvc
.section .text
.global _start

.macro check reg, expected
    vmv.x.s t0, \reg
    li t1, \expected
    bne t0, t1, fail
.endm

_start:
    la t0, fail
    csrw mtvec, t0
    li t0, 0x600
    csrs mstatus, t0
    li t0, 1
    vsetivli zero, 1, e32, m1, ta, ma
    vmv.s.x v21, t0

    /* marian uses v5 as both vd and the second register of v4..v7. */
    vsetivli zero, 16, e32, m4, ta, ma
    vid.v v4
    vredsum.vs v5, v4, v21
    check v5, 121

    /* Preserve the mask through the last chunk when vd is v0. */
    vid.v v4
    li t0, 0x8010
    vmv.s.x v0, t0
    vredsum.vs v0, v4, v21, v0.t
    check v0, 20

    /* VL ends in v5. The remaining chunks must carry the result and
     * the original tail of v5 through unchanged, even when VL is zero. */
    vsetivli zero, 6, e32, m4, tu, mu
    vredsum.vs v5, v4, v21
    check v5, 16
    vsetivli zero, 0, e32, m4, ta, ma
    vredsum.vs v5, v4, v21
    vsetivli zero, 4, e32, m1, tu, mu
    la t0, expected
    vle32.v v12, (t0)
    vmsne.vv v0, v5, v12
    vfirst.m t0, v0
    bgez t0, fail

    /* The high half of the source group is also a legal widening vd. */
    vsetivli zero, 16, e16, m2, ta, ma
    vmv.v.i v8, -1
    vwredsum.vs v9, v8, v21
    vsetivli zero, 1, e32, m1, ta, ma
    check v9, -15
    vsetivli zero, 16, e16, m2, ta, ma
    vmv.v.i v8, -1
    vwredsumu.vs v9, v8, v21
    vsetivli zero, 1, e32, m1, ta, ma
    check v9, 1048561

    li a0, 0
    .word 0x0000006b
fail:
    j fail
.balign 16
expected:
    .word 16, 5, 6, 7
