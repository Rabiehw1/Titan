/* Titan's clean-room Saturn firmware: the services games call through the
 * BIOS interface area (titan.h). Written from the interface as libyaul's
 * BIOS calls use it and from Titan's emulation of the hardware; the
 * implementation (dispatch stubs, handler table, default priorities) is
 * Titan's own design.
 */
#include "titan.h"
#include "cd.h"
#include "debug.h"
#include "bup.h"

#define VECTORS_MASTER ((volatile uint32_t *)VEC_MASTER)
#define VECTORS_SLAVE  ((volatile uint32_t *)VEC_SLAVE)
#define SCU_HANDLERS   ((volatile uint32_t *)UNCACHED(BIOS_SCU_HANDLERS))
#define PRIORITIES     ((volatile uint32_t *)BIOS_PRIORITY_TABLE)

typedef void (*handler_t)(void);

extern const uint8_t titan_ram_trap_stubs[];

/* Trap records (start.S): a count at 0x06000D00, then up to 15 entries of
 * (entry address, caller, first argument, second argument). Repeats of the
 * same address and caller are recorded once. Titan's titan.log lists them. */
#define TRAP_COUNT ((volatile uint32_t *)UNCACHED(0x06000D00u))
#define TRAP_LIST  ((volatile uint32_t *)UNCACHED(0x06000D04u))
#define TRAP_CAPACITY 15u /* records end below the slave stack at 0x06000E00 */

void titan_trap_record(uint32_t address, uint32_t caller, uint32_t arg0, uint32_t arg1)
{
    const uint32_t n = *TRAP_COUNT;
    for (uint32_t i = 0; i < n && i < TRAP_CAPACITY; i++) {
        if (TRAP_LIST[i * 4] == address && TRAP_LIST[i * 4 + 1] == caller) {
            return;
        }
    }
    if (n >= TRAP_CAPACITY) {
        return;
    }
    TRAP_LIST[n * 4 + 0] = address;
    TRAP_LIST[n * 4 + 1] = caller;
    TRAP_LIST[n * 4 + 2] = arg0;
    TRAP_LIST[n * 4 + 3] = arg1;
    *TRAP_COUNT = n + 1;
}

/* SCU interrupt levels (Titan's SCU emulation, scu.cpp): internal sources
 * 0-15 at 0x40-0x4F, external A-bus sources 0-15 at 0x50-0x5F. */
static const uint8_t internal_levels[16] = {15, 14, 13, 12, 11, 10, 9, 8, 8, 6, 6, 5, 3, 2, 0, 0};
static const uint8_t external_levels[16] = {7, 7, 7, 7, 4, 4, 4, 4, 1, 1, 1, 1, 1, 1, 1, 1};

static uint32_t level_of(unsigned index)
{
    return index < 16 ? internal_levels[index] : external_levels[index - 16];
}

/* Default priority entry: while a handler runs, the CPU accepts only higher
 * levels (SR) and the SCU masks every source at the same or a lower level.
 * The low half is sign-extended, so bit 15 (A-bus) covers the external
 * sources. */
static uint32_t default_priority(unsigned index)
{
    const uint32_t level = level_of(index);
    uint32_t mask = 0;
    for (unsigned i = 0; i < 14; i++) {
        if (internal_levels[i] <= level) {
            mask |= 1u << i;
        }
    }
    if (level >= 1) {
        mask |= 0x8000u; /* A-bus */
    }
    return ((level << 4) << 16) | mask;
}

static uint32_t scu_index(uint32_t vector)
{
    return vector - 0x40;
}

/* SYS_SETUINT: register a function for an SCU interrupt (0x40-0x5F).
 * Handlers are plain functions; the stub saves registers and returns with
 * rte. 0 means no handler. */
static void sys_setuint(uint32_t vector, handler_t handler)
{
    if (vector < 0x40 || vector > 0x5F) {
        return;
    }
    const uint32_t i = scu_index(vector);
    SCU_HANDLERS[i] = (uint32_t)handler == BIOS_DEFAULT_HDLR ? 0 : (uint32_t)handler;
}

