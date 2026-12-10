/* Titan's backup memory library: the save-game services programs reach
 * through the pointers at 0x06000358 (initialize) and 0x06000354 (function
 * table).
 *
 * Interface (entry points, argument order, the function table's layout, the
 * device and directory structures and the status codes) from libyaul's
 * bup/bup.h and bup/bup.c (MIT). The storage format (header block, 64-byte
 * blocks, file headers, block lists, minutes since 1980) from Titan's own
 * backup memory code (libs/ymir-core/src/ymir/sys/backup_ram.cpp), so
 * saves written here are the ones Titan's save manager shows and vice versa.
 * Sources are recorded in docs/titan-firmware.md.
 *
 * Only the internal backup RAM is supported; the cartridge and serial
 * devices report "not connected". The code runs on the caller's stack and
 * keeps no state in RAM besides the function table, because programs reuse
 * the firmware's own RAM once they have started.
 */
#include <stddef.h>
#include <stdint.h>

#include "bup.h"
#include "titan.h"

/* Status codes (libyaul bup_status_t). */
enum {
    BUP_OK = 0,
    BUP_NON = 1,
    BUP_UNFORMAT = 2,
    BUP_WRITE_PROTECTED = 3,
    BUP_NOT_ENOUGH_MEMORY = 4,
    BUP_NOT_FOUND = 5,
    BUP_FOUND = 6,
    BUP_NO_MATCH = 7,
    BUP_BROKEN = 8,
};

/* Directory entry (libyaul bup_directory_t, SH-2 natural alignment). */
struct bup_dir {
    char filename[12];
    char comment[11];
    uint8_t language;
    uint32_t date;
    uint32_t data_size;
    uint16_t block_size;
};

/* Status (libyaul bup_stat_t). */
struct bup_stat {
    uint32_t total_size;
    uint32_t total_blocks;
    uint32_t block_size;
    uint32_t free_size;
    uint32_t free_blocks;
    uint32_t data_num;
};

/* Date (libyaul bup_date_t). */
struct bup_date {
    uint8_t year; /* since 1980 */
    uint8_t month;
    uint8_t day;
    uint8_t hour;
    uint8_t minute;
    uint8_t week; /* Sunday = 0 */
};

/* Device configuration (libyaul bup_config_t); the firmware reports
 * device + 1, 0 meaning not connected (libyaul subtracts one). */
struct bup_config {
    uint16_t device;
    uint16_t partition_count;
};

/* Internal backup RAM: 32 KiB, one byte at every odd address (Titan's
 * memory map, memory.cpp and backup_ram.cpp). */
#define BRAM_BASE   0x20180001u
#define BRAM_SIZE   0x8000u
#define BLOCK_SIZE  64u
#define BLOCK_COUNT (BRAM_SIZE / BLOCK_SIZE)
#define BLOCK_DATA  (BLOCK_SIZE - 4u) /* every block starts with 4 reserved bytes */
#define FILE_HEADER 30u               /* name, language, comment, date, size */

static const char k_header[16] = {'B', 'a', 'c', 'k', 'U', 'p', 'R', 'a',
                                  'm', ' ', 'F', 'o', 'r', 'm', 'a', 't'};

static uint8_t rd8(uint32_t i)
{
    return REG8(BRAM_BASE + i * 2u);
}

static void wr8(uint32_t i, uint8_t v)
{
    REG8(BRAM_BASE + i * 2u) = v;
}

static uint16_t rd16(uint32_t i)
{
    return (uint16_t)((rd8(i) << 8) | rd8(i + 1));
}

static void wr16(uint32_t i, uint16_t v)
{
    wr8(i, (uint8_t)(v >> 8));
    wr8(i + 1, (uint8_t)v);
}

static uint32_t rd32(uint32_t i)
{
    return ((uint32_t)rd16(i) << 16) | rd16(i + 2);
}

static void wr32(uint32_t i, uint32_t v)
{
    wr16(i, (uint16_t)(v >> 16));
    wr16(i + 2, (uint16_t)v);
}

