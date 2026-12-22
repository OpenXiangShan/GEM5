/*
 * VU SSPUSH with a G-stage read of a VS leaf PTE. Assemble with WARM
 * to hit the G leaf in L2, HS to delegate the fault, or ACCESSED to
 * allow the implicit read on a read-only page. Only success exits.
 */
.option norvc
.option norelax
.section .text
.global _start

.macro pointer parent, offset, child
    la t0, \parent
    la t1, \child
    srli t1, t1, 2
    ori t1, t1, 1
    sd t1, \offset(t0)
.endm

.macro check reg, expected
    li t6, \expected
    bne \reg, t6, fail
.endm

_start:
    la t0, fail
    csrw mtvec, t0
    csrw medeleg, zero
    csrw hedeleg, zero
    li t0, -1
    csrw pmpaddr0, t0
    li t0, 0x1f
    csrw pmpcfg0, t0
    li t0, 8
    csrw menvcfg, t0
    csrw henvcfg, t0
    csrw senvcfg, t0

    pointer g_root, 16, g_middle
    pointer g_middle, 0, g_leaf
    pointer vs_root, 16, vs_middle
    pointer vs_middle, 0, vs_leaf

    /* Identity-map the code and page tables through G-stage. */
    la t0, g_leaf
    li t1, 0x200000df
    li t2, 16
1:  sd t1, 0(t0)
    addi t1, t1, 1024
    addi t0, t0, 8
    addi t2, t2, -1
    bnez t2, 1b

    /* Both virtual stack pages use GPA 0x80102000. Its adjacent
     * G leaf covers the second VS page table at GPA 0x80103000. */
    la t0, vs_leaf
    li t1, 0x200000db
    sd t1, 0(t0)
    li t1, 0x200408d5
    addi t0, t0, 2040
    sd t1, 8(t0)
    li t0, 0x80103800
    sd t1, 0(t0)
    la t0, vs_middle
    li t1, 0x20040c01
    sd t1, 8(t0)
    la t0, g_leaf
    addi t0, t0, 2040
    li t1, 0x200400d7
    sd t1, 24(t0)
    li t1, 0x20040c13
.ifdef ACCESSED
    ori t1, t1, 0x40
.endif
    sd t1, 32(t0)

    li s0, 0x80100080
    sd zero, 0(s0)
    li t0, (8 << 60)
    la t1, g_root
    srli t1, t1, 12
    or t1, t1, t0
    csrw hgatp, t1
    la t1, vs_root
    srli t1, t1, 12
    or t1, t1, t0
    csrw vsatp, t1
    hfence.gvma
    hfence.vvma

.ifdef HS
    la t0, hs_handler
    csrw stvec, t0
    li t0, (1 << 23)
    csrw medeleg, t0
.endif
    la t0, m_handler
    csrw mtvec, t0
    la t0, body
    csrw mepc, t0
    li t0, (1 << 39)
    csrw mstatus, t0
    mret

body:
.ifdef WARM
    addi t0, s0, 16
    csrw 0x011, t0
    li ra, 0x456
    .word 0xce104073  /* sspush x1 */
.endif
    li t0, 0x80300088
    csrw 0x011, t0
    li ra, 0x123
push:
    .word 0xce104073
done:
    ecall
fail:
    j fail

hs_handler:
    csrr a1, scause
    csrr a2, sepc
    csrr a3, stval
    csrr a4, htval
    csrr a5, htinst
    ecall
    j fail

m_handler:
    la t0, fail
    csrw mtvec, t0
    csrr t0, mcause
    csrr t1, mepc
    csrr t2, 0x011
    ld t3, 0(s0)
.ifdef ACCESSED
    check t0, 8
    la t6, done
    bne t1, t6, fail
    check t2, 0x80300080
    check t3, 0x123
.else
.ifdef HS
    check t0, 9
.else
    mv a1, t0
    mv a2, t1
    csrr a3, mtval
    csrr a4, mtval2
    csrr a5, mtinst
.endif
    check a1, 23
    la t6, push
    bne a2, t6, fail
    check a3, 0x80300080
    check a4, (0x80103800 >> 2)
    check a5, 0x3000
    check t2, 0x80300088
    check t3, 0
.endif
    li a0, 0
    .word 0x0005006b

.balign 16384
g_root:    .zero 16384
g_middle:  .zero 4096
g_leaf:    .zero 4096
vs_root:   .zero 4096
vs_middle: .zero 4096
vs_leaf:   .zero 4096
