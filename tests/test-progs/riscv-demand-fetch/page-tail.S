/*
 * Sv39 demand-fetch regression for the XiangShan gem5 full-system CPU.
 * Build with -march=rv64gc -mabi=lp64 and link at 0x80000000.
 */

.option norvc
.option norelax
.section .text
.global _start

.macro table_entry table, index, page, flags
    la t0, \table
    li t2, 8 * \index
    add t0, t0, t2
    la t1, \page
    srli t1, t1, 2
    ori t1, t1, \flags
    sd t1, 0(t0)
.endm

_start:
    la t0, trap
    csrw mtvec, t0
    csrw medeleg, zero
    csrw mideleg, zero
    li t0, -1
    csrw pmpaddr0, t0
    li t0, 0x1f
    csrw pmpcfg0, t0

    # 1 GiB identity map for the harness.
    la t0, root
    li t1, (0x80000000 >> 2) | 0xcf
    sd t1, 16(t0)
    table_entry root, 1, middle, 1
    table_entry middle, 0, leaf, 1
    table_entry leaf, 0, compressed, 0x4b
    table_entry leaf, 1, compressed_next, 0x4b
    table_entry leaf, 2, split_valid, 0x4b
    table_entry leaf, 3, split_valid_high, 0x4b
    table_entry leaf, 4, split_fault, 0x4b

    # Executable translation to a physical address outside RAM.
    la t0, leaf
    li t1, (0x38000000 >> 2) | 0x4b
    sd t1, 48(t0)

    la t0, root
    srli t0, t0, 12
    li t1, 8 << 60
    or t0, t0, t1
    csrw satp, t0
    sfence.vma

    li t0, 1 << 11
    csrw mstatus, t0
    la t0, supervisor
    csrw mepc, t0
    mret

supervisor:
    li s3, 1
    li t0, 0x40000ffe
    li s2, 16
1:
    jalr t0
    addi s2, s2, -1
    bnez s2, 1b

    # Keep the trained taken prediction at the same virtual address, but
    # remap the page to a c.addi followed by a return on the next page.
    li s3, 6
    li s0, 0
    table_entry leaf, 0, compressed_add, 0x4b
    sfence.vma
    li t0, 0x40000ffe
    jalr t0
    li t1, 1
    bne s0, t1, fail

    li s3, 2
    li s1, 0
    li t0, 0x40002ffe
    jalr t0
    li t1, 73
    bne s1, t1, fail

    li s3, 5
    li s1, 0
    la t0, split_branch
    jalr t0
    li t1, 37
    bne s1, t1, fail

    li s3, 7
    li s1, 0
    la t0, same_line_split_branch
    jalr t0
    li t1, 43
    bne s1, t1, fail

    li s3, 3
    li s0, 10
    li t0, 0x40004ffc
    jr t0

trap:
    csrr t0, mcause
    csrr t1, mepc
    csrr t2, mtval
    li t3, 3
    beq s3, t3, split_trap
    li t3, 4
    bne s3, t3, fail
    li t3, 1
    bne t0, t3, fail
    li t3, 0x40006030
    bne t1, t3, fail
    bne t2, t3, fail

    li a0, 0
    .word 0x4200007b  # m5_exit(0)
    j .

split_trap:
    li t3, 12
    bne t0, t3, fail
    li t3, 0x40004ffe
    bne t1, t3, fail
    addi t3, t3, 2
    bne t2, t3, fail
    li t3, 11
    bne s0, t3, fail
    li s3, 4
    li t0, 0x40006030
    csrw mepc, t0
    mret

fail:
    li a0, 0
    mv a1, s3
    .word 0x4400007b  # m5_fail(0, stage)
    j .

    # Enter at 0x10 to make the initial FTQ block end at the line boundary.
    .balign 64
    .space 16
split_branch:
    .rept 23
    .2byte 0x0001      # c.nop
    .endr
    jal zero, split_branch_target
    j fail
split_branch_target:
    li s1, 37
    ret

    # A block starting at 0x20 falls through to 0x60, within the second
    # cache line. The instruction at 0x5e must join across the FTQ boundary.
    .balign 64
    .space 32
same_line_split_branch:
    .rept 31
    .2byte 0x0001
    .endr
    jal zero, same_line_split_target
    j fail
same_line_split_target:
    li s1, 43
    ret

.balign 4096
root: .zero 4096
middle: .zero 4096
leaf: .zero 4096

compressed:
    .zero 4094
    .2byte 0x8082    # c.jr ra

compressed_add:
    .zero 4094
    .2byte 0x0405    # c.addi s0, 1
compressed_next:
    ret
    .balign 4096

split_valid:
    .zero 4094
    .2byte 0x0493    # low halfword of addi s1, zero, 73
split_valid_high:
    .2byte 0x0490
    ret
    .balign 4096

split_fault:
    .zero 4092
    .2byte 0x0405    # c.addi s0, 1
    .2byte 0x0493    # high halfword in unmapped virtual page
