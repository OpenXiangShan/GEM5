/* Assemble with -march=rv64gcv and link at 0x80000000. */
.option norvc
.option norelax
.section .text
.global _start
_start:
    la t0, trap
    csrw mtvec, t0
    csrw medeleg, zero
    li t0, -1
    csrw pmpaddr0, t0
    li t0, 0x1f
    csrw pmpcfg0, t0

    /* Identity-map the harness in Sv39 and leave address 0x634 unmapped. */
    la t0, root
    li t1, (0x80000000 >> 2) | 0xcf
    sd t1, 16(t0)
    srli t0, t0, 12
    li t1, 8 << 60
    or t0, t0, t1
    csrw satp, t0
    sfence.vma
    /* Translate data accesses as S-mode while fetching in M-mode. */
    li t0, (1 << 17) | (1 << 11) | (3 << 9)
    csrw mstatus, t0

    vsetivli zero, 4, e32, m1, tu, mu
    vmv.v.i v16, 7
    li t0, -8
    vmv.s.x v0, t0
    li t3, 0x634
    /* As in gobmk, bit 3 is set but only elements 0..2 are in VL. */
    vsetivli zero, 3, e8, mf2, ta, ma
    vle32.v v16, (t3), v0.t

    /* Repeat with the tail in the second register, then with VL zero. */
    vsetivli zero, 4, e32, m1, tu, mu
    li t0, -32
    vmv.s.x v0, t0
    vsetivli zero, 5, e32, m2, tu, mu
    vle32.v v16, (t3), v0.t
    vsetivli zero, 0, e32, m2, ta, ma
    vle32.v v16, (t3), v0.t

    /* The last in-range bit must still enable a load. */
    vsetivli zero, 4, e32, m1, tu, mu
    vmv.v.i v16, 7
    li t0, 4
    vmv.s.x v0, t0
    la t0, words
    vsetivli zero, 3, e32, m1, tu, mu
    vle32.v v16, (t0), v0.t
    vsetivli zero, 4, e32, m1, tu, mu
    la t0, expected
    vle32.v v8, (t0)
    vmsne.vv v4, v16, v8
    vfirst.m t0, v4
    bgez t0, fail

    /* An active element at the same unmapped address must fault. */
    li t0, 1
    vmv.s.x v0, t0
    vsetivli zero, 3, e8, mf2, ta, ma
active:
    vle32.v v16, (t3), v0.t
fail:
    j fail
trap:
    csrr t0, mcause
    li t1, 13
    bne t0, t1, fail
    csrr t0, mepc
    la t1, active
    bne t0, t1, fail
    csrr t0, mtval
    bne t0, t3, fail
    li a0, 0
    .word 0x0000006b

.section .data
.balign 16
words:
    .word 1, 2, 3, 4
expected:
    .word 7, 7, 3, 7
.balign 4096
root:
    .zero 4096