static void fill(uint32_t i, uint8_t v, uint32_t n)
{
    while (n--) {
        wr8(i++, v);
    }
}

/* --- Volume ----------------------------------------------------------- */

static int formatted(void)
{
    for (uint32_t i = 0; i < BLOCK_SIZE; i++) {
        if (rd8(i) != (uint8_t)k_header[i & 15]) {
            return 0;
        }
    }
    for (uint32_t i = BLOCK_SIZE; i < BLOCK_SIZE * 2; i++) {
        if (rd8(i) != 0) {
            return 0;
        }
    }
    return 1;
}

static void format(void)
{
    for (uint32_t i = 0; i < BLOCK_SIZE; i++) {
        wr8(i, (uint8_t)k_header[i & 15]);
    }
    fill(BLOCK_SIZE, 0, BRAM_SIZE - BLOCK_SIZE);
}

/* A file starts in a block whose first bytes are 80 00 00 00. */
static int file_starts_at(uint32_t block)
{
    const uint32_t o = block * BLOCK_SIZE;
    return (rd8(o) & 0x80) && rd8(o + 1) == 0 && rd8(o + 2) == 0 && rd8(o + 3) == 0 &&
           rd32(o + 0x1E) < BRAM_SIZE - BLOCK_SIZE * 2;
}

/* Reads the block list of the file starting at `block` into `list`;
 * returns the number of blocks. */
static uint32_t block_list(uint32_t block, uint16_t *list)
{
    uint32_t n = 0, next = 1;
    uint32_t o = block * BLOCK_SIZE + 0x22;
    list[n++] = (uint16_t)block;
    while (o < BRAM_SIZE && n < BLOCK_COUNT) {
        const uint16_t b = rd16(o);
        if (b == 0 || b >= BLOCK_COUNT) {
            break;
        }
        list[n++] = b;
        o += 2;
        if ((o & (BLOCK_SIZE - 1)) == 0) {
            o = list[next++] * BLOCK_SIZE + 4;
        }
    }
    return n;
}

/* Compares a stored name (11 bytes, zero padded) with a C string: exact
 * match, or a prefix match when `prefix` is set. */
static int name_matches(uint32_t block, const char *name, int prefix)
{
    const uint32_t o = block * BLOCK_SIZE + 4;
    uint32_t i = 0;
    for (; i < 11 && name[i]; i++) {
        if (rd8(o + i) != (uint8_t)name[i]) {
            return 0;
        }
    }
    return prefix || i == 11 || rd8(o + i) == 0;
}

static int32_t find(const char *name)
{
    for (uint32_t b = 2; b < BLOCK_COUNT; b++) {
        if (file_starts_at(b) && name_matches(b, name, 0)) {
            return (int32_t)b;
        }
    }
    return -1;
}

/* Marks every block in use in `used` (one byte per block). */
static void used_blocks(uint8_t *used)
{
    uint16_t list[BLOCK_COUNT];
    for (uint32_t b = 0; b < BLOCK_COUNT; b++) {
        used[b] = b < 2;
    }
    for (uint32_t b = 2; b < BLOCK_COUNT; b++) {
        if (file_starts_at(b)) {
            const uint32_t n = block_list(b, list);
            for (uint32_t i = 0; i < n; i++) {
                used[list[i]] = 1;
            }
        }
    }
}

/* Blocks needed for `size` bytes of data: the header, one block list entry
 * per block and the data, BLOCK_DATA bytes per block. */
static uint32_t blocks_needed(uint32_t size)
{
    uint32_t remaining = size + FILE_HEADER, n = 0;
    while (remaining > 0) {
        n++;
        remaining += 2;
        remaining = remaining >= BLOCK_DATA ? remaining - BLOCK_DATA : 0;
    }
    return n;
}

