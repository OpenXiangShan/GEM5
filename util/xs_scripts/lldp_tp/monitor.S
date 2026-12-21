// Revisit five fixed anchors per twelve lines. Change the remaining
// addresses across passes so that a replay can have unused targets.
.section .text
.option norvc
.global _start
_start:
    lla s0, table
#ifdef JOINT
    lla s6, consumer
#endif
    li t0,0
    li s1,4095
    li s2,1103515245
    li s3,65535
    li s4,12
    li s5,7
loop:
    and a1,t0,s1
    srli a2,t0,12
    and a2,a2,s5
    remu a3,a1,s4
    sltiu a3,a3,5
    addi a3,a3,-1
    and a2,a2,a3
    slli a2,a2,12
    or a1,a1,a2
    mul a1,a1,s2
    srli a1,a1,12
    and a1,a1,s3
    slli a1,a1,6
    add a1,a1,s0
    ld t1,0(a1)
#ifdef JOINT
    sh2add t1,t1,s6
    lw t2,-16(t1)
#endif
    addi t0,t0,1
    j loop
.balign 4096
table:
#ifdef JOINT
    // Each producer selects the corresponding line in the second array.
    .set idx,0
    .rept 65536
    .dword idx*16+4
    .zero 56
    .set idx,idx+1
    .endr
consumer:
#endif
    .zero 0x400000
