/* DELTA selects the signed overflow boundary for C[0,0] += DELTA * 1. */
.if DELTA == 1
    .equ old_c, 0x7fffffff
    .equ expected, 0x80000000
.elseif DELTA == -1
    .equ old_c, 0x80000000
    .equ expected, 0x7fffffff
.else
    .error "DELTA must be 1 or -1"
.endif

.section .text
.option norelax
.global _start
_start:
    la t0, fail
    csrw mtvec, t0
    .word 0x0000002b                   /* minit */
    .insn r 0x2b, 4, 0x40, x0, x0, x0  /* msyncregreset token 0 */
    li t0, 2
    .insn r 0x2b, 0, 0x21, x0, t0, x0  /* msetcfg tr0, int8 */
    .insn r 0x2b, 0, 0x21, x1, t0, x0  /* msetcfg tr1, int8 */
    li t0, 4
    .insn r 0x2b, 0, 0x21, x4, t0, x0  /* msetcfg acc0, int32 */
    li t0, 128
    .insn r 0x2b, 0, 0x11, x0, t0, x0  /* msettilem */
    .insn r 0x2b, 0, 0x19, x0, t0, x0  /* msettilen */
    li t0, 64
    .insn r 0x2b, 0, 0x09, x0, t0, x0  /* msettilek */
    csrwi 0x80a, MSATEN
    csrr t0, 0x80a
    li t1, MSATEN
    bne t0, t1, fail

    la t0, a
    li t1, 64
    .insn r 0x2b, 1, 0x00, x0, t0, t1  /* mla tr0 */
    la t0, b
    .insn r 0x2b, 1, 0x08, x1, t0, t1  /* mlb tr1 */
    la t0, c
    li t1, 512
    .insn r 0x2b, 1, 0x10, x4, t0, t1  /* mlc acc0 */
    .insn r 0x2b, 2, 0x00, x4, x0, x1  /* mmacc acc0, tr0, tr1 */
    la t0, output
    .insn r 0x2b, 1, 0x11, x4, t0, t1  /* msc acc0 */
    .insn r 0x2b, 4, 0x48, x0, x0, x0  /* mrelease token 0 */
    li t1, 1
    .insn r 0x2b, 4, 0x50, x0, t1, x0  /* macquire token 0 */
    fence rw, rw
    lwu t1, 0(t0)
    li t2, expected
    bne t1, t2, fail
    li a0, 0
    .word 0x0005006b                   /* XiangShan good trap */
fail:
    j fail

.section .data
.balign 64
a:  .byte DELTA
    .zero 128 * 64 - 1
b:  .byte 1
    .zero 128 * 64 - 1
c:  .word old_c
    .zero 128 * 512 - 4

.section .bss
.balign 64
output:
    .zero 128 * 512