/* Size in blocks as directories report it (Titan's save manager). */
static uint16_t display_blocks(uint32_t size)
{
    return (uint16_t)((size + BLOCK_SIZE / 2) / BLOCK_SIZE + 1);
}

/* --- Services --------------------------------------------------------- */

static int32_t bup_select_partition(int32_t device, uint16_t partition)
{
    /* Internal memory has one volume. Some callers pass the partition
     * count reported by BUP_Init instead of its zero-based index. */
    return device == 0 && partition <= 1 ? BUP_OK : BUP_NON;
}

static int32_t bup_format(int32_t device)
{
    if (device != 0) {
        return BUP_NON;
    }
    format();
    return BUP_OK;
}

static int32_t bup_status(int32_t device, uint32_t data_size, struct bup_stat *st)
{
    if (device != 0) {
        return BUP_NON;
    }
    if (!formatted()) {
        return BUP_UNFORMAT;
    }
    uint8_t used[BLOCK_COUNT];
    used_blocks(used);
    uint32_t free_blocks = 0;
    for (uint32_t b = 0; b < BLOCK_COUNT; b++) {
        free_blocks += !used[b];
    }
    const uint32_t need = blocks_needed(data_size);
    st->total_size = BRAM_SIZE;
    st->total_blocks = BLOCK_COUNT;
    st->block_size = BLOCK_SIZE;
    st->free_blocks = free_blocks;
    st->free_size = free_blocks * BLOCK_SIZE;
    st->data_num = need ? free_blocks / need : 0;
    return BUP_OK;
}

static int32_t bup_write(int32_t device, struct bup_dir *dir, const uint8_t *data, uint8_t mode)
{
    if (device != 0) {
        return BUP_NON;
    }
    if (!formatted()) {
        return BUP_UNFORMAT;
    }
    char name[12];
    for (uint32_t i = 0; i < 12; i++) {
        name[i] = i < 11 ? dir->filename[i] : 0;
    }
    uint16_t list[BLOCK_COUNT];
    uint32_t have = 0;
    const int32_t existing = find(name);
    if (existing >= 0) {
        if (mode != 0) {
            return BUP_FOUND;
        }
        have = block_list((uint32_t)existing, list);
    }

    /* Reuse the existing file's blocks, then take free ones; give up
     * before changing anything if there is not enough room. */
    const uint32_t size = dir->data_size;
    const uint32_t need = blocks_needed(size);
    if (need > BLOCK_COUNT - 2) {
        return BUP_NOT_ENOUGH_MEMORY;
    }
    uint8_t used[BLOCK_COUNT];
    used_blocks(used);
    uint32_t n = have < need ? have : need;
    for (uint32_t b = 2; b < BLOCK_COUNT && n < need; b++) {
        if (!used[b]) {
            list[n++] = (uint16_t)b;
        }
    }
    if (n < need) {
        return BUP_NOT_ENOUGH_MEMORY;
    }

    /* Write: the first block holds the in-use mark and the header; the block
     * list (every block but the first, then 0) follows, then the data. */
    uint32_t list_written = 1, data_done = 0, idx = 0;
    uint32_t remaining = size + need * 2 + FILE_HEADER;
    int header = 0;
    while (remaining > 0) {
        uint32_t o = list[idx] * BLOCK_SIZE;
        uint32_t room = BLOCK_DATA;
        if (idx == 0) {
            wr32(o, 0x80000000u);
        }
        const uint32_t block_end = (list[idx] + 1u) * BLOCK_SIZE;
        idx++;
        if (!header) {
            fill(o + 4, 0, 11);
            for (uint32_t i = 0; i < 11 && dir->filename[i]; i++) {
                wr8(o + 4 + i, (uint8_t)dir->filename[i]);
            }
            wr8(o + 0x0F, dir->language);
            fill(o + 0x10, 0, 10);
            for (uint32_t i = 0; i < 10 && dir->comment[i]; i++) {
                wr8(o + 0x10 + i, (uint8_t)dir->comment[i]);
            }
            wr32(o + 0x1A, dir->date);
            wr32(o + 0x1E, size);
            o += FILE_HEADER;
            room -= FILE_HEADER;
            remaining -= FILE_HEADER;
            header = 1;
        }
        o += 4;
        while (list_written <= need && room >= 2) {
            wr16(o, list_written < need ? list[list_written] : 0);
            list_written++;
            o += 2;
            room -= 2;
            remaining -= 2;
        }
        uint32_t chunk = room < remaining ? room : remaining;
        for (uint32_t i = 0; i < chunk; i++) {
            wr8(o++, data[data_done++]);
        }
        remaining -= chunk;
        if (remaining == 0) {
            fill(o, 0, block_end - o);
        }
    }
    dir->block_size = display_blocks(size);
    return BUP_OK;
}

