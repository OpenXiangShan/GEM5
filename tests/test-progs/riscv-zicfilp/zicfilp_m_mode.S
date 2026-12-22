/* Zicfilp M-mode smoke test for the GEM5 O3 model.
 * Enable mseccfg.MLPE, perform a qualifying JALR to a non-LPAD target, and
 * check software-check cause 18 / mtval 2. The trap handler returns through
 * MPELP and exits with code zero only when both checks pass.
 */
.option norvc
.section .text
.globl _start
_start:
    la t0, trap_handler
    csrw mtvec, t0
    li t0, (1 << 10)
    csrs 0x747, t0                 /* Zicfilp: mseccfg.MLPE */
    la a0, bad_landing_target
    jalr x6, a0, 0                 /* Zicfilp: qualifying JALR via x10 */

bad_landing_target:
    addi t1, t1, 1                 /* Zicfilp: must not execute */
    j fail

trap_handler:
    csrr t1, mcause
    li t2, 18
    bne t1, t2, fail
    csrr t1, mtval
    li t2, 2
    bne t1, t2, fail
    la t0, pass
    csrw mepc, t0
    mret                            /* Zicfilp: restore MPELP */

pass:
    .word 0x00000017                /* Zicfilp: LPAD x0, zero label */
    li a0, 0
    .word ((0x21 << 25) | 0x7b)     /* gem5 m5_exit */

fail:
    li a0, 1
    .word ((0x21 << 25) | 0x7b)     /* gem5 m5_exit */