static handler_t sys_getuint(uint32_t vector)
{
    if (vector < 0x40 || vector > 0x5F) {
        return (handler_t)BIOS_DEFAULT_HDLR;
    }
    const uint32_t h = SCU_HANDLERS[scu_index(vector)];
    return (handler_t)(h ? h : BIOS_DEFAULT_HDLR);
}

/* Ordinary vector numbers use the calling CPU's vector base. The 0x100
 * offset also lets the master install handlers in the slave table. */
static volatile uint32_t *interrupt_vectors(uint32_t vector)
{
    uint32_t vbr;
    __asm__ volatile("stc vbr, %0" : "=r"(vbr));
    return vector >= 0x100 ? VECTORS_SLAVE : (volatile uint32_t *)vbr;
}

/* SYS_SETSINT handlers return with rte. Passing 0 restores the default. */
static void sys_setsint(uint32_t vector, handler_t handler)
{
    if (vector >= 0x200) {
        return;
    }
    volatile uint32_t *table = interrupt_vectors(vector);
    uint32_t value = handler ? (uint32_t)handler : BIOS_DEFAULT_HDLR;
    /* Restore the SCU dispatcher even when the master has relocated VBR.
     * The slave uses different interrupt sources for these vector numbers. */
    if (!handler && vector >= 0x40 && vector <= 0x5F && (REG16(SH2_BCR1) & 0x8000u) == 0) {
        value = titan_scu_stubs[scu_index(vector)];
    }
    table[vector & 0xFF] = value;
}

static handler_t sys_getsint(uint32_t vector)
{
    return (handler_t)interrupt_vectors(vector)[vector & 0xFF];
}

static uint32_t sys_tassem(uint32_t index)
{
    const uintptr_t address = UNCACHED(BIOS_SEMAPHORES + index);
    uint32_t acquired;
    /* Both SH-2s operate on the same uncached byte with the hardware TAS. */
    __asm__ volatile("tas.b @%1\n\tmovt %0" : "=r"(acquired) : "r"(address) : "t", "memory");
    return acquired;
}

static void sys_clrsem(uint32_t index)
{
    REG8(UNCACHED(BIOS_SEMAPHORES + index)) = 0;
}

static void apply_scu_mask(uint32_t mask, uint32_t status_mask)
{
    // Discard stale requests before unmasking their sources on IRL.
    if ((mask & 0x8000u) == 0) {
        REG32(SCU_IST) = status_mask & 0xFFFFu;
        REG32(SCU_AIACK) = 1;
    } else {
        REG32(SCU_IST) = status_mask;
    }
    REG32(BIOS_SCUIM) = mask;
    REG32(SCU_IMS) = mask;
}

static void sys_setscuim(uint32_t mask)
{
    /* SCU interrupt services operate on the master SH-2's interrupt line. */
    if ((REG16(SH2_BCR1) & 0x8000u) != 0) {
        return;
    }
    const uint32_t sr = sr_get();
    sr_set(sr | 0xF0);
    apply_scu_mask(mask, mask);
    sr_set(sr);
}

static void sys_chgscuim(uint32_t and_mask, uint32_t or_mask)
{
    /* SCU interrupt services operate on the master SH-2's interrupt line. */
    if ((REG16(SH2_BCR1) & 0x8000u) != 0) {
        return;
    }
    const uint32_t sr = sr_get();
    sr_set(sr | 0xF0);
    apply_scu_mask((REG32(BIOS_SCUIM) & and_mask) | or_mask, and_mask | or_mask);
    sr_set(sr);
}

/* SYS_CHGUIPR: replace the SCU priority table (32 entries). */
static void sys_chguipr(const uint32_t *table)
{
    for (unsigned i = 0; i < 32; i++) {
        PRIORITIES[i] = table[i];
    }
}

