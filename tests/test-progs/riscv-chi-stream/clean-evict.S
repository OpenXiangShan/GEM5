/* Follow congruent clean lines past the private L2 and L1D capacities.
 * An intermediate read probes the surviving L1D copy; the last read
 * identifies the refill source of the same line in ProtocolTrace.
 */
.section .text.init
.globl _start
_start:
    la s0, victim
    ld t0, 0(s0)
    .rept 3
    ld t0, 0(t0)
    .endr
    fence r,r
    ld t1, 8(s0)
    li t2, 42
    bne t1, t2, fail
    fence r,r
    .rept 12
    ld t0, 0(t0)
    .endr
    bne t0, s0, fail
    fence r,r
    ld t1, 8(s0)
    bne t1, t2, fail
    la a0, pass_msg
    j report
fail:
    la a0, fail_msg
report:
    li t2, 0x40600004
1:  lbu t1, 0(a0)
    beqz t1, 2f
    sb t1, 0(t2)
    addi a0, a0, 1
    j 1b
2:  fence rw,rw
    .word 0x0000006b
.section .rodata
pass_msg: .asciz "CLEAN_EVICT_PASS\n"
fail_msg: .asciz "CLEAN_EVICT_FAIL\n"
.section .data
.balign 4096
.space 512
victim:
.rept 15
    .dword . + 4096
    .dword 42
    .space 4080
.endr
    .dword victim
