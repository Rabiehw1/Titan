/* CD block access for Titan's firmware. Command codes and the register
 * handshake follow libyaul's cd-block driver (MIT) and Titan's CD block
 * emulation (cdblock.cpp). */
#ifndef TITAN_CD_H
#define TITAN_CD_H
#include <stdint.h>

#define CD_SECTOR_SIZE 2048u

/* Disc authentication results (command 0xE1, libyaul cd-block). */
#define CD_AUTH_NONE     0x00
#define CD_AUTH_AUDIO    0x01
#define CD_AUTH_DATA     0x02
#define CD_AUTH_COPY     0x03
#define CD_AUTH_SATURN   0x04

int cd_init(void);
/* Drive status code (0x00 busy ... 0x07 no disc), or -1 on timeout. */
int cd_status(void);
/* Asks the drive to authenticate the disc and returns its result. */
int cd_authenticate(void);
void cd_init_legacy_start(uint32_t mode);
void cd_init_legacy_finish(void);
/* Reads `count` 2048-byte sectors starting at logical sector `lba` into
 * `dst`. Returns 0 on success. */
/* Leaves the CD block for the program: clears the "disc changed" flag the
 * drive raised when the disc went in, which the firmware has handled. */
void cd_handoff(void);
int cd_read(uint32_t lba, uint32_t count, void *dst);
/* Copies exactly bytes from one sector, leaving the rest of dst untouched. */
int cd_read_partial(uint32_t lba, void *dst, uint32_t bytes);
#endif
