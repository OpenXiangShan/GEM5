/* Full-system Sv39 translation streams and fence/fault regression. */
#include "gem5/asm/generic/m5ops.h"

#define PAGE_BYTES 4096
#define LOAD_OFFSET 64
#define OFFSET_STEP 128
#define PTE_TABLE 0x001
#define PTE_RW 0x0c7 /* V, R, W, A, D */
#define PTE_RX 0x04b /* V, R, X, A */
#define TEST_VA 0x40000000
#define STORE_VA (TEST_VA + 0x200000)
#define INVALID_VA (TEST_VA + 0x400000)
#define USER_VA (TEST_VA + 0x1ff000)
#define BACKING_PA 0x80200000
#define REMAP_PA 0x80800000
#define USER_PA (REMAP_PA + PAGE_BYTES)

/* CASE=0: same page, 1: disjoint, 2: hot loads, 3: remap and fault. */
#if CASE < 0 || CASE > 3 || PAGES < 1 || STRIDE_PAGES < 1 || \
    (PAGES - 1) * STRIDE_PAGES >= 512 || HOT_PAGES < 1 || \
    HOT_PAGES > PAGES || GAP < 0 || ROUNDS < 1
#error invalid split DTLB workload parameters
#endif

    .option norvc
    .option norelax
    .section .text
    .globl _start

    .macro label_pte reg, label, flags
    la \reg, \label
    srli \reg, \reg, 12
    slli \reg, \reg, 10
    ori \reg, \reg, \flags
    .endm

_start:
    la t0, fail
    csrw mtvec, t0
    csrw stvec, t0
    csrw mie, zero
    csrw mideleg, zero
    li t0, (1 << 13) | (1 << 15)
    csrw medeleg, t0
    li t0, -1
    csrw pmpaddr0, t0
    li t0, 0x0f
    csrw pmpcfg0, t0

    la t0, root_table
    label_pte t1, data_middle, PTE_TABLE
    sd t1, 8(t0) /* VPN[2]=1, data aliases */
    label_pte t1, code_middle, PTE_TABLE
    sd t1, 16(t0) /* VPN[2]=2, code identity */

    la t0, code_middle
    label_pte t1, code_leaf, PTE_TABLE
    sd t1, 0(t0)
    la t0, code_leaf
    label_pte t1, _start, PTE_RX
    sd t1, 0(t0)
    la t0, data_middle
    label_pte t1, load_leaf, PTE_TABLE
    sd t1, 0(t0)
    label_pte t1, store_leaf, PTE_TABLE
    sd t1, 8(t0)

    /* Prefault physical data without creating any S-mode data translation. */
    la a2, load_leaf
    li a3, BACKING_PA
    li a4, 1
    jal fill_leaf
    la a2, store_leaf
    li a3, BACKING_PA + 0x200000
    li a4, 1
    jal fill_leaf

    /* The S-mode remap case needs write access to load_leaf. */
    la t0, load_leaf
    li t1, 0x80000000
    sub t1, t0, t1
    srli t1, t1, 12
    slli t1, t1, 3
    la t2, code_leaf
    add t2, t2, t1
    label_pte t1, load_leaf, PTE_RW
    sd t1, 0(t2)
    li t0, REMAP_PA
    li t1, 2
    sd zero, 0(t0)
    sd t1, LOAD_OFFSET(t0)
#if CASE == 3
    la t0, load_leaf
    li t2, (511 * 8)
    add t0, t0, t2
    li t1, (USER_PA >> 2) | PTE_RW | 0x10 /* U */
    sd t1, 0(t0)
#endif

    la t0, root_table
    srli t0, t0, 12
    li t1, (8 << 60) | (1 << 44) /* Sv39, ASID 1 */
    or t0, t0, t1
    csrw satp, t0
    sfence.vma
    la t0, supervisor
    csrw mepc, t0
    li t0, 0x800 /* MPP=S */
    csrw mstatus, t0
    mret

fill_leaf:
    li a5, PAGES
    li a6, PAGE_BYTES
    li a7, PAGE_BYTES - 1
    li a1, STRIDE_PAGES * 8
    li t2, 0
1:
    srli t0, a3, 12
    slli t0, t0, 10
    ori t0, t0, PTE_RW
    sd t0, 0(a2)
    add t0, a3, t2
    sd a4, LOAD_OFFSET(t0)
    addi t2, t2, OFFSET_STEP
    and t2, t2, a7
    add a2, a2, a1
    add a3, a3, a6
    addi a5, a5, -1
    bnez a5, 1b
    ret

    .balign 4
