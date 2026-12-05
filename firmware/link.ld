/* Titan's clean-room Saturn firmware: a 512 KiB IPL ROM image.
 * C names get a leading underscore on SH, hence ___data_start for __data_start. */
OUTPUT_FORMAT("elf32-sh")
OUTPUT_ARCH(sh)
ENTRY(_titan_reset)

MEMORY
{
    rom  (rx)  : ORIGIN = 0x00000000, LENGTH = 512K
    /* Firmware variables; 0x06001800-0x06002000 is the boot stack. */
    ram  (rwx) : ORIGIN = 0x06001000, LENGTH = 0x800
}

SECTIONS
{
    .vectors 0x00000000 : { KEEP(*(.vectors)) } > rom
    .restart 0x00000420 : { KEEP(*(.restart)) } > rom
    .text 0x00000500 : {
        *(.text .text.*)
    } > rom
    .rodata : { *(.rodata .rodata.*) . = ALIGN(4); } > rom
    .data : AT(LOADADDR(.rodata) + SIZEOF(.rodata)) {
        ___data_start = .;
        *(.data .data.*)
        LONG(0) /* never empty, so its load address stays in ROM */
        . = ALIGN(4);
        ___data_end = .;
    } > ram
    ___data_load = LOADADDR(.data);
    .bss (NOLOAD) : {
        ___bss_start = .;
        *(.bss .bss.* COMMON)
        . = ALIGN(4);
        ___bss_end = .;
    } > ram
    /DISCARD/ : { *(.comment) *(.note*) }
}