/* SYS_CHGSYSCK: 0 = 320 mode (26 MHz), 1 = 352 mode (28 MHz). */
static void sys_chgsysck(uint32_t mode)
{
    const uint32_t sr = sr_get();
    sr_set(sr | 0xF0);
    smpc_command(SMPC_SSHOFF);
    smpc_command(mode ? SMPC_CKCHG352 : SMPC_CKCHG320);
    /* The clock reset clears SCU status. Let the new scanout reach the first
     * VBlank-out edge before returning control to the application. */
    while ((REG32(SCU_IST) & (1u << 1)) == 0) {
    }
    REG32(BIOS_SYSCK) = mode ? 1 : 0;
    /* Clock changes reset the SCU. Restore the application's mask before
     * lowering the SH-2 interrupt level. */
    REG32(SCU_IMS) = REG32(BIOS_SCUIM);
    sr_set(sr);
}

/* The audio CD player isn't written yet. Programs also call this entry to
 * leave to the BIOS (a boot that gives up). Record the caller in the trap
 * records, then restart the firmware. */
static void sys_cd_player(void)
{
    titan_trap_record(BIOS_CD_PLAYER, (uint32_t)__builtin_return_address(0), 0, 0);
    REG32(UNCACHED(TITAN_VARS + 8)) = 0x52455354u; /* "REST": keep the records */
    titan_reboot();
}

handler_t titan_scu_prepare(uint32_t index, volatile uint32_t *saved_mask)
{
    const uint32_t priority = PRIORITIES[index];
    const int32_t during = (int16_t)(priority & 0xFFFF);
    const handler_t handler = (handler_t)SCU_HANDLERS[index];
    const uint32_t saved = REG32(BIOS_SCUIM);
    const uint32_t active = saved | (uint32_t)during;

    *saved_mask = saved;
    REG32(BIOS_SCUIM) = active;
    REG32(SCU_IMS) = active;
    sr_set((priority >> 16) & 0xF0);
    return handler;
}

void titan_scu_finish(uint32_t saved_mask)
{
    sr_set(0xF0);
    REG32(BIOS_SCUIM) = saved_mask;
    REG32(SCU_IMS) = saved_mask;
}
void smpc_command(uint8_t command)
{
    while (REG8(SMPC_SF) & 1) {
    }
    REG8(SMPC_SF) = 1;
    REG8(SMPC_COMREG) = command;
    while (REG8(SMPC_SF) & 1) {
    }
}

void titan_cpu_interrupts_init(void)
{
    /* Use SCU vectors and the Saturn boot ROM's documented SH-2 vector
     * assignments. The CPU registers are local to each SH-2. */
    REG16(SH2_ICR) = 0x0001;
    REG16(SH2_VCRA) = 0x6061;
    REG16(SH2_VCRB) = 0x6263;
    REG16(SH2_VCRC) = 0x6465;
    REG16(SH2_VCRD) = 0x6600;
    REG16(SH2_VCRWDT) = 0x6869;
    REG32(SH2_VCRDMA1) = 0x6C;
    REG32(SH2_VCRDMA0) = 0x6D;
    REG32(SH2_VCRDIV) = 0x6E;
    REG16(SH2_IPRB) = 0x0F00; /* FRT priority 15 for inter-CPU signalling */
}

