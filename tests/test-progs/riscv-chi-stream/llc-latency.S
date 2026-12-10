// Compare two builds with different NUM_PASSES to measure warmed LLC hits.
// The 64 resident lines share one L2 set in the 2 MiB, 8-way KMHV3 L2.
// They occupy eight sets in the 32 MiB, 16-way LLC, with eight lines per set.
// Seed each line with a same-value store so the Classic victim LLC receives
// the data on dirty eviction. The measured traversals are read-only.
// Define PACE_LOADS to let evictions from the previous load make progress
// before the next load. This mode includes 16 dependent ALU ops per load.
// Use the riscv-smt-rar linker script and verify LLC hits with cache counters.
#ifndef NUM_PASSES
#define NUM_PASSES 32
#endif

#define RING_LINES 64
#define SLOT_BYTES (256 * 1024)
#define L2_SET_OFFSET (3 * 64)

.section .text.init
.globl _start
_start:
    la s0, lines
    mv t0, s0
    li t1, RING_LINES
seed:
    ld t2, 0(t0)
    sd t2, 0(t0)
    mv t0, t2
    addi t1, t1, -1
    bnez t1, seed
    fence rw, rw
    mv t0, s0
    li s1, NUM_PASSES
pass:
    li t1, RING_LINES / 16
loop:
    .rept 16
    ld t0, 0(t0)
#ifdef PACE_LOADS
    .rept 16
    xori t0, t0, 1
    .endr
#endif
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
// Keep ring data away from instruction fetch and use a fixed L2 set.
.balign SLOT_BYTES
.zero L2_SET_OFFSET
lines:
.set n, 0
.rept RING_LINES
    .dword lines + (((n + 23) % RING_LINES) * SLOT_BYTES)
    .if n != RING_LINES - 1
    .zero SLOT_BYTES - 8
    .endif
    .set n, n+1
.endr
