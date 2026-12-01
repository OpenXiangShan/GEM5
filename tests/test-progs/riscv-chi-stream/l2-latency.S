/* Compare two and three traversals of the same warm 256 KiB ring.
 * Each load produces the address for the next load. The odd line stride
 * visits all 4096 lines exactly once before returning to the head.
 * Build with -DNUM_PASSES=2 or =3 and the riscv-smt-rar linker script.
 * Increase SLOT_BYTES to concentrate the same loads on fewer cache sets.
 */
#ifndef NUM_PASSES
#define NUM_PASSES 3
#endif
#ifndef SLOT_BYTES
#define SLOT_BYTES 64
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
    bne t0, s0, failed
    addi s1, s1, -1
    bnez s1, pass
    li a0, 0
    .word 0x0000006b
failed:
    j failed

.section .data
.balign 64
lines:
.set n, 0
.rept 4096
    .dword lines + (((n + 1543) % 4096) * SLOT_BYTES)
    .zero SLOT_BYTES - 8
    .set n, n+1
.endr
