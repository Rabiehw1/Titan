    .section .text.entry
    .global _entry
_entry:
    mov.l   .Lmaster_sp, r0
    mov.l   r15, @r0
    mov.l   .Lstart, r0
    jmp     @r0
    nop
    .align 2
.Lstart: .long _start
.Lmaster_sp: .long 0x26003F14

    .text
    .align 2
    .global _slave_entry
_slave_entry:
    mov.l   .Lslave_sp, r0
    mov.l   r15, @r0
    mov.l   .Lslave, r0
    jmp     @r0
    nop
    .align 2
.Lslave_sp: .long 0x26003F38
.Lslave:    .long _slave
