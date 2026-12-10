/* Test program for Titan's firmware: uses the BIOS services and records the
 * results in high work RAM for fwrun --peek. */
#include <stdint.h>

#define RESULTS ((volatile uint32_t *)0x26003F00) /* uncached */
/* [0] VBlank count  [1] main loop marker  [2] slave marker
 * [3] clock after SYS_CHGSYSCK  [4] IP marker  [5] SP at start
 * [6], [7] return values of the trapped calls (0)
 * [8] CD block HIRQ "disc changed" bit at start (0: cleared)
 * [9] backup library: internal device entry (device << 16 | partitions)
 * [10] backup library results: status, write, read, verify (one byte each)
 * [11] backup library: files listed by dir  [12] read-back matched (1)
 * [13] the VDP2 register image buffer at *0x06000260 holds what was written
 * [14] the slave stack pointer before entering C */



/* [15] semaphore results, [16] master vector defaults, [17] slave defaults. */

typedef void (*fn_t)(void);

static __attribute__((noinline)) uint32_t vector_defaults(void)
{
    return *(volatile uint16_t *)0xFFFFFE60 == 0x0F00 &&
           *(volatile uint16_t *)0xFFFFFE62 == 0x6061 &&
           *(volatile uint16_t *)0xFFFFFE64 == 0x6263 &&
           *(volatile uint16_t *)0xFFFFFE66 == 0x6465 &&
           *(volatile uint16_t *)0xFFFFFE68 == 0x6600 &&
           *(volatile uint16_t *)0xFFFFFEE4 == 0x6869 &&
           *(volatile uint32_t *)0xFFFFFF0C == 0x6E &&
           *(volatile uint32_t *)0xFFFFFFA0 == 0x6D &&
           *(volatile uint32_t *)0xFFFFFFA8 == 0x6C;
}
#define BIOS_FN(addr) (*(void **)(addr))

/* Backup library structures (libyaul bup.h; 4-byte device entries as games
 * read them, see docs/titan-firmware.md). */
struct bup_config {
    uint16_t device, partitions;
};
struct bup_dir {
    char filename[12];
    char comment[11];
    uint8_t language;
    uint32_t date, data_size;
    uint16_t block_size;
};
typedef int32_t (*bup_fn)();

static void bup_test(void)
{
    static uint32_t lib[16], work[16];
    struct bup_config devs[3];
    ((void (*)(void *, void *, struct bup_config *))BIOS_FN(0x06000358))(lib, work, devs);
    RESULTS[9] = ((uint32_t)devs[0].device << 16) | devs[0].partitions;
    bup_fn *t = *(bup_fn **)0x06000354;
    RESULTS[18] = (uint32_t)t[1](0, 0) | ((uint32_t)t[1](0, 1) << 8) |
                  ((uint32_t)t[1](0, 2) << 16) | ((uint32_t)t[1](1, 0) << 24);
    uint32_t st[6];
    const int32_t s_status = t[3](0, 100, st);
    uint8_t data[100], back[100];
    for (int i = 0; i < 100; i++) {
        data[i] = (uint8_t)(i * 7 + 3);
        back[i] = 0;
    }
    struct bup_dir d = {.filename = "TITANTEST", .comment = "test", .language = 1, .date = 0, .data_size = 100};
    const int32_t s_write = t[4](0, &d, data, 0);
    const int32_t s_read = t[5](0, "TITANTEST", back);
    const int32_t s_verify = t[8](0, "TITANTEST", data);
    RESULTS[10] = ((uint32_t)(s_status & 0xFF) << 24) | ((uint32_t)(s_write & 0xFF) << 16) |
                  ((uint32_t)(s_read & 0xFF) << 8) | (uint32_t)(s_verify & 0xFF);
    struct bup_dir list[4];
    RESULTS[11] = (uint32_t)t[7](0, "TITAN", 4, list);
    uint32_t same = 1;
    for (int i = 0; i < 100; i++) {
        same &= back[i] == data[i];
    }
    RESULTS[12] = same;
}

