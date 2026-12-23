// Three native Zba chains and one fusible pair. Switch one base at
// iteration 1024. Use REVERSE to swap the ADD sources and flush all rules.
// WITH_PREFIX exercises native, deliberately unfused and RVC fused tails.
.section .text
.option norvc
.global _start
_start:
    lla s0, indices
    lla s1, data1
    lla s2, data2
    lla s3, data3
    lla s4, data4
    li s5, 2048
    li s6, 1024
loop:
index1:
    lw t0,0(s0)
#ifdef WITH_PREFIX
    andi t0,t0,-64
#endif
    sh1add t0,t0,s1
    lw a0,8(t0)
index2:
    lw t1,64(s0)
#ifdef WITH_PREFIX
    addiw t1,t1,-4
    slli t1,t1,2
    nop
    add t1,s2,t1
#else
    sh2add t1,t1,s2
#endif
    lw a1,-12(t1)
index3:
    lw t2,128(s0)
#ifdef WITH_PREFIX
    srli t2,t2,6
#endif
    sh3add t2,t2,s3
    ld a2,16(t2)
index4:
    lw t3,192(s0)
#ifdef WITH_PREFIX
    srli t3,t3,6
    .option push
    .option rvc
    c.slli t3,3
    c.add t3,s4
    .option pop
#else
    slli t3,t3,2
#ifdef REVERSE
    add t3,s4,t3
#else
    add t3,t3,s4
#endif
#endif
    lw a3,-4(t3)
    addi s0,s0,256
    addi s5,s5,-1
    bne s5,s6,again
#ifdef REVERSE
    sfence.vma
#endif
    lla s2,changed
again:
    bnez s5,loop
end:
    j end
.balign 4096
indices:
.set idx,0
.rept 8192
    .word ((idx*353+37)%8192)*32+32
    .zero 60
    .set idx,idx+1
.endr
.balign 4096
data1:
    .zero 0x100000
data2:
    .zero 0x200000
data3:
    .zero 0x300000
data4:
    .zero 0x200000
changed:
    .zero 0x200000
