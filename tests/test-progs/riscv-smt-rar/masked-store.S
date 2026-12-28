/* Two harts exchange a buffer of cache lines. Each writer round modifies
 * offsets 0, 15, and 63, overwriting offset 0 a second time. The reader
 * checks every byte after the release/acquire handshake. Use link.ld.
 */
.section .text.init
.globl _start
_start:
    csrr t0, mhartid
    la s0, lines
    la s1, phase
    li s2, 1
    bnez t0, reader
writer_round:
    mv t0, s0
    li t1, 96
    addi t2, s2, 16
    addi t3, s2, 32
    addi t4, s2, 48
write_line:
    sb s2, 0(t0)
    sb t2, 15(t0)
    sb t3, 63(t0)
    .rept 24
    nop
    .endr
    sb t4, 0(t0)
    addi t0, t0, 64
    addi t1, t1, -1
    bnez t1, write_line
    fence rw,w
    sd s2, 0(s1)
wait_ack:
    ld t0, 64(s1)
    bne t0, s2, wait_ack
    fence r,rw
    addi s2, s2, 1
    li t0, 3
    blt s2, t0, writer_round
park:
    j park
reader:
    ld t0, 0(s1)
    bne t0, s2, reader
    fence r,rw
    mv t0, s0
    li t1, 96
check_line:
    li t2, 0
check_byte:
    li t3, 0xa5
    bnez t2, check_15
    addi t3, s2, 48
check_15:
    li t4, 15
    bne t2, t4, check_63
    addi t3, s2, 16
check_63:
    li t4, 63
    bne t2, t4, compare
    addi t3, s2, 32
compare:
    lbu t5, (t0)
    bne t5, t3, fail
    addi t0, t0, 1
    addi t2, t2, 1
    li t4, 64
    blt t2, t4, check_byte
    addi t1, t1, -1
    bnez t1, check_line
    fence rw,w
    sd s2, 64(s1)
    addi s2, s2, 1
    li t0, 3
    blt s2, t0, reader
    la a0, pass_msg
    j report
fail:
    la a0, fail_msg
report:
    li t4, 0x40600004
1:  lbu t1, (a0)
    beqz t1, 2f
    sb t1, (t4)
    addi a0, a0, 1
    j 1b
2:  fence rw,rw
    .word 0x0000006b
    j park

.section .rodata
pass_msg: .asciz "MASKED_STORE_PASS\n"
fail_msg: .asciz "MASKED_STORE_FAIL\n"
.section .data
.balign 64
phase: .zero 128
lines: .fill 96*64, 1, 0xa5
