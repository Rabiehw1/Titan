    .section .text.entry
    .global _entry
_entry:
    mov.l   .Lstart, r0
    jmp     @r0
    nop
    .align 2
.Lstart: .long _start
