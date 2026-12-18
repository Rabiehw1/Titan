/* Titan's clean-room Saturn firmware: start-up and disc boot.
 *
 * Boot order (docs/titan-firmware.md, "Source log"): set up the BIOS
 * services, initialize video, ask the drive to authenticate the disc and
 * accept only an original Saturn disc, load the initial program (IP) from
 * the system area to 0x06002000, load the first file of the root directory
 * to its 1st read address, then start the IP's code on the IP's stack.
 * Security data on the disc is never checked, copied or created here.
 */
#include "cd.h"
#include "debug.h"
#include "screen.h"
#include "titan.h"

extern uint8_t __data_load[], __data_start[], __data_end[], __bss_start[], __bss_end[];
extern void titan_reset(void);
extern void titan_jump(uint32_t sp, uint32_t pc) __attribute__((noreturn));

#define VAR_STACK_M (*(volatile uint32_t *)UNCACHED(TITAN_VARS + 0))
#define VAR_STACK_S (*(volatile uint32_t *)UNCACHED(TITAN_VARS + 4))
#define VAR_STACK_S_CHECK (*(volatile uint32_t *)UNCACHED(TITAN_VARS + 12))

static void set_slave_stack(uint32_t sp)
{
    VAR_STACK_S = sp;
    VAR_STACK_S_CHECK = ~sp;
}

static uint32_t get_slave_stack(void)
{
    /* Retail software can reuse the firmware's work RAM after boot. */
    const uint32_t sp = VAR_STACK_S;
    return sp == ~VAR_STACK_S_CHECK ? sp : TITAN_SLAVE_STACK_TOP;
}

/* Scratch space for directory sectors, in low work RAM (free at boot). */
#define SCRATCH ((uint8_t *)UNCACHED(LWRAM_BASE))

/* System ID fields (Titan's saturn_header.cpp; libyaul ip.h). */
#define SYSID_HARDWARE  0x00
#define SYSID_IP_SIZE   0xE0
/* Stack-M: 0xE8 per SegaRetro's header table and Titan's header parser;
 * libyaul's homebrew IP writes it at 0xE4, so that is the fallback. */
#define SYSID_STACK_M   0xE8
#define SYSID_STACK_M_ALT 0xE4
#define SYSID_STACK_S   0xEC
#define SYSID_1ST_ADDR  0xF0
#define SYSID_1ST_SIZE  0xF4

static const char saturn_id[16] = {'S', 'E', 'G', 'A', ' ', 'S', 'E', 'G',
                                   'A', 'S', 'A', 'T', 'U', 'R', 'N', ' '};

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static int showing_error;

static void status(const char *line1, const char *line2)
{
    showing_error = 1;
    screen_text_centered(56, 6, COLOR_ACCENT, "TITAN");
    screen_text_centered(110, 1, COLOR_DIM, "SATURN FIRMWARE");
    screen_clear_rows(140, 40);
    screen_text_centered(144, 2, COLOR_TEXT, line1);
    if (line2) {
        screen_text_centered(164, 1, COLOR_DIM, line2);
    }
    log_line(line1);
}

static void wait_frames(uint32_t n)
{
    /* About n frames of busy waiting; only used between disc retries. */
    for (volatile uint32_t i = 0; i < n * 20000u; i++) {
    }
}

