/*
 * Sv39 fault-only-first loads with VLEN=128. With idealkmhv3.py, use
 * -P 'system.cpu[0].dcache.mshr_alloc_per_cycle=1' to force a cache
 * retry after the second fragment of the last micro-op faults.
 */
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

    # Map the harness and a pair of adjacent data pages, then leave a hole.
    la t0, root
    li t1, (0x80000000 >> 2) | 0xcf
    sd t1, 16(t0)
    la t1, middle
    srli t1, t1, 2
    ori t1, t1, 1
    sd t1, 8(t0)
    la t1, leaf
    srli t1, t1, 2
    ori t1, t1, 1
    la t2, middle
    sd t1, 0(t2)
    la t1, data
    srli t1, t1, 2
    ori t1, t1, 0xc3
    la t2, leaf
    sd t1, 0(t2)
    sd t1, 8(t2)
    # Leave page 2 unmapped. Pages 3 and 4 test a cached permission fault.
    sd t1, 24(t2)
    ori t1, t1, 0x10            # PTE.U
    sd t1, 32(t2)
    srli t0, t0, 12
    li t1, 8 << 60
    or t0, t0, t1
    csrw satp, t0
    sfence.vma
    la t0, supervisor
    csrw mepc, t0
    li t0, (1 << 11) | (3 << 9)
    csrw mstatus, t0
    mret
supervisor:
    li s0, 0x40002000
    li s1, 0
    li s2, 4
loop:
    # Alternate a faulting second page (62 elements) and a mapped one
    # (64 elements) at the same PC. The first load uses cold cache lines.
    andi t0, s1, 1
    slli t1, t0, 12
    sub a0, s0, t1
    addi a0, a0, -124
    slli t0, t0, 1
    addi s3, t0, 62
    vsetvli t2, zero, e16, m8, ta, ma
    vle16ff.v v8, (a0)
    csrr t0, vl
    bne t0, s3, fail
    # Check the last valid halfword in the split micro-op.
    li t3, 0x80010000
    vse16.v v8, (t3)
    lhu t4, 122(t3)
    li t5, 0x1234
    bne t4, t5, fail
    addi s1, s1, 1
    blt s1, s2, loop

    # A later micro-op with no valid fragment contributes zero elements.
    addi a0, s0, -112
    vsetvli t2, zero, e16, m8, ta, ma
    vle16ff.v v8, (a0)
    csrr t0, vl
    li t1, 56
    bne t0, t1, fail

    # Allow S-mode to read the user page and seed the second micro-op's
    # count with four elements. The first eight are on the supervisor page.
    li s2, 0x40004000
    addi a0, s2, -16
    li s1, 1 << 18             # sstatus.SUM
    csrs sstatus, s1
    vsetivli zero, 12, e16, m2, tu, mu
    vle16ff.v v8, (a0)
    csrr t0, vl
    li t1, 12
    bne t0, t1, fail

    # Keep the translation cached but revoke access. The second micro-op
    # must now contribute zero rather than reusing its previous count.
    csrc sstatus, s1
    vsetvli t2, zero, e16, m2, tu, mu
    vle16ff.v v8, (a0)
    csrr t0, vl
    li t1, 8
    bne t0, t1, fail

    # Seed all eight counts, then leave only six readable elements.
    # A later micro-op starts 52 bytes into the user page and straddles
    # a cache line, so even its first fragment faults on the TLB hit.
    csrs sstatus, s1
    addi a0, s2, -124
    vsetvli t2, zero, e16, m8, tu, mu
    vle16ff.v v8, (a0)
    csrr t0, vl
    bne t0, t2, fail
    csrc sstatus, s1
    addi a0, s2, -12
    vsetvli t2, zero, e16, m8, tu, mu
    vle16ff.v v8, (a0)
    csrr t0, vl
    li t1, 6
    bne t0, t1, fail

    # A masked-off load skips memory but preserves the active length.
    vsetvli t2, zero, e16, m8, ta, ma
    vmclr.m v0
    vle16ff.v v8, (s0), v0.t
    csrr t0, vl
    bne t0, t2, fail

    # A fault on element zero must trap.
    vsetvli t2, zero, e16, m8, ta, ma
first:
    vle16ff.v v8, (s0)
fail:
    j fail
trap:
    csrr t0, mepc
    la t1, first
    bne t0, t1, fail
    csrr t0, mcause
    li t1, 13
    bne t0, t1, fail
    li a0, 0
    .word 0x0000006b
.balign 4096
root: .zero 4096
middle: .zero 4096
leaf: .zero 4096
data: .fill 2048, 2, 0x1234
