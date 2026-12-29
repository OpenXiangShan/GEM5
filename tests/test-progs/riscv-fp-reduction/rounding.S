/* Assemble with -march=rv64gcv and link at 0x80000000. */
.option norvc
.section .text
.global _start

/* Add 3/4 ulp to 1.0. Derive VL from the exact conversion of 1.0 so
 * the reduction depends on the scalar operation and only it sets NX. */
.macro check op, mode, scalar_rm, increment, sew=e64, dest=e64
    csrwi frm, \mode
    fsflags zero
    fcvt.w.d t0, fa0, \scalar_rm
    .ifc \sew,e64
    addi t0, t0, 3
    vsetvli zero, t0, e64, m2, ta, ma
    .else
    vsetvli zero, t0, e32, m1, ta, ma
    .endif
    \op v8, v2, v1
    frflags t1
    li t2, 1
    bne t1, t2, fail
    vsetivli zero, 1, \dest, m1, ta, ma
    vmv.x.s t1, v8
    addi t2, s0, \increment
    bne t1, t2, fail
    csrr t1, frm
    li t2, \mode
    bne t1, t2, fail
.endm

_start:
    la t0, fail
    csrw mtvec, t0
    li t0, 0x6600
    csrs mstatus, t0
    li s0, 0x3ff0000000000000
    fmv.d.x fa0, s0
    vsetivli zero, 1, e64, m1, ta, ma
    vmv.s.x v1, s0

    /* Only the second source register contributes an inexact add. */
    la t0, doubles
    vsetivli zero, 4, e64, m2, ta, ma
    vle64.v v2, (t0)
    check vfredosum.vs, 0, rtz, 1
    check vfredosum.vs, 1, rup, 0
    check vfredosum.vs, 2, rup, 0
    check vfredosum.vs, 3, rtz, 1
    check vfredosum.vs, 4, rtz, 1

    /* A single-precision addend with a double-precision accumulator. */
    vsetivli zero, 1, e32, m1, ta, ma
    li t0, 0x25400000
    vmv.s.x v2, t0
    check vfwredosum.vs, 0, rtz, 1, e32

    vsetivli zero, 1, e32, m1, ta, ma
    li s0, 0x3f800000
    vmv.s.x v1, s0
    li t0, 0x33c00000
    vmv.s.x v2, t0
    check vfredosum.vs, 0, rtz, 1, e32, e32

    li a0, 0
    .word 0x0000006b
fail:
    j fail

.balign 16
doubles:
    .dword 0, 0, 0x3ca8000000000000, 0
