/* Test disc boot header (IP): Titan's own, for testing the firmware. No
 * security code or area code: Titan's firmware doesn't check them. */
    .section .text
    .ascii "SEGA SEGASATURN "   /* 00 hardware ID */
    .ascii "TITAN TEST      "   /* 10 maker */
    .ascii "T-TITAN01 "         /* 20 product */
    .ascii "V1.000"             /* 2A version */
    .ascii "20261205"           /* 30 release date */
    .ascii "CD-1/1  "           /* 38 device */
    .ascii "JTUE      "         /* 40 areas */
    .ascii "      "             /* 4A */
    .ascii "J               "   /* 50 peripherals */
    .ascii "TITAN FIRMWARE BOOT TEST"
    .fill 112 - 24, 1, 0x20     /* 60 title, 112 bytes */
    .long 0, 0, 0, 0            /* D0 reserved */
    .long 0x00001000            /* E0 IP size */
    .long 0                     /* E4 reserved */
    .long 0x06003000            /* E8 Stack-M */
    .long 0x06002E00            /* EC Stack-S */
    .long 0x06004000            /* F0 1st read address */
    .long 0                     /* F4 1st read size */
    .long 0, 0                  /* F8 reserved */
/* 0x100: entry. Record that the IP ran, then start the program. */
    mov.l   .Lmark, r1
    mov.l   .Lip_ran, r0
    mov.l   r0, @r1
    mov.l   .Lfirst, r0
    jmp     @r0
    nop
    .align 2
.Lmark:     .long 0x26003F10
.Lip_ran:   .long 0x1B0071B0
.Lfirst:    .long 0x06004000
    .balign 0x1000, 0