/* Copies the file starting at `block` to `out`, or compares it with `out`
 * when `compare` is set. Returns 0 if everything matched. */
static int transfer(uint32_t block, uint8_t *out, int compare)
{
    uint16_t list[BLOCK_COUNT];
    const uint32_t n = block_list(block, list);
    uint32_t skip = n * 2; /* block list bytes */
    uint32_t remaining = rd32(block * BLOCK_SIZE + 0x1E);
    uint32_t done = 0;
    for (uint32_t i = 0; i < n && remaining > 0; i++) {
        uint32_t o = list[i] * BLOCK_SIZE + (i == 0 ? 0x22u : 4u);
        uint32_t avail = BLOCK_SIZE - (i == 0 ? 0x22u : 4u);
        if (skip >= avail) {
            skip -= avail;
            continue;
        }
        o += skip;
        avail -= skip;
        skip = 0;
        if (avail > remaining) {
            avail = remaining;
        }
        for (uint32_t k = 0; k < avail; k++) {
            const uint8_t v = rd8(o + k);
            if (compare) {
                if (out[done] != v) {
                    return 1;
                }
            } else {
                out[done] = v;
            }
            done++;
        }
        remaining -= avail;
    }
    return remaining != 0;
}

static int32_t bup_read(int32_t device, const char *name, uint8_t *data)
{
    if (device != 0) {
        return BUP_NON;
    }
    if (!formatted()) {
        return BUP_UNFORMAT;
    }
    const int32_t b = find(name);
    if (b < 0) {
        return BUP_NOT_FOUND;
    }
    return transfer((uint32_t)b, data, 0) ? BUP_BROKEN : BUP_OK;
}

static int32_t bup_delete(int32_t device, const char *name)
{
    if (device != 0) {
        return BUP_NON;
    }
    if (!formatted()) {
        return BUP_UNFORMAT;
    }
    const int32_t b = find(name);
    if (b < 0) {
        return BUP_NOT_FOUND;
    }
    const uint32_t o = (uint32_t)b * BLOCK_SIZE;
    wr8(o, rd8(o) & 0x7F);
    return BUP_OK;
}

static int32_t bup_dir(int32_t device, const char *name, uint16_t max, struct bup_dir *tb)
{
    if (device != 0 || !formatted()) {
        return 0;
    }
    int32_t count = 0;
    for (uint32_t b = 2; b < BLOCK_COUNT; b++) {
        if (!file_starts_at(b) || !name_matches(b, name, 1)) {
            continue;
        }
        if (count < max) {
            struct bup_dir *d = &tb[count];
            const uint32_t o = b * BLOCK_SIZE;
            for (uint32_t i = 0; i < 12; i++) {
                d->filename[i] = i < 11 ? (char)rd8(o + 4 + i) : 0;
            }
            for (uint32_t i = 0; i < 11; i++) {
                d->comment[i] = i < 10 ? (char)rd8(o + 0x10 + i) : 0;
            }
            d->language = rd8(o + 0x0F);
            d->date = rd32(o + 0x1A);
            d->data_size = rd32(o + 0x1E);
            d->block_size = display_blocks(d->data_size);
        }
        count++;
    }
    return count > max ? -count : count;
}

