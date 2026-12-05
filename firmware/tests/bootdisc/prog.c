/* Test program for Titan's firmware: uses the BIOS services and records the
 * results in high work RAM for fwrun --peek. */
#include <stdint.h>

#define RESULTS ((volatile uint32_t *)0x26003F00) /* uncached */
/* [0] VBlank count  [1] main loop marker  [2] slave marker
 * [3] clock after SYS_CHGSYSCK  [4] IP marker  [5] SP at start */

typedef void (*fn_t)(void);
#define BIOS_FN(addr) (*(void **)(addr))

static void vblank(void)
{
    RESULTS[0]++;
}

static void slave(void)
{
    for (;;) {
        RESULTS[2] = 0x5A7E0001;
    }
}

static void smpc(uint8_t cmd)
{
    volatile uint8_t *sf = (volatile uint8_t *)0x20100063, *com = (volatile uint8_t *)0x2010001F;
    while (*sf & 1) {
    }
    *sf = 1;
    *com = cmd;
    while (*sf & 1) {
    }
}

void start(void)
{
    uint32_t sp;
    __asm__ volatile("mov r15, %0" : "=r"(sp));
    RESULTS[5] = sp;

#ifndef TEST_CLOCK
#define TEST_CLOCK 1
#endif
#ifndef TEST_SLAVE
#define TEST_SLAVE 1
#endif
    if (TEST_CLOCK) {
        ((void (*)(uint32_t))BIOS_FN(0x06000320))(1); /* SYS_CHGSYSCK: 352 */
        RESULTS[3] = *(volatile uint32_t *)0x26000324;
    }

    ((void (*)(uint32_t, fn_t))BIOS_FN(0x06000300))(0x40, vblank); /* SYS_SETUINT */
    ((void (*)(uint32_t))BIOS_FN(0x06000340))(0xBFFE);              /* SYS_SETSCUIM */

    if (TEST_SLAVE) {
        ((void (*)(uint32_t, fn_t))BIOS_FN(0x06000310))(0x94, slave); /* slave entry */
        smpc(0x02);                                                     /* SSHON */
    }

    __asm__ volatile("ldc %0, sr" : : "r"(0u)); /* interrupts on */
    for (;;) {
        RESULTS[1] = 0x600DF00D;
    }
}