supervisor:
#if CASE == 3
    la t0, supervisor_trap
    csrw stvec, t0
    li s0, TEST_VA
    li s1, 1
    sd s1, 0(s0)
    fence rw, rw
    ld t0, LOAD_OFFSET(s0)
    bne t0, s1, fail
    li s1, 2
    li t0, (REMAP_PA >> 2) | PTE_RW
    la t1, load_leaf
    sd t0, 0(t1)
    sfence.vma s0, zero
    sd s1, 0(s0)
    fence rw, rw
    ld t0, LOAD_OFFSET(s0)
    bne t0, s1, fail
    ld t0, 0(s0)
    bne t0, s1, fail
    li s0, INVALID_VA
    li s2, 0
faulting_load:
    ld t0, 0(s0)
resumed_load:
    li s1, 1
    bne s2, s1, fail
faulting_store:
    sd t0, 0(s0)
resumed_store:
    li s1, 2
    bne s2, s1, fail

    /* A store translation must not grant load access after SUM clears. */
    li s0, USER_VA
    li t1, (1 << 18) /* sstatus.SUM */
    csrs sstatus, t1
    sd s1, 0(s0)
    fence rw, rw
    csrc sstatus, t1
faulting_load_permission:
    ld t0, 0(s0)
    li t0, 3
    bne s2, t0, fail
    li t1, (1 << 18)
    csrs sstatus, t1
    ld t0, 0(s0)
    bne t0, s1, fail
#else
    li s0, TEST_VA
#if CASE == 0
    mv s1, s0
#else
    li s1, STORE_VA
#endif
    li s2, STRIDE_PAGES * PAGE_BYTES
    li s3, PAGES
    li s10, PAGE_BYTES - 1
#if CASE == 2
    li s4, HOT_PAGES
    /* Seed the load TLB before the store stream starts. */
    mv t0, s0
    mv t1, s4
    li t3, 0
1:
    add t4, t0, t3
    ld t2, LOAD_OFFSET(t4)
    addi t3, t3, OFFSET_STEP
    and t3, t3, s10
    add t0, t0, s2
    addi t1, t1, -1
    bnez t1, 1b
#endif
    li s6, ROUNDS
    li s7, 1
    li s8, 0
#if RESET_STATS
    li a0, 0
    li a1, 0
    .word (M5OP_RESET_STATS << 25) | 0x7b
#endif

    .globl roi_start
roi_start:
    mv t0, s0
    mv t1, s1
    mv t2, s3
    li t6, 0
    li s9, 0
#if CASE == 2
    mv t3, s4
#endif
stream:
    /* Use neighboring lines and rotate their cache-set offsets across pages. */
    add t4, t1, t6
    sd s7, 0(t4)
#if !OVERLAP
    fence rw, rw
#endif
    /* A load address dependency makes GAP effective on an OoO core. */
    add t5, t0, s9
    .rept GAP
        xori t5, t5, 8
        xori t5, t5, 8
    .endr
    ld t4, LOAD_OFFSET(t5)
    add s8, s8, t4
    add t0, t0, s2
    add t1, t1, s2
    addi t6, t6, OFFSET_STEP
    and t6, t6, s10
    addi s9, s9, OFFSET_STEP
    and s9, s9, s10
#if CASE == 2
    addi t3, t3, -1
    bnez t3, 1f
    mv t0, s0
    li s9, 0
    mv t3, s4
1:
#endif
    addi t2, t2, -1
    bnez t2, stream
    addi s6, s6, -1
    bnez s6, roi_start

    .globl roi_end
roi_end:
    li t0, PAGES * ROUNDS
    bne s8, t0, fail
#endif
    li a0, 0
    .word 0x0000006b /* XiangShan success trap */

    .balign 4
supervisor_trap:
    csrr t0, stval
    bne t0, s0, fail
    csrr t0, scause
    csrr t1, sepc
    li t2, 13
    beq t0, t2, 1f
    li t2, 15
    bne t0, t2, fail
    la t0, faulting_store
    j 2f
1:
    la t0, faulting_load
    beq t1, t0, 2f
    la t0, faulting_load_permission
2:
    bne t1, t0, fail
    addi t0, t0, 4
    csrw sepc, t0
    addi s2, s2, 1
    sret

#if CASE != 3
    /* Unused trap handler symbols for the stream images. */
faulting_store:
faulting_load:
faulting_load_permission:
#endif
    .balign 4
fail:
    j fail

    .section .data
    .balign PAGE_BYTES
root_table:
    .zero PAGE_BYTES
data_middle:
    .zero PAGE_BYTES
code_middle:
    .zero PAGE_BYTES
code_leaf:
    .zero PAGE_BYTES
load_leaf:
    .zero PAGE_BYTES
store_leaf:
    .zero PAGE_BYTES
