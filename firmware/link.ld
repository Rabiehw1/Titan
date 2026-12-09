/* Titan's clean-room Saturn firmware: a 512 KiB IPL ROM image.
 * C names get a leading underscore on SH, hence ___data_start for __data_start. */
OUTPUT_FORMAT("elf32-sh")
OUTPUT_ARCH(sh)
ENTRY(_titan_reset)

MEMORY
{
    rom  (rx)  : ORIGIN = 0x00000000, LENGTH = 512K
    /* Private globals after the VDP2 and backup tables, before SCU priorities.
     * Neither default SH-2 stack can grow into this area. */
    ram  (rwx) : ORIGIN = 0x060009A0, LENGTH = 0xE0
}

SECTIONS
{
    .vectors 0x00000000 : { KEEP(*(.vectors)) } > rom
    .traps_low 0x00000010 : { KEEP(*(.traps_low)) } > rom
    .restart 0x00000420 : { KEEP(*(.restart)) } > rom
    .traps_high 0x00000430 : { KEEP(*(.traps_high)) } > rom
    .trap_stubs 0x00001000 : { KEEP(*(.trap_stubs)) } > rom
    .text 0x00002000 : {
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
