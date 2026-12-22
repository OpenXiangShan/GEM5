/* Every iteration retires 12 scalar loads, one on a changing branch path.
 * Unaligned accesses are not required. The wrong path must not advance REF.
 */
.section .text
.globl _start
_start:
    la s0, data
    li t0, 0x6000
    csrs mstatus, t0
    li s1, 256
    li s2, -1
    li s3, 0
    rdcycle t0
    sd t0, 16(s0)
    ld t1, 16(s0)
    bne t0, t1, fail
loop:
    sd s1, 0(s0)
    c.ld a0, 0(s0)
    bne a0, s1, fail
    c.lw a1, 0(s0)
    add s3, s3, a1
    lb a2, 8(s0)
    lbu a3, 8(s0)
    lh a4, 8(s0)
    lhu a5, 8(s0)
    lw t1, 8(s0)
    lwu t2, 8(s0)
    bne a2, s2, fail
    bne a4, s2, fail
    bne t1, s2, fail
    beq a2, a3, fail
    beq a4, a5, fail
    beq t1, t2, fail
    flw ft0, 8(s0)
    c.fld fa0, 0(s0)
    fmv.x.d t3, fa0
    bne t3, s1, fail
    fmv.x.d t4, ft0
    bne t4, s2, fail
    andi t0, s1, 1
    beqz t0, even
    ld t0, 8(s0)
    bne t0, s2, fail
    j next
even:
    ld t0, 0(s0)
    bne t0, s1, fail
next:
    ld t5, 0(s0)
    addi s1, t5, -1
    bnez s1, loop
    li t0, 32896
    bne s3, t0, fail
    li a0, 0
    .word 0x0000006b
fail:
    j fail
.balign 64
data:
    .dword 0, -1, 0
