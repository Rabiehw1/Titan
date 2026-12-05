ENTRY(_entry)
SECTIONS
{
    . = 0x06004000;
    .text : { *(.text.entry) *(.text .text.*) *(.rodata .rodata.*) *(.data .data.*) *(.bss .bss.* COMMON) }
}
