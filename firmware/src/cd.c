#include "cd.h"
#include "debug.h"
#include "titan.h"

/* HIRQ bits (libyaul cd-block-internal.h). */
#define HIRQ_CMOK 0x0001
#define HIRQ_DRDY 0x0002
#define HIRQ_EHST 0x0080
#define HIRQ_ESEL 0x0040
#define HIRQ_EFLS 0x0200
#define HIRQ_DCHG 0x0020

#define TIMEOUT 0x400000u

struct cd_reply {
    uint16_t cr[4];
};

static int wait_hirq(uint16_t bits)
{
    for (uint32_t i = 0; i < TIMEOUT; i++) {
        if (REG16(CDB_HIRQ) & bits) {
            return 0;
        }
    }
    return -1;
}

/* Issues a command; `clear` lists HIRQ bits to clear first (they then mark
 * the command's completion). Returns the status byte, or -1. */
static int command(uint16_t cr1, uint16_t cr2, uint16_t cr3, uint16_t cr4, uint16_t clear,
                   struct cd_reply *reply)
{
    if (wait_hirq(HIRQ_CMOK)) {
        return -1;
    }
    /* Writing 0 to a HIRQ bit clears it; 1 leaves it. */
    REG16(CDB_HIRQ) = (uint16_t)~(HIRQ_CMOK | clear);
    REG16(CDB_CR1) = cr1;
    REG16(CDB_CR2) = cr2;
    REG16(CDB_CR3) = cr3;
    REG16(CDB_CR4) = cr4;
    if (wait_hirq(HIRQ_CMOK)) {
        return -1;
    }
    struct cd_reply r;
    r.cr[0] = REG16(CDB_CR1);
    r.cr[1] = REG16(CDB_CR2);
    r.cr[2] = REG16(CDB_CR3);
    r.cr[3] = REG16(CDB_CR4);
    if (reply) {
        *reply = r;
    }
    return r.cr[0] >> 8;
}

int cd_status(void)
{
    struct cd_reply r;
    const int status = command(0x0000, 0, 0, 0, 0, &r);
    return status < 0 ? -1 : (status & 0x0F);
}

int cd_init(void)
{
    if (wait_hirq(HIRQ_CMOK)) {
        log_line("cd: no response");
        return -1;
    }
    command(0x7500, 0, 0, 0, HIRQ_EFLS, 0);       /* abort file operations */
    command(0x0400, 0x0000, 0, 0x0001, 0, 0);      /* initialize CD system */
    command(0x0600, 0, 0, 0, 0, 0);                /* end data transfer */
    command(0x48FC, 0, 0, 0, HIRQ_ESEL, 0);        /* reset all selectors */
    if (wait_hirq(HIRQ_ESEL)) {
        log_line("cd: selector reset timed out");
        return -1;
    }
    return 0;
}

static int authenticate_start(void)
{
    return command(0xE000, 0, 0, 0, HIRQ_EFLS, 0);
}

static int authenticate_finish(void)
{
    struct cd_reply r;
    if (wait_hirq(HIRQ_EFLS)) {
        return -1;
    }
    /* Let the drive settle (busy, seeking) before asking for the result. */
    for (uint32_t i = 0; i < 2000; i++) {
        const int status = cd_status();
        if (status != 0x00 && status != 0x04) {
            break;
        }
    }
    if (command(0xE100, 0, 0, 0, 0, &r) < 0) {
        return -1;
    }
    return r.cr[1];
}

int cd_authenticate(void)
{
    return authenticate_start() < 0 ? -1 : authenticate_finish();
}

/* The legacy SYS_CDINIT1(3)/SYS_CDINIT2 pair can be called again after
 * boot, for example when a program was loaded through a development cart. */
void cd_init_legacy_start(uint32_t mode)
{
    if (mode == 3 && cd_init() == 0) {
        authenticate_start();
    }
}

void cd_init_legacy_finish(void)
{
    if (authenticate_finish() >= 0) {
        cd_handoff();
    }
}

/* Sectors in buffer partition 0. */
static int sectors_ready(void)
{
    struct cd_reply r;
    if (command(0x5100, 0, 0 << 8, 0, 0, &r) < 0) {
        return -1;
    }
    return r.cr[3];
}

static int transfer(uint16_t count, uint16_t *dst, uint32_t tail_bytes)
{
    /* Get and delete sector data from partition 0. */
    if (command(0x6300, 0, 0 << 8, count, HIRQ_EHST | HIRQ_DRDY, 0) < 0) {
        return -1;
    }
    if (wait_hirq(HIRQ_DRDY)) {
        return -1;
    }
    const uint32_t words = (uint32_t)count * (CD_SECTOR_SIZE / 2);
    const uint32_t write_words = (words * 2 - tail_bytes) / 2;
    for (uint32_t i = 0; i < write_words; i++) {
        dst[i] = REG16(CDB_DTR);
    }
    uint32_t read_words = write_words;
    if (tail_bytes & 1u) {
        ((uint8_t *)dst)[write_words * 2] = (uint8_t)(REG16(CDB_DTR) >> 8);
        ++read_words;
    }
    for (; read_words < words; ++read_words) {
        (void)REG16(CDB_DTR);
    }
    command(0x0600, 0, 0, 0, 0, 0); /* end data transfer */
    return 0;
}

/* tail_bytes is the unused suffix of the last sector, if any. */
static int read_sectors(uint32_t lba, uint32_t count, void *dst, uint32_t tail_bytes)
{
    const uint32_t fad = lba + 150;
    uint16_t *out = dst;

    command(0x6000, 0x0000, 0, 0, HIRQ_ESEL, 0);   /* 2048-byte sectors */
    command(0x4800, 0, 0 << 8, 0, HIRQ_ESEL, 0);   /* reset partition 0 */
    command(0x3000, 0, 0 << 8, 0, HIRQ_ESEL, 0);   /* drive -> filter 0 */
    if (command(0x1080 | (uint16_t)(fad >> 16), (uint16_t)fad, 0x0080 | (uint16_t)(count >> 16),
                (uint16_t)count, 0, 0) < 0) {
        log_value("cd: play failed at", lba);
        return -1;
    }

    uint32_t done = 0;
    uint32_t idle = 0;
    while (done < count) {
        const int ready = sectors_ready();
        if (ready < 0) {
            return -1;
        }
        if (ready == 0) {
            if (++idle > 200000u) {
                log_value("cd: read stalled at", lba + done);
                return -1;
            }
            continue;
        }
        idle = 0;
        uint32_t n = (uint32_t)ready;
        if (n > count - done) {
            n = count - done;
        }
        if (transfer((uint16_t)n, out, n == count - done ? tail_bytes : 0)) {
            log_value("cd: transfer failed at", lba + done);
            return -1;
        }
        out += n * (CD_SECTOR_SIZE / 2);
        done += n;
    }
    return 0;
}

int cd_read(uint32_t lba, uint32_t count, void *dst)
{
    return read_sectors(lba, count, dst, 0);
}

int cd_read_partial(uint32_t lba, void *dst, uint32_t bytes)
{
    if (bytes == 0 || bytes > CD_SECTOR_SIZE) {
        return -1;
    }
    return read_sectors(lba, 1, dst, CD_SECTOR_SIZE - bytes);
}

void cd_handoff(void)
{
    REG16(CDB_HIRQ) = (uint16_t)~HIRQ_DCHG;
}