/* Finds the first file in the root directory (ISO 9660). */
static int first_file(uint32_t *lba, uint32_t *size)
{
    if (cd_read(16, 1, SCRATCH)) {
        return -1;
    }
    if (SCRATCH[0] != 1 || memcmp(SCRATCH + 1, "CD001", 5) != 0) {
        log_line("no ISO 9660 volume");
        return -1;
    }
    const uint8_t *root = SCRATCH + 156;
    const uint32_t dir_lba = be32(root + 6);
    uint32_t dir_size = be32(root + 14);
    if (dir_size > 16 * CD_SECTOR_SIZE) {
        dir_size = 16 * CD_SECTOR_SIZE;
    }
    const uint32_t sectors = (dir_size + CD_SECTOR_SIZE - 1) / CD_SECTOR_SIZE;
    if (cd_read(dir_lba, sectors, SCRATCH)) {
        return -1;
    }
    uint32_t pos = 0;
    while (pos < sectors * CD_SECTOR_SIZE) {
        const uint8_t *rec = SCRATCH + pos;
        if (rec[0] == 0) {
            /* Records don't cross sectors: skip to the next one. */
            pos = (pos / CD_SECTOR_SIZE + 1) * CD_SECTOR_SIZE;
            continue;
        }
        const uint8_t flags = rec[25];
        const uint8_t name_len = rec[32];
        const int is_dot = name_len == 1 && (rec[33] == 0 || rec[33] == 1);
        if (!is_dot && !(flags & 0x02)) {
            *lba = be32(rec + 6);
            *size = be32(rec + 14);
            return 0;
        }
        pos += rec[0];
    }
    log_line("root directory has no files");
    return -1;
}

static int load_file(uint32_t lba, uint32_t size, uint32_t address)
{
    const uint32_t whole = size / CD_SECTOR_SIZE;
    const uint32_t rest = size % CD_SECTOR_SIZE;
    if (whole && cd_read(lba, whole, (void *)address)) {
        return -1;
    }
    if (rest) {
        return cd_read_partial(lba + whole, (void *)(address + whole * CD_SECTOR_SIZE), rest);
    }
    return 0;
}

static int address_ok(uint32_t address, uint32_t size)
{
    const uint32_t a = address & 0x0FFFFFFFu; /* ignore cache-through bit */
    const uint32_t end = a + size;
    if (a >= IP_ADDRESS && end <= 0x06100000u && end >= a) {
        return 1;
    }
    return a >= LWRAM_BASE && end <= 0x00300000u && end >= a;
}

