/* Stream eight stores per cold cache line. With PARTIAL_LINE, repeat the
 * first store instead of writing the last word. This keeps the dynamic
 * instruction count and line addresses the same while changing the mask.
 * Link with tests/test-progs/riscv-smt-rar/link.ld and use --raw-cpt.
 */
.section .text.init
.globl _start
_start:
    la t0, lines
    li t1, 8192
    li t2, -1
write_line:
    sd t2, 0(t0)
    sd t2, 8(t0)
    sd t2, 16(t0)
    sd t2, 24(t0)
    sd t2, 32(t0)
    sd t2, 40(t0)
    sd t2, 48(t0)
#ifdef PARTIAL_LINE
    sd t2, 0(t0)
#else
    sd t2, 56(t0)
#endif
    addi t0, t0, 64
    addi t1, t1, -1
    bnez t1, write_line

    fence rw, rw
    ld t3, -16(t0)
    bne t3, t2, failed
    ld t3, -8(t0)
#ifdef PARTIAL_LINE
    bnez t3, failed
#else
    bne t3, t2, failed
#endif
    li a0, 0
    .word 0x0000006b
failed:
    j failed

.section .bss
.balign 64
lines:
    .skip 8192 * 64
