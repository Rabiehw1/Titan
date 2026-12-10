/* Titan's clean-room Saturn firmware: reset vectors, the entry points at
 * fixed ROM addresses, and the SCU interrupt stubs.
 *
 * Both SH-2s start from the same reset vector; BCR1 bit 15 tells the slave
 * apart (Titan's emulation code, sh2.cpp).
 */

    .section .vectors, "ax"
    .global _titan_vectors
_titan_vectors:
    /* Saturn reset vectors use the cache-through mirror of the IPL. */
    .long   _titan_reset + 0x20000000 /* power-on reset PC */
    .long   0x06002000               /* power-on reset SP */
    .long   _titan_reset + 0x20000000 /* manual reset PC */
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
.Lstack_slave:  .long 0x06001000 /* separate from the running master stack */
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
 * joins the common path and invokes the registered callback. */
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
    add     #-4, r15            /* Previous SCU mask lives at frame offset 24. */
    mov.l   r4, @-r15
    mov.l   r5, @-r15
    mov.l   r6, @-r15
    mov.l   r7, @-r15
    sts.l   pr, @-r15
    stc.l   gbr, @-r15
    mov     r0, r4
    mov     r15, r5
    mov.l   .Lscu_prepare, r1
    jsr     @r1
    add     #24, r5
    tst     r0, r0
    bt      .Lscu_restore
    /* Thread schedulers can replace this frame while handling VBlank. */
    jsr     @r0
    nop
.Lscu_restore:
    mov.l   .Lscu_finish, r1
    jsr     @r1
    mov.l   @(24,r15), r4
    ldc.l   @r15+, gbr
    lds.l   @r15+, pr
    mov.l   @r15+, r7
    mov.l   @r15+, r6
    mov.l   @r15+, r5
    mov.l   @r15+, r4
    add     #4, r15
    mov.l   @r15+, r3
    mov.l   @r15+, r2
    mov.l   @r15+, r1
    mov.l   @r15+, r0
    rte
    nop

    .align 2
.Lscu_prepare:  .long _titan_scu_prepare
.Lscu_finish:   .long _titan_scu_finish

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

/* ROM pointer traps (docs/titan-firmware.md, "Watching what games do").
 * Every word from 0x010 to 0xBFF (except the restart code at 0x420) holds
 * a pointer to its own trap stub. A program that reads a pointer from one of
 * these ROM addresses and calls it lands in titan_trap, which records the
 * address, the caller and the first two arguments (titan_trap_record) and
 * returns 0. Titan's titan.log lists the records (firmware/README.md). */
    .macro trap_ptrs first, last
    .set addr, \first
    .rept (\last - \first) / 4
    .long _titan_trap_stubs + (addr - 0x10)
    .set addr, addr + 4
    .endr
    .endm

    .section .traps_low, "a"
    trap_ptrs 0x010, 0x420
    .section .traps_high, "a"
    trap_ptrs 0x430, 0xC00

/* One 4-byte stub per word: push the caller's PR, then bsr to the common
 * code; the delay slot (the next stub's first instruction) pushes the stub's
 * own return address (stub + 6), which identifies the word. */
    .section .trap_stubs, "ax"
    .align 2
    .global _titan_trap_stubs
_titan_trap_stubs:
    .rept (0xC00 - 0x10) / 4
    sts.l   pr, @-r15
    bsr     _titan_trap
    .endr
    sts.l   pr, @-r15

    .align 2
    .global _titan_trap
_titan_trap:
    mov.l   @r15+, r0           /* stub + 6: PR after the stub's bsr */
    mov.l   @r15+, r1           /* caller's PR */
    mov.l   .Ltrap_stubs, r2
    sub     r2, r0              /* index * 4 + 6 */
    bra     .Ltrap_record
    add     #10, r0             /* 0x10 + index * 4 = ROM address */

/* Traps for the BIOS RAM pointer slots 0x06000200-0x060003FF that the
 * firmware leaves unused (filled in titan_services_init). */
    .global _titan_ram_trap_stubs
_titan_ram_trap_stubs:
    .rept 128
    sts.l   pr, @-r15
    bsr     _titan_ram_trap
    .endr
    sts.l   pr, @-r15

    .align 2
_titan_ram_trap:
    mov.l   @r15+, r0           /* stub + 6 */
    mov.l   @r15+, r1           /* caller's PR */
    mov.l   .Lram_stubs, r2
    sub     r2, r0
    add     #-6, r0             /* index * 4 */
    mov.l   .Lram_slots, r2
    add     r2, r0              /* 0x06000200 + index * 4 */

/* r0 = entry address, r1 = caller. Record it with
 * titan_trap_record(address, caller, r4, r5) and return 0. Everything this
 * clobbers is caller-saved for the program that made the call. */
.Ltrap_record:
    mov.l   r1, @-r15
    mov     r4, r6
    mov     r5, r7
    mov     r0, r4
    mov     r1, r5
    mov.l   .Ltrap_record_fn, r2
    jsr     @r2
    nop
    lds.l   @r15+, pr
    rts
    mov     #0, r0
    .align 2
.Ltrap_stubs:     .long _titan_trap_stubs
.Lram_stubs:      .long _titan_ram_trap_stubs
.Lram_slots:      .long 0x06000200
.Ltrap_record_fn: .long _titan_trap_record