static void boot_disc(void)
{
    for (;;) {
        /* Clear diagnostics on retry. Power On must only hold a game
         * picture or an actionable error, never a progress screen. */
        if (showing_error) {
            screen_clear_rows(56, 124);
            showing_error = 0;
        }
        log_line("READING DISC");
        if (cd_init()) {
            status("CD DRIVE NOT RESPONDING", 0);
            wait_frames(120);
            continue;
        }
        /* Wait for the drive to finish starting up (status 0 = busy). */
        int drive = cd_status();
        for (uint32_t i = 0; i < 4000 && drive == 0x00; i++) {
            drive = cd_status();
        }
        log_value("drive status", (uint32_t)drive);
        if (drive == 0x06 || drive == 0x07 || drive < 0) {
            status("INSERT A SATURN DISC", 0);
            wait_frames(120);
            continue;
        }

        const int auth = cd_authenticate();
        log_value("disc authentication", (uint32_t)auth);
        if (auth != CD_AUTH_SATURN) {
            status(auth == CD_AUTH_AUDIO ? "AUDIO CD" : "NOT A SATURN GAME DISC",
                   auth == CD_AUTH_AUDIO ? "THE CD PLAYER ISN'T READY YET" : 0);
            wait_frames(240);
            continue;
        }

        uint8_t *ip = (uint8_t *)UNCACHED(IP_ADDRESS);
        if (cd_read(0, 16, ip)) {
            status("COULDN'T READ THE DISC", 0);
            wait_frames(120);
            continue;
        }
        if (memcmp(ip + SYSID_HARDWARE, saturn_id, 16) != 0) {
            status("NOT A SATURN GAME DISC", 0);
            wait_frames(240);
            continue;
        }
        const uint32_t ip_size = be32(ip + SYSID_IP_SIZE);
        const uint32_t first_addr = be32(ip + SYSID_1ST_ADDR);
        log_value("ip size", ip_size);
        log_value("1st read address", first_addr);
        /* Some retail discs leave the optional size field unset. The full
         * initial-program window has already been read from the disc. */
        if (ip_size != 0 && (ip_size < 0x100 || ip_size > IP_MAX_SIZE)) {
            status("THE DISC'S BOOT HEADER IS INVALID", 0);
            wait_frames(240);
            continue;
        }

        uint32_t lba, size;
        if (first_file(&lba, &size)) {
            status("THE DISC HAS NO PROGRAM", 0);
            wait_frames(240);
            continue;
        }
        log_value("1st read file sector", lba);
        log_value("1st read file size", size);
        if (!address_ok(first_addr, size)) {
            status("THE PROGRAM DOESN'T FIT IN MEMORY", 0);
            wait_frames(240);
            continue;
        }

        log_line("STARTING");
        if (load_file(lba, size, first_addr | 0x20000000u)) {
            status("COULDN'T READ THE PROGRAM", 0);
            wait_frames(120);
            continue;
        }

        uint32_t stack_m = be32(ip + SYSID_STACK_M);
        if (stack_m == 0) {
            stack_m = be32(ip + SYSID_STACK_M_ALT);
        }
        const uint32_t stack_s = be32(ip + SYSID_STACK_S);
        VAR_STACK_M = stack_m ? stack_m : TITAN_STACK_TOP;
        set_slave_stack(stack_s ? stack_s : TITAN_SLAVE_STACK_TOP);
        log_value("start", IP_ADDRESS + 0x100);
        log_enable(0);
        cd_handoff();

        /* Hand over with interrupts off and every SCU source masked; the
         * program sets up its own. */
        sr_set(0xF0);

        /* Initialize the SMPC status before the game's first INTBACK.
         * SETSMEM marks the saved data valid. Read it first so existing
         * persistent settings survive the handoff. */
        REG8(SMPC_IREG(0)) = 1;
        REG8(SMPC_IREG(1)) = 0;
        REG8(SMPC_IREG(2)) = 0xF0;
        smpc_command(SMPC_INTBACK);
        for (unsigned i = 0; i < 4; ++i) {
            REG8(SMPC_IREG(i)) = REG8(SMPC_OREG(12 + i));
        }
        smpc_command(SMPC_SETSMEM);
        smpc_command(SMPC_RESENAB);
        REG32(SCU_IST) = ~(1u << 7); /* clear the status request's SMPC interrupt */
        /* Some titles load their own sound code and use the standard PCM
         * mailbox pointer already established by the IPL. See the Sega
         * Sound Driver 2.10 system interface documentation. */
        REG32(SOUND_HOST_INTERFACE_PTR) = SOUND_HOST_INTERFACE_OFFSET;
        titan_jump(VAR_STACK_M, IP_ADDRESS + 0x100);
    }
}

void titan_main(void)
{
    memcpy(__data_start, __data_load, (unsigned)(__data_end - __data_start));
    memset(__bss_start, 0, (unsigned)(__bss_end - __bss_start));

    log_enable(1);
    log_line("Titan firmware");
    VAR_STACK_M = TITAN_STACK_TOP;
    set_slave_stack(TITAN_SLAVE_STACK_TOP);
    titan_services_init();
    smpc_command(SMPC_SSHOFF);

    screen_init();
    boot_disc();
}

/* The legacy SSHON entry is independent of the slave FRT interrupt vector.
 * If there is no 0x94 entry, use the initial FRT entry convention. */
void titan_slave_main(void)
{
    titan_cpu_interrupts_init();
    for (;;) {
        uint32_t entry = REG32(UNCACHED(BIOS_SLAVE_ENTRY));
        if (entry != 0 && entry != BIOS_DEFAULT_HDLR) {
            /* A legacy entry may idle until the master signals the FRT. */
            (void)REG8(SH2_FRT_FTCSR);
            REG8(SH2_FRT_FTCSR) = 0;
            REG8(SH2_FRT_TIER) = 0x80;
            sr_set(0xE0);
            titan_jump(get_slave_stack(), entry);
        }
        entry = REG32(UNCACHED(BIOS_SLAVE_VECTOR));
        if (entry != 0 && entry != BIOS_DEFAULT_HDLR) {
            titan_jump(get_slave_stack(), entry);
        }
    }
}

void titan_reboot(void)
{
    sr_set(0xF0);
    titan_reset();
}
