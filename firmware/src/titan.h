/* Titan's clean-room Saturn firmware: addresses and registers.
 *
 * Sources are recorded in docs/titan-firmware.md ("Source log"). The BIOS
 * interface addresses (0x06000210 to 0x06000B00) are those homebrew calls
 * through libyaul (MIT); hardware registers follow Titan's own emulation
 * code (Ymir). Nothing here comes from Sega's BIOS or SDK.
 */
#ifndef TITAN_H
#define TITAN_H

#include <stdint.h>

#define REG8(a)  (*(volatile uint8_t *)(a))
#define REG16(a) (*(volatile uint16_t *)(a))
#define REG32(a) (*(volatile uint32_t *)(a))

/* Uncached (cache-through) view of an address. */
#define UNCACHED(a) ((uintptr_t)(a) | 0x20000000u)

/* --- Memory ---------------------------------------------------------- */
#define HWRAM_BASE   0x06000000u
#define LWRAM_BASE   0x00200000u
#define SOUND_HOST_INTERFACE_PTR 0x25A00404u
#define SOUND_HOST_INTERFACE_OFFSET 0x700u

/* --- BIOS interface in high work RAM (libyaul's BIOS calls) ---------- */
#define VEC_MASTER          0x06000000u /* master VBR: 256 vectors */
#define VEC_SLAVE           0x06000400u /* slave VBR */
#define BIOS_PERSISTENT     0x06000210u /* power-persistent bytes */
#define BIOS_VDP2_IMAGE     0x06000260u /* -> VDP2 register image buffer */
#define BIOS_SLAVE_ENTRY    0x06000250u /* legacy vector index 0x94 */
#define BIOS_SLAVE_VECTOR   (VEC_SLAVE + 0x64u * 4u) /* vector index 0x164 from master */
#define BIOS_CD_PLAYER      0x0600026Cu /* -> run the CD player */
#define BIOS_CHGUIPR        0x06000280u /* -> set SCU priority table */
#define BIOS_CDINIT2        0x0600029Cu /* -> complete CD initialization */
#define BIOS_CDINIT1        0x060002DCu /* -> start CD initialization */
#define BIOS_SETUINT        0x06000300u /* -> set SCU interrupt handler */
#define BIOS_GETUINT        0x06000304u /* -> get SCU interrupt handler */
#define BIOS_SETSINT        0x06000310u /* -> set CPU interrupt handler */
#define BIOS_GETSINT        0x06000314u /* -> get CPU interrupt handler */
#define BIOS_CHGSYSCK       0x06000320u /* -> change system clock */
#define BIOS_SYSCK          0x06000324u /* current clock: 0=320, 1=352 */
#define BIOS_TASSEM         0x06000330u /* -> acquire semaphore */
#define BIOS_CLRSEM         0x06000334u /* -> clear semaphore */
#define BIOS_SETSCUIM       0x06000340u /* -> set SCU interrupt mask */
#define BIOS_CHGSCUIM       0x06000344u /* -> change SCU interrupt mask */
#define BIOS_SCUIM          0x06000348u /* current SCU interrupt mask */
#define BIOS_BUP_VECTOR     0x06000354u /* -> backup library function table */
#define BIOS_BUP_LIBRARY    0x06000358u /* -> backup library initialize */
#define BIOS_DEFAULT_HDLR   0x0600083Cu /* "do nothing" handler (rte) */
#define BIOS_SCU_HANDLERS  0x06000A00u /* 32 handler pointers */
#define BIOS_PRIORITY_TABLE 0x06000A80u /* 32 entries: SR<<16 | SCU mask */
#define BIOS_SEMAPHORES     0x06000B00u /* TAS.B semaphore bytes */
#define BIOS_SEMAPHORE_COUNT 0x100u

/* Titan's private work area (its own layout, not an interface). */
#define TITAN_VARS          0x06000C80u
#define TITAN_BUP_TABLE     0x06000960u /* backup library function table */
#define TITAN_VDP2_IMAGE    0x06000840u /* VDP2 register image (0x120 bytes) */
#define TITAN_VDP2_IMAGE_SIZE 0x120u
/* The default slave stack occupies 0x06000E00-0x06000FFF.
 * The master uses 0x06001000-0x06001FFF. Both grow downward. */