static void vblank(void)
{
    RESULTS[0]++;
}

static void direct_vblank(void)
{
    vblank();
    RESULTS[24] |= 4;
}

extern void slave_entry(void);

static __attribute__((interrupt_handler)) void slave_timer(void)
{
}

void slave(void)
{
    uint32_t sr;
    __asm__ volatile("stc sr, %0" : "=r"(sr));
    RESULTS[34] = ((*(volatile uint8_t *)0xFFFFFE10u & 0x80u) != 0) && (sr & 0xF0u) != 0xF0u;
    const uint32_t master_mask = *(volatile uint32_t *)0x26000348;
    ((void (*)(uint32_t))BIOS_FN(0x06000340))(0);
    ((void (*)(uint32_t, uint32_t))BIOS_FN(0x06000344))(0, 0);
    RESULTS[35] = *(volatile uint32_t *)0x26000348 == master_mask &&
                  *(volatile uint32_t *)0x25FE00A0 == master_mask;

    RESULTS[17] = vector_defaults();
    ((void (*)(uint32_t, fn_t))BIOS_FN(0x06000310))(0x65, slave_timer);
    fn_t (*get_vector)(uint32_t) = (fn_t (*)(uint32_t))BIOS_FN(0x06000314);
    RESULTS[21] = get_vector(0x65) == slave_timer && get_vector(0x165) == slave_timer &&
                  *(volatile uint32_t *)0x06000194 == 0x0600083C;
    for (;;) {
        RESULTS[2] = 0x5A7E0001;
    }
}

