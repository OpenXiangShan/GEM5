/* Compare runs of one and two halves of a pointer chain. Each half has
 * 4096 different 64-byte lines. The second half is cold when first entered.
 * Build with -DNUM_PASSES=1 and =2 and the riscv-smt-rar linker script.
 */
#ifndef NUM_PASSES
#define NUM_PASSES 2
#endif
#if NUM_PASSES != 1 && NUM_PASSES != 2
#error "NUM_PASSES must be 1 or 2"
#endif
.section .text.init
.globl _start
_start:
    la s0, lines
    mv t0, s0
    li s1, NUM_PASSES
pass:
    li t1, 256
loop:
    .rept 16
    ld t0, 0(t0)
    .endr
    addi t1, t1, -1
    bnez t1, loop
    addi s1, s1, -1
    bnez s1, pass
#if NUM_PASSES == 1
    la s0, halfway
#endif
    bne t0, s0, failed
    li a0, 0
    .word 0x0000006b
failed:
    j failed
.section .data
.balign 64
lines:
.macro half base, next
.set n, 0
.rept 4096
    .if (((n + 1543) % 4096) == 0)
    .dword \next
    .else
    .dword \base + (((n + 1543) % 4096) * 64)
    .endif
    .zero 56
    .set n, n+1
.endr
.endm
    half lines, halfway
halfway:
    half halfway, lines