#define TITAN_STACK_TOP     0x06002000u
#define TITAN_SLAVE_STACK_TOP 0x06001000u

/* Where homebrew and games are loaded (libyaul's ip.x and yaul.x). */
#define IP_ADDRESS          0x06002000u
#define IP_MAX_SIZE         0x8000u

/* --- SMPC (Ymir smpc.cpp) -------------------------------------------- */
#define SMPC_COMREG  0x2010001Fu
#define SMPC_IREG(n) (0x20100001u + 2u * (n))
#define SMPC_OREG(n) (0x20100021u + 2u * (n))
#define SMPC_SF      0x20100063u
#define SMPC_SSHON   0x02
#define SMPC_SSHOFF  0x03
#define SMPC_SNDOFF  0x07
#define SMPC_CKCHG352 0x0E
#define SMPC_CKCHG320 0x0F
#define SMPC_INTBACK  0x10
#define SMPC_SETSMEM  0x17
#define SMPC_RESENAB  0x19

/* --- SCU (Ymir scu.cpp) ---------------------------------------------- */
#define SCU_IMS      0x25FE00A0u
#define SCU_IST      0x25FE00A4u
#define SCU_AIACK    0x25FE00A8u
#define SCU_MASK_ALL 0x0000BFFFu

/* --- SH-2 on-chip (Ymir sh2.cpp) ------------------------------------- */
#define SH2_BCR1      0xFFFFFFE0u /* bit 15 is set on the slave CPU */
#define SH2_FRT_TIER  0xFFFFFE10u
#define SH2_FRT_FTCSR 0xFFFFFE11u
#define SH2_IPRB      0xFFFFFE60u
#define SH2_VCRA      0xFFFFFE62u
#define SH2_VCRB      0xFFFFFE64u
#define SH2_VCRC      0xFFFFFE66u
#define SH2_VCRD      0xFFFFFE68u
#define SH2_VCRWDT    0xFFFFFEE4u
#define SH2_VCRDIV    0xFFFFFF0Cu
#define SH2_VCRDMA0   0xFFFFFFA0u
#define SH2_VCRDMA1   0xFFFFFFA8u
#define SH2_BCR1     0xFFFFFFE0u /* bit 15 set on the slave CPU */
#define SH2_ICR      0xFFFFFEE0u /* bit 0 VECMD: 1 = vectors from the SCU (sh2_intc.hpp) */

/* --- CD block (libyaul cd-block, Ymir cdblock.cpp) -------------------- */
#define CDB_DTR      0x25890000u
#define CDB_HIRQ     0x25890008u
#define CDB_HIRQ_MASK 0x2589000Cu
#define CDB_CR1      0x25890018u
#define CDB_CR2      0x2589001Cu
#define CDB_CR3      0x25890020u
#define CDB_CR4      0x25890024u

/* --- VDP2 (Ymir vdp2_regs.hpp) --------------------------------------- */
#define VDP2_VRAM    0x25E00000u
#define VDP2_CRAM    0x25F00000u
#define VDP2_REG(o)  (0x25F80000u + (o))

/* --- Firmware entry points used across files ------------------------- */
void titan_main(void);
void titan_slave_main(void);
void (*titan_scu_prepare(uint32_t index, volatile uint32_t *saved_mask))(void);
void titan_scu_finish(uint32_t saved_mask);
void titan_services_init(void);
void titan_cpu_interrupts_init(void);
void titan_reboot(void);

extern const uint32_t titan_scu_stubs[32];
extern void titan_default_handler(void);
extern void titan_halt_handler(void);

/* lib.c */
void *memcpy(void *dst, const void *src, unsigned n);
void *memset(void *dst, int c, unsigned n);
int memcmp(const void *a, const void *b, unsigned n);

/* SR access */
static inline uint32_t sr_get(void)
{
    uint32_t sr;
    __asm__ volatile("stc sr, %0" : "=r"(sr));
    return sr;
}
static inline void sr_set(uint32_t sr)
{
    __asm__ volatile("ldc %0, sr" : : "r"(sr) : "memory");
}

/* SMPC command: wait until idle, issue, wait until done. */
void smpc_command(uint8_t command);

#endif
