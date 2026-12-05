/* Titan's clean-room Saturn firmware: reset vectors, the entry points at
 * fixed ROM addresses, and the SCU interrupt stubs.
 *
 * Both SH-2s start from the same reset vector; BCR1 bit 15 tells the slave
 * apart (Titan's emulation code, sh2.cpp).
 */

    .section .vectors, "ax"
    .global _titan_vectors
_titan_vectors:
    .long   _titan_reset            /* power-on reset PC */
    .long   0x06002000              /* power-on reset SP */
    .long   _titan_reset            /* manual reset PC */
    .long   0x06002000              /* manual reset SP */

/* 0x00000420: programs jump here to restart the firmware (libyaul's
 * bios_execute). */
    .section .restart, "ax"
    .global _titan_restart
_titan_restart:
    mov.l   .Lreset_addr, r0
    jmp     @r0
    nop
    .align 2
.Lreset_addr:
    .long   _titan_reset

    .text
    .align 2
    .global _titan_reset
_titan_reset:
    /* Interrupts off (I = 15). */
    mov     #0xF0, r0
    extu.b  r0, r0
    ldc     r0, sr

    /* Master or slave? */
    mov.l   .Lbcr1, r1
    mov.l   @r1, r0
    mov.l   .Lslave_bit, r2
    tst     r2, r0
    bf      .Lslave

    mov.l   .Lstack, r15
    mov.l   .Lvbr_master, r0
    ldc     r0, vbr
    mov.l   .Lmain, r0
    jsr     @r0
    nop
1:  bra     1b
    nop

.Lslave:
    mov.l   .Lstack_slave, r15
    mov.l   .Lvbr_slave, r0
    ldc     r0, vbr
    mov.l   .Lslave_main, r0
    jsr     @r0
    nop
2:  bra     2b
    nop

    .align 2
.Lbcr1:         .long 0xFFFFFFE0
.Lslave_bit:    .long 0x00008000
.Lstack:        .long 0x06002000
.Lstack_slave:  .long 0x06001800
.Lvbr_master:   .long 0x06000000
.Lvbr_slave:    .long 0x06000400
.Lmain:         .long _titan_main
.Lslave_main:   .long _titan_slave_main

/* Default handler: return from the interrupt. Copied to 0x0600083C at
 * start-up, the "do nothing" handler address programs use. */
    .align 2
    .global _titan_default_handler
_titan_default_handler:
    rte
    nop

/* Unexpected exceptions (illegal instruction, address error): record the
 * faulting PC, SR and stack pointer at 0x06000CF0 for diagnostics, then
 * stop. */
    .global _titan_halt_handler
_titan_halt_handler:
    mov.l   .Lfault_info, r0
    mov.l   r15, @r0
    mov.l   @r15, r1
    mov.l   r1, @(4, r0)
    mov.l   @(4, r15), r1
    mov.l   r1, @(8, r0)
3:  bra     3b
    nop
    .align 2
.Lfault_info:   .long 0x26000CF0

/* SCU interrupts 0x40-0x5F: each stub saves r0, puts its index in r0 and
 * joins the common path, which calls titan_scu_dispatch(index). */
    .macro scu_stub n
_titan_scu_stub_\n:
    mov.l   r0, @-r15
    bra     .Lscu_common
    mov     #\n, r0
    .endm

    .align 2
    .irp n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    scu_stub \n
    .endr

.Lscu_common:
    mov.l   r1, @-r15
    mov.l   r2, @-r15
    mov.l   r3, @-r15
    mov.l   r4, @-r15
    mov.l   r5, @-r15
    mov.l   r6, @-r15
    mov.l   r7, @-r15
    sts.l   pr, @-r15
    sts.l   mach, @-r15
    sts.l   macl, @-r15
    mov     r0, r4
    mov.l   .Ldispatch, r1
    jsr     @r1
    nop
    lds.l   @r15+, macl
    lds.l   @r15+, mach
    lds.l   @r15+, pr
    mov.l   @r15+, r7
    mov.l   @r15+, r6
    mov.l   @r15+, r5
    mov.l   @r15+, r4
    mov.l   @r15+, r3
    mov.l   @r15+, r2
    mov.l   @r15+, r1
    mov.l   @r15+, r0
    rte
    nop

    .align 2
.Ldispatch:     .long _titan_scu_dispatch

    .section .rodata
    .align 2
    .global _titan_scu_stubs
_titan_scu_stubs:
    .irp n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    .long   _titan_scu_stub_\n
    .endr

/* titan_jump(sp, pc): start code at pc on stack sp. */
    .text
    .align 2
    .global _titan_jump
_titan_jump:
    mov     r4, r15
    jmp     @r5
    nop