void titan_services_init(void)
{
    titan_cpu_interrupts_init();

    /* The "do nothing" handler lives at a fixed address programs use. */
    memcpy((void *)BIOS_DEFAULT_HDLR, (const void *)titan_default_handler, 4);

    /* Every CPU vector starts at the default handler. The faults that mean a
     * crashed program (illegal instruction 4, illegal slot 6, CPU and DMA
     * address errors 9 and 10) stop instead of looping through rte. NMI (11)
     * returns: the SMPC raises it during a clock change. */
    static const uint8_t faults[] = {4, 6, 9, 10};
    for (unsigned v = 0; v < 128; v++) {
        VECTORS_MASTER[v] = BIOS_DEFAULT_HDLR;
        VECTORS_SLAVE[v] = BIOS_DEFAULT_HDLR;
    }
    for (unsigned i = 0; i < sizeof faults; i++) {
        VECTORS_MASTER[faults[i]] = (uint32_t)titan_halt_handler;
        VECTORS_SLAVE[faults[i]] = (uint32_t)titan_halt_handler;
    }
    for (unsigned i = 0; i < 32; i++) {
        SCU_HANDLERS[i] = 0;
        PRIORITIES[i] = default_priority(i);
        VECTORS_MASTER[0x40 + i] = titan_scu_stubs[i];
    }

    /* The BIOS RAM pointer slots the firmware doesn't fill (vectors
     * 0x80-0xFF) point to traps, so a program calling one shows up in the
     * trap records. Left as data: the power-persistent bytes (0x210-0x22F),
     * the VDP2 image pointer (0x260) and the slave entry (0x250); the
     * services set below replace theirs. */
    /* Keep the records across a restart from the CD player entry, so the
     * boot that gave up stays visible; clear them on a fresh start. */
    if (REG32(UNCACHED(TITAN_VARS + 8)) != 0x52455354u) {
        *TRAP_COUNT = 0;
    }
    REG32(UNCACHED(TITAN_VARS + 8)) = 0;
    for (unsigned v = 0x80; v < 0x100; v++) {
        const uint32_t addr = VEC_MASTER + v * 4;
        if ((addr >= BIOS_PERSISTENT && addr < BIOS_PERSISTENT + 0x20) || addr == BIOS_SLAVE_ENTRY ||
            addr == BIOS_VDP2_IMAGE) {
            continue;
        }
        VECTORS_MASTER[v] = (uint32_t)(titan_ram_trap_stubs + (v - 0x80) * 4);
    }

    REG32(BIOS_SLAVE_ENTRY) = 0;
    /* 0x06000260 points to a RAM buffer for a VDP2 register image: the
     * disc's boot code fills it and copies it to VDP2 every V-blank to show
     * the licence screen. */
    for (unsigned i = 0; i < TITAN_VDP2_IMAGE_SIZE / 4; i++) {
        REG32(TITAN_VDP2_IMAGE + i * 4) = 0;
    }
    REG32(BIOS_VDP2_IMAGE) = TITAN_VDP2_IMAGE;
    REG32(BIOS_CD_PLAYER) = (uint32_t)sys_cd_player;
    REG32(BIOS_CDINIT1) = (uint32_t)cd_init_legacy_start;
    REG32(BIOS_CDINIT2) = (uint32_t)cd_init_legacy_finish;
    REG32(BIOS_CHGUIPR) = (uint32_t)sys_chguipr;
    titan_bup_setup();
    REG32(BIOS_SETUINT) = (uint32_t)sys_setuint;
    REG32(BIOS_GETUINT) = (uint32_t)sys_getuint;
    REG32(BIOS_SETSINT) = (uint32_t)sys_setsint;
    REG32(BIOS_GETSINT) = (uint32_t)sys_getsint;
    REG32(BIOS_CHGSYSCK) = (uint32_t)sys_chgsysck;
    REG32(BIOS_SYSCK) = 0;
    REG32(BIOS_TASSEM) = (uint32_t)sys_tassem;
    REG32(BIOS_CLRSEM) = (uint32_t)sys_clrsem;
    REG32(BIOS_SETSCUIM) = (uint32_t)sys_setscuim;
    REG32(BIOS_CHGSCUIM) = (uint32_t)sys_chgscuim;
    sys_setscuim(SCU_MASK_ALL);
    REG32(SCU_IST) = 0;

    for (unsigned i = 0; i < BIOS_SEMAPHORE_COUNT; i++) {
        REG8(UNCACHED(BIOS_SEMAPHORES + i)) = 0;
    }
    log_line("services ready");
}