static int32_t bup_verify(int32_t device, const char *name, const uint8_t *data)
{
    if (device != 0) {
        return BUP_NON;
    }
    if (!formatted()) {
        return BUP_UNFORMAT;
    }
    const int32_t b = find(name);
    if (b < 0) {
        return BUP_NOT_FOUND;
    }
    return transfer((uint32_t)b, (uint8_t *)data, 1) ? BUP_NO_MATCH : BUP_OK;
}

/* Dates are minutes since 1980-01-01 00:00 (a Tuesday). */
static int leap(uint32_t year)
{
    return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
}

static uint32_t month_days(uint32_t year, uint32_t month)
{
    static const uint8_t days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return days[month - 1] + (month == 2 && leap(year));
}

static void bup_date_get(uint32_t date, struct bup_date *tb)
{
    uint32_t days = date / 1440, rest = date % 1440;
    tb->hour = (uint8_t)(rest / 60);
    tb->minute = (uint8_t)(rest % 60);
    tb->week = (uint8_t)((days + 2) % 7);
    uint32_t year = 1980;
    while (days >= (leap(year) ? 366u : 365u)) {
        days -= leap(year) ? 366u : 365u;
        year++;
    }
    uint32_t month = 1;
    while (days >= month_days(year, month)) {
        days -= month_days(year, month);
        month++;
    }
    tb->year = (uint8_t)(year - 1980);
    tb->month = (uint8_t)month;
    tb->day = (uint8_t)(days + 1);
}

static uint32_t bup_date_set(const struct bup_date *tb)
{
    const uint32_t year = 1980u + tb->year;
    uint32_t days = 0;
    for (uint32_t y = 1980; y < year; y++) {
        days += leap(y) ? 366u : 365u;
    }
    for (uint32_t m = 1; m < tb->month && m <= 12; m++) {
        days += month_days(year, m);
    }
    days += tb->day ? tb->day - 1u : 0u;
    return (days * 24u + tb->hour) * 60u + tb->minute;
}

/* Function table layout (libyaul bup_stub_t): a reserved word, then the
 * services in this order. */
static void bup_init(void *lib, void *work, struct bup_config *devices)
{
    (void)lib;
    (void)work;
    volatile uint32_t *t = (volatile uint32_t *)TITAN_BUP_TABLE;
    t[0] = 0;
    t[1] = (uint32_t)bup_select_partition;
    t[2] = (uint32_t)bup_format;
    t[3] = (uint32_t)bup_status;
    t[4] = (uint32_t)bup_write;
    t[5] = (uint32_t)bup_read;
    t[6] = (uint32_t)bup_delete;
    t[7] = (uint32_t)bup_dir;
    t[8] = (uint32_t)bup_verify;
    t[9] = (uint32_t)bup_date_get;
    t[10] = (uint32_t)bup_date_set;
    REG32(BIOS_BUP_VECTOR) = TITAN_BUP_TABLE;

    devices[0].device = 1; /* internal backup RAM: device 0, one partition */
    devices[0].partition_count = 1;
    devices[1].device = 0; /* cartridge: not connected */
    devices[1].partition_count = 0;
    devices[2].device = 0; /* serial: not connected */
    devices[2].partition_count = 0;
}

void titan_bup_setup(void)
{
    /* A blank backup RAM (a new save file) is formatted, as the Saturn's
     * own start-up does; a formatted one is left alone. */
    if (!formatted()) {
        int blank = 1;
        for (uint32_t i = 0; i < BRAM_SIZE && blank; i++) {
            const uint8_t v = rd8(i);
            blank = v == 0x00 || v == 0xFF;
        }
        if (blank) {
            format();
        }
    }
    REG32(BIOS_BUP_LIBRARY) = (uint32_t)bup_init;
    REG32(BIOS_BUP_VECTOR) = TITAN_BUP_TABLE;
    struct bup_config devices[3];
    bup_init(0, 0, devices);
}