static void direct_slave(void)
{
    uint32_t sp;
    __asm__ volatile("mov r15, %0" : "=r"(sp));
    RESULTS[36] = (sp & ~3u) == 0x06001000u;
    for (;;) {
        RESULTS[25] = 0x5A7E0164;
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

static __attribute__((noinline)) void semaphore_test(void)
{
    uint32_t (*acquire)(uint32_t) = (uint32_t (*)(uint32_t))BIOS_FN(0x06000330);
    void (*release)(uint32_t) = (void (*)(uint32_t))BIOS_FN(0x06000334);
    const uint32_t first = acquire(0xFF);
    const uint32_t second = acquire(0xFF);
    const uint32_t independent = acquire(0);
    release(0xFF);
    const uint32_t after_release = acquire(0xFF);
    release(0);
    release(0xFF);
    RESULTS[15] = (first << 12) | (second << 8) | (independent << 4) | after_release;
}

static __attribute__((noinline)) uint32_t read_pad_without_setting_sf(void)
{
    volatile uint8_t *ireg0 = (volatile uint8_t *)0x20100001;
    volatile uint8_t *ireg1 = (volatile uint8_t *)0x20100003;
    volatile uint8_t *ireg2 = (volatile uint8_t *)0x20100005;
    volatile uint8_t *command = (volatile uint8_t *)0x2010001F;
    volatile uint8_t *oreg0 = (volatile uint8_t *)0x20100021;
    volatile uint8_t *status = (volatile uint8_t *)0x20100061;
    *ireg0 = 0;
    *ireg1 = 0x08; /* optimized peripheral-only INTBACK */
    *ireg2 = 0xF0;
    *command = 0x10;
    for (uint32_t i = 0; i < 100000u; i++) {
        if ((*status & 0xC0) == 0xC0) {
            return *oreg0;
        }
    }
    return 0;
}

static uint16_t read_frc(void)
{
    volatile uint8_t *frc = (volatile uint8_t *)0xFFFFFE12;
    const uint8_t high = frc[0];
    return ((uint16_t)high << 8) | frc[1];
}

static __attribute__((noinline)) uint32_t intback_status_timing(void)
{
    volatile uint8_t *ireg = (volatile uint8_t *)0x20100001;
    volatile uint8_t *command = (volatile uint8_t *)0x2010001F;
    volatile uint8_t *sf = (volatile uint8_t *)0x20100063;
    *(volatile uint8_t *)0xFFFFFE16 = 0; /* count one FRT tick per 8 CPU cycles */
    ireg[0] = 1;
    ireg[2] = 0;
    ireg[4] = 0xF0;
    *sf = 1;
    const uint16_t start = read_frc();
    *command = 0x10;
    for (uint32_t i = 0; i < 100000u; i++) {
        if (!(*sf & 1)) {
            const uint16_t elapsed = (uint16_t)(read_frc() - start);
            return elapsed >= 750 && elapsed <= 1500;
        }
    }
    return 0;
}

static void cd_test_command(uint16_t command, uint16_t selector)
{
    volatile uint16_t *hirq = (volatile uint16_t *)0x25890008;
    volatile uint16_t *cr = (volatile uint16_t *)0x25890018;

    *hirq = 0xFFFE;
    cr[0] = command;
    cr[2] = 0;
    cr[4] = selector;
    cr[6] = 0;
    for (uint32_t i = 0; i < 100000u && !(*hirq & 1u); i++) {
    }
}

static __attribute__((noinline)) uint32_t cd_selector_reset_has_two_phases(void)
{
    volatile uint16_t *hirq = (volatile uint16_t *)0x25890008;
    volatile uint16_t *cr = (volatile uint16_t *)0x25890018;

    cd_test_command(0x3000, 0x0200);
    *hirq = 0xFFBF;
    cd_test_command(0x48FC, 0);
    cd_test_command(0x3100, 0);
    const uint32_t previous = cr[4] == 0x0200u && (*hirq & 0x40u) == 0;

    for (uint32_t i = 0; i < 100000u; i++) {
        if (*hirq & 0x40u) {
            cd_test_command(0x3100, 0);
            return previous && cr[4] == 0xFF00u;
        }
    }
    return 0;
}

static __attribute__((noinline)) uint32_t cd_session_leadout_matches_toc(void)
{
    volatile uint16_t *cr = (volatile uint16_t *)0x25890018;
    volatile uint16_t *data = (volatile uint16_t *)0x25890000;

    cd_test_command(0x0200, 0);
    if (cr[2] != 204) {
        return 0;
    }
    for (unsigned i = 0; i < 202; i++) {
        (void)*data;
    }
    const uint16_t toc_high = *data;
    const uint16_t toc_low = *data;
    cd_test_command(0x0600, 0);
    cd_test_command(0x0300, 0);
    return (toc_high & 0xFFu) == (cr[4] & 0xFFu) && toc_low != 0 &&
           toc_low == cr[6] && (cr[4] >> 8) == 1;
}

static uint32_t check_interrupt_mask_services(void)
{
    void (*set_mask)(uint32_t) = (void (*)(uint32_t))BIOS_FN(0x06000340);
    void (*change_mask)(uint32_t, uint32_t) = (void (*)(uint32_t, uint32_t))BIOS_FN(0x06000344);
    volatile uint32_t *status = (volatile uint32_t *)0x25FE00A4;
    uint32_t sr;
    __asm__ volatile("stc sr, %0" : "=r"(sr));

    uint32_t passed = 0;
    for (unsigned test = 0; test < 2; ++test) {
        __asm__ volatile("ldc %0, sr" : : "r"(sr | 0xF0) : "memory");
        set_mask(0xBFFF);
        *status = ~1u;
        while ((*status & 1u) == 0) {
        }
        const uint32_t before = RESULTS[0];
        if (test == 0) {
            set_mask(0xBFFE);
        } else {
            change_mask(~1u, 0);
        }
        __asm__ volatile("ldc %0, sr" : : "r"(sr & ~0xF0u) : "memory");
        for (unsigned i = 0; i < 32; ++i) {
            __asm__ volatile("nop");
        }
        if (RESULTS[0] == before) {
            passed |= 1u << test;
        }
    }
    __asm__ volatile("ldc %0, sr" : : "r"(sr) : "memory");
    return passed;
}

static void priority_timer(void)
{
    ++RESULTS[30];
}

static uint32_t higher_priority_interrupt_replaces_pending(void)
{
    volatile uint32_t *const status = (volatile uint32_t *)0x25FE00A4;
    volatile uint32_t *const mask = (volatile uint32_t *)0x25FE00A0;
    volatile uint32_t *const timer_compare = (volatile uint32_t *)0x25FE0090;
    volatile uint32_t *const timer_enable = (volatile uint32_t *)0x25FE0098;
    uint32_t sr;
    __asm__ volatile("stc sr, %0" : "=r"(sr));
    __asm__ volatile("ldc %0, sr" : : "r"(sr | 0xF0) : "memory");

    *mask = 0xBFFF;
    *timer_enable = 0;
    *status = 0;
    while ((*status & 2u) == 0) {
    }
    *timer_compare = 0;
    *status = 0;
    *timer_enable = 1;
    ((void (*)(uint32_t, fn_t))BIOS_FN(0x06000300))(0x43, priority_timer);
    *mask = 0xBFF6; /* VBlank-IN and timer 0 */
    while ((*status & 1u) == 0) {
    }
    *mask = 0xBFF7; /* Withdraw VBlank-IN while the timer remains pending. */
    __asm__ volatile("ldc %0, sr" : : "r"((sr & ~0xF0u) | 0xE0u) : "memory");
    for (unsigned i = 0; i < 32; ++i) {
        __asm__ volatile("nop");
    }
    __asm__ volatile("ldc %0, sr" : : "r"(sr | 0xF0u) : "memory");
    const uint32_t lowerPriorityBlocked = RESULTS[30] == 0;
    *mask = 0xBFF6;
    const uint32_t before = RESULTS[0];
    __asm__ volatile("ldc %0, sr" : : "r"((sr & ~0xF0u) | 0xE0u) : "memory");
    for (unsigned i = 0; i < 32; ++i) {
        __asm__ volatile("nop");
    }
    __asm__ volatile("ldc %0, sr" : : "r"(sr | 0xF0u) : "memory");
    const uint32_t passed = (RESULTS[0] != before) | (lowerPriorityBlocked << 1);
    *mask = 0xBFFF;
    *timer_enable = 0;
    *status = 0;
    __asm__ volatile("ldc %0, sr" : : "r"(sr) : "memory");
    return passed;
}

void start(void)
{
    RESULTS[37] = *(volatile uint32_t *)0x25A00404u;
    RESULTS[8] = *(volatile uint16_t *)0x25890008 & 0x0020;

    semaphore_test();
    RESULTS[16] = vector_defaults();
    RESULTS[19] = read_pad_without_setting_sf();
    RESULTS[26] = intback_status_timing();
    RESULTS[20] = *(volatile uint16_t *)0x20000000;
    RESULTS[23] = cd_session_leadout_matches_toc();
    RESULTS[38] = cd_selector_reset_has_two_phases();

#ifndef TEST_CLOCK
#define TEST_CLOCK 1
#endif
#ifndef TEST_SLAVE
#define TEST_SLAVE 1
#endif
    /* Calls through a low-ROM pointer and an unused BIOS RAM slot land in
     * the firmware's traps, which record them and return 0. */
    RESULTS[6] = ((uint32_t (*)(uint32_t, uint32_t)) * (volatile uint32_t *)0x000005E4)(0x11, 0x22);
    RESULTS[7] = ((uint32_t (*)(uint32_t, uint32_t)) * (volatile uint32_t *)0x06000360)(0x33, 0x44);
    bup_test();
    {
        volatile uint16_t *image = *(volatile uint16_t **)0x06000260;
        image[0x11E / 2] = 0x1234;
        RESULTS[13] = image[0x11E / 2];
    }

    if (TEST_CLOCK) {
        volatile uint32_t *const status = (volatile uint32_t *)0x25FE00A4;
        *(volatile uint32_t *)0x25FE0090 = 1; /* Timer 0 compare */
        *(volatile uint32_t *)0x25FE0094 = 16; /* Timer 1 reload */
        *(volatile uint32_t *)0x25FE0098 = 1; /* Enable both timers */
        while ((*status & 0x18u) != 0x18u) {
        }
        ((void (*)(uint32_t))BIOS_FN(0x06000340))(0xBFFE);
        volatile uint32_t *soundScratch = (volatile uint32_t *)0x25A00FFCu;
        *soundScratch = 0x4A415A5Au;
        ((void (*)(uint32_t))BIOS_FN(0x06000320))(1); /* SYS_CHGSYSCK: 352 */
        RESULTS[39] = *soundScratch == 0x4A415A5Au;
        RESULTS[3] = *(volatile uint32_t *)0x26000324;
        RESULTS[22] = *(volatile uint32_t *)0x25FE00A0;
        RESULTS[32] = (*status & 2u) != 0;
        *status = 0;
        while ((*status & 2u) == 0) {
        }
        *status = 0;
        while ((*status & 1u) == 0) {
        }
        RESULTS[31] = (*status & 0x18u) == 0;
    }

    volatile fn_t *scu_handlers = (volatile fn_t *)0x26000A00;
    ((void (*)(uint32_t, fn_t))BIOS_FN(0x06000300))(0x40, vblank); /* SYS_SETUINT */
    RESULTS[24] = scu_handlers[0] == vblank;
    scu_handlers[0] = direct_vblank;
    if (((fn_t (*)(uint32_t))BIOS_FN(0x06000304))(0x40) == direct_vblank) {
        RESULTS[24] |= 2;
    }
    void (*set_vector)(uint32_t, fn_t) = (void (*)(uint32_t, fn_t))BIOS_FN(0x06000310);
    fn_t (*get_vector)(uint32_t) = (fn_t (*)(uint32_t))BIOS_FN(0x06000314);
    set_vector(0x43, vblank);
    ((void (*)(uint32_t, fn_t))BIOS_FN(0x06000300))(0x43, direct_vblank);
    RESULTS[27] = get_vector(0x43) == vblank;
    set_vector(0x43, 0);
    const fn_t master_scu_vector = get_vector(0x4B);
    __asm__ volatile("ldc %0, vbr" : : "r"(0x06008000u) : "memory");
    set_vector(0x4B, 0);
    RESULTS[33] = get_vector(0x4B) == master_scu_vector;
    __asm__ volatile("ldc %0, vbr" : : "r"(0x06000000u) : "memory");
    RESULTS[28] = check_interrupt_mask_services();
    RESULTS[29] = higher_priority_interrupt_replaces_pending();
    ((void (*)(uint32_t))BIOS_FN(0x06000340))(0xBFFE);              /* SYS_SETSCUIM */

    if (TEST_SLAVE) {
        /* The FRT can already have a handler when SSHON uses the 0x94 entry. */
        *(volatile fn_t *)0x26000590 = direct_slave;
        set_vector(0x94, slave_entry);
        smpc(0x02);                                                     /* SSHON */
        while (RESULTS[2] != 0x5A7E0001) {
        }
        smpc(0x03); /* SSHOFF */
        *(volatile uint32_t *)0x26000C84 = 0x01010101u; /* Title repurposes work RAM. */
        set_vector(0x94, 0);
        smpc(0x02); /* With no 0x94 entry, boot the direct slave vector. */
    }

    __asm__ volatile("ldc %0, sr" : : "r"(0u)); /* interrupts on */
    for (;;) {
        RESULTS[1] = 0x600DF00D;
    }
}
