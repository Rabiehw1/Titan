# Titan's clean-room Saturn firmware

Titan will ship its own Saturn IPL (BIOS) ROM, written from scratch, so games
boot without Sega's. This file holds the rules for that work and the plan.

## Rules

These apply to everyone working on the firmware, people and AI assistants
alike, and to every commit that touches it.

**Never used, in any form:**

- Sega's Saturn BIOS/IPL ROMs: no images, dumps, traces, hashes compared
  against, or binary comparisons.
- Disassembly of any Sega ROM or any game.
- Sega's Saturn SDK, which was licensed under NDA and never published. This
  covers the manuals (Programmer's Guide, System Program User's Manual, the
  hardware manuals, ST-TECH and other ST-series bulletins), the libraries
  (SBL, SGL and the rest) and the boot-header objects (sys_sec, sys_are,
  sys_init). It covers them wherever they are rehosted or translated, for
  example the infochunk.com pages or Sega PDFs on SegaRetro.
- Code copied or paraphrased from any other firmware or BIOS replacement.

**Allowed:**

- Public, fan-written hardware documentation, such as Charles MacDonald's
  Saturn notes and SegaRetro's own wiki articles (not the Sega documents it
  hosts).
- libyaul (MIT), the open-source Saturn homebrew SDK, as a reference for the
  hardware and for the interface homebrew uses. Not the parts of libyaul
  that quote disassembly of Sega's BIOS (for example the comments in
  `scu/scu/ic.h` listing BIOS code), its `cd_block_security_bypass`, or the
  Sega objects under `ip/blobs`.
- Titan's own emulation code (Ymir's), as the model of the hardware.
- Yabause's high-level BIOS emulation, as a pointer only: it may show which
  behaviour is needed, but it is never copied or paraphrased. Each behaviour
  taken from it must be confirmed in an allowed source, or observed in Titan
  and recorded in the source log below.
- Watching what games do in Titan: which calls they make, with which
  arguments, and what they expect back.

**Discs and security:**

- The firmware boots only discs whose system area carries the Saturn
  hardware ID.
- It never creates, stores or forges security data (security code, area
  code or disc authentication), and never works around the CD drive's disc
  authentication. It relies on the authentication status the emulated CD
  drive reports.
- No copy-protection bypass of any kind.

**Diagnostics** never print bytes from a game's executable code.

## Design

The firmware is real SH-2 code, built from source in this repository into a
512 KiB IPL image, the way Holly ships its boot ROM. Titan loads it through
Ymir's existing IPL path when the profile has no IPL ROM, so the emulator
core stays as it is and upstream changes keep merging.

## Plan

1. **Build and load.** Done: an SH-2 toolchain in CI, an image that sets up
   the hardware and shows a Titan screen, and Titan using it when no IPL ROM
   is present.
2. **Disc boot.** Done for Titan's homebrew test disc: read the system area
   through the CD block, check the hardware ID, load the initial program and
   the first read file, set up the CPUs and stacks, and start the program.
   Next: try commercial discs in Titan and fix what they need.
3. **System calls.** First version done (interrupts, masks, priorities,
   clock change, slave entry, semaphores); extended as games in Titan need
   more.
4. **Backup memory.** The save-game services games use for internal and
   cartridge backup RAM.
5. **The rest.** Region handling, the boot screen, the system settings
   (language, clock) and the audio CD player.

## Source log

Each behaviour the firmware implements is recorded here with its source: an
allowed document (with a link), libyaul, Titan's emulation code, or an
observation in Titan (the game and what it did).

| Behaviour | Source |
|-----------|--------|
| SH-2 reset vectors at ROM 0 (PC, SP), VBR, SR and on-chip registers | Titan's SH-2 emulation (`sh2.cpp`) |
| Slave CPU told apart by BCR1 bit 15 | Titan's SH-2 emulation (`sh2.cpp`, `BCR1.MASTER`) |
| ICR bit 0 (VECMD) = 1 so IRL interrupts take their vector from the SCU | Titan's SH-2 emulation (`sh2_intc.hpp`); observed in Titan: without it, VBlank-IN arrived as auto-vector 0x47 |
| SCU vectors 0x40-0x4D (internal) and 0x50-0x5F (A-bus), their levels, IMS at 0x25FE00A0, IST at 0x25FE00A4, status cleared when raised, IMS set to 0xBFFF on acknowledge | Titan's SCU emulation (`scu.cpp`); vector numbers also in libyaul `scu/scu/ic.h` (enum and mask values, not its BIOS listings) |
| Master vector table at 0x06000000, slave at 0x06000400 | libyaul `cpu/registers.h` |
| Service pointers: SETUINT 0x06000300, GETUINT 0x06000304, SETSINT 0x06000310, GETSINT 0x06000314, CHGSYSCK 0x06000320, clock value 0x06000324, SETSCUIM 0x06000340, CHGSCUIM 0x06000344, mask value 0x06000348, CHGUIPR 0x06000280, CD player 0x0600026C, power-persistent bytes 0x06000210 | libyaul `bios.h`, `cpu/intc.h`, `scu/ic.h` (function wrappers) |
| SCU handlers are plain functions; CPU handlers set with SETSINT end in rte; SETSINT vectors 0x100+ are the slave's | libyaul `scu/ic.h`, `cpu/intc.h` (API documentation), `scu_dma.c` (handler style) |
| SCU callback table at 0x06000A00: 32 pointers for vectors 0x40–0x5F | The BIOS RAM interface used directly by retail software such as Bug! |
| Priority table at 0x06000A80: 32 entries, SR mask in the upper half, SCU mask (sign-extended) in the lower | libyaul `scu/ic.h` (API documentation). Titan's default entries and nesting are its own design |
| "Do nothing" handler at 0x0600083C | libyaul `bios-internal.h` |
| Semaphore bytes at 0x06000B00 (TAS.B) | libyaul `cpu/sync.h` |
| Slave startup accepts the 0x164 entry at 0x06000590 and the older 0x94 vector index | [Sega Saturn Dual CPU User’s Guide, §4.3](https://antime.kapsi.fi/sega/files/ST-202-R1-120994.pdf#page=8) and [Saturn Technical Bulletins](https://www.jo-engine.org/upload/files/SEGA/ST-TECH-1-41.pdf#page=91) |
| Default master stack 0x06001000–0x06001FFF and default slave stack 0x06000E00–0x06000FFF when their System ID fields are zero | [Saturn boot system specifications, STACK-M and STACK-S](https://www.infochunk.com/saturn/segahtml_en/prgg/sofg/disc/hon/p04_10.htm) |
| SH-2 on-chip SCI, FRT, WDT, DMA, and division interrupt vector defaults and FRT priority | Sega's [Saturn System Library User's Guide](https://antime.kapsi.fi/sega/files/ST-162-R1-092994.pdf), section 1.1; register layout from Titan's SH-2 interrupt controller |
| Slave entry: vector 0x94 (0x06000250), set with SETSINT before SMPC SSHON | libyaul `cpu/intc.h`, `cpu_dual.c` |
| Reset entry uses the SH-2 cache-through mirror of the IPL ROM | [Notes on the Saturn BIOS](https://segaxtreme.net/threads/notes-on-the-saturn-bios.16704/); confirmed by the first-stage code in Three Dirty Dwarves reading the reset vector high word |
| Restart entry at ROM 0x00000420 | libyaul `bios.h` (`bios_execute`) |
| Backup library: 0x06000358 points to the initialize call (library buffer, work area, device table); afterwards 0x06000354 points to the function table: a reserved word, then select partition, format, status, write, read, delete, dir, verify, date get, date set. Argument order, the directory and status structures and the status codes 0-8 | libyaul `bup/bup.h`, `bup/bup.c` (API documentation and wrappers) |
| Device table entries are 4 bytes, a 16-bit device field (non-zero = connected) then a 16-bit partition count; device numbers passed to the functions are the entry index (0 internal, 1 cartridge, 2 serial). Conflict: libyaul's `bup_config_t` (an enum then a 16-bit count) would be 8 bytes, but Herc's Adventures reads 4-byte entries: with 8-byte entries it took the internal entry's count for the cartridge's device field and asked for device 1 | libyaul `bup/bup.h`; observed in Titan (Herc's Adventures) |
| Backup storage format: 32 KiB internal backup RAM at 0x00180000 with data on odd bytes, 64-byte blocks, block 0 filled with "BackUpRam Format", block 1 empty, files starting with 80 00 00 00, a 30-byte header (name 11 bytes, language, comment 10 bytes, date, size), a block list ending in 0, dates in minutes since 1980 | Titan's backup memory code (`backup_ram.cpp`, `backup_ram_defs.hpp`, `memory.cpp`). Prefix matching in dir and formatting a blank backup RAM at start-up are Titan's own choices |
| 0x06000260 holds a pointer to a 0x120-byte RAM buffer for a VDP2 register image. The disc's boot code (the licence screen code common to retail discs) writes its VDP2 settings there and its V-blank handler copies the buffer to the VDP2 registers every frame; with the slot pointing at firmware code the copy put garbage in VDP2 and the screen stayed blank. With the buffer the boot code shows the SEGA logo | Observed in Titan (Golden Axe The Duel, Herc's Adventures): write and read watches on the VDP2 registers and the buffer, register values at the writes (no code bytes) |
| The boot code also calls ROM 0x5E4 (0x25E06000, 0x1000), ROM 0x5E8 (0x0600276C, 0x0600278D), RAM 0x06000284 (0x200, 0x25F00000) and ROM 0x5EC (0x06000100, 0), the same calls from the same addresses on both discs. Their purpose is not known. Observed: the boot code clears the whole NBG0 map (0x25E06000-0x25E07FFF), writes the 16-colour palette and draws the logo itself; nothing written by these calls is read back. They stay in the trap records and return 0 | Observed in Titan (as above) |
| SYS_SETSINT with 0 on a master SCU vector (0x40-0x5F) puts back the SCU dispatch, so handlers set with SYS_SETUINT keep running | Observed in Titan: Herc's Adventures sets a DMA-end handler with SYS_SETUINT, then calls SYS_SETSINT(0x4B, 0) and waits for the handler |
| SMPC COMREG 0x2010001F, SF 0x20100063, command codes (SSHON, SSHOFF, CKCHG352, CKCHG320) | Titan's SMPC emulation (`smpc.hpp`, `smpc.cpp`) |
| Clock change resets VDP, SCU and SCSP, turns the slave off and raises NMI on the master, so NMI must return | Titan's SMPC emulation (`smpc.cpp` `ClockChange`, `saturn.cpp`); observed in Titan |
| CD block registers (DTR, HIRQ, CR1-CR4 at 0x25890000) and the command handshake | libyaul `cd-block` (`cd-block_execute.c`, `cd-block-internal.h`), Titan's CD block emulation |
| CD commands: status 0x00, initialize 0x04, end transfer 0x06, play 0x10, connect 0x30, reset selector 0x48, sector count 0x51, sector length 0x60, get and delete 0x63, abort 0x75, authenticate 0xE0, authentication result 0xE1 (4 = original Saturn disc) | libyaul `cd-block_cmds.c`, Titan's CD block emulation (`cdblock.cpp`) |
| The firmware clears the CD block's "disc changed" HIRQ flag (DCHG, 0x0020; write 0 to clear) before handing over. Golden Axe The Duel's CD library reads HIRQ at start-up, gives up while DCHG is still set and leaves through the CD player entry | HIRQ bits and write-to-clear: libyaul `cd-block-internal.h`, Titan's CD block emulation (`cdblock_defs.hpp`, `cdblock.cpp`). The game's behaviour: observed in Titan with `fwrun --events`/`--calls` (call addresses, register and return values, CD register traffic; no code bytes) |
| Programs leave to the BIOS through the CD player entry (0x0600026C); until the CD player exists, Titan records the caller in the trap records and restarts, keeping the records across that restart | Observed in Titan (Golden Axe The Duel); entry address from libyaul `bios.h` |
| Drive status codes (busy 0, pause 1, ... open 6, no disc 7) | Titan's CD block emulation (`cdblock_defs.hpp`), libyaul `cd-block/cmd.h` |
| Boot header (system ID) layout: hardware ID "SEGA SEGASATURN ", IP size 0xE0, Stack-M 0xE8, Stack-S 0xEC, 1st read address 0xF0 | SegaRetro's "ROM header" article (fan-written); Titan's header parser (`saturn_header.cpp`); libyaul `ip.h`. Conflict: libyaul's homebrew IP writes Stack-M at 0xE4, so Titan falls back to 0xE4 when 0xE8 is 0 |
| The IP is loaded to 0x06002000 (up to 32 KiB) and programs to 0x06004000 | libyaul `ip.x`, `yaul.x` |
| The program is the first file of the root directory, loaded before the IP's code runs | retroreversing.com's Saturn notes (fan-written); libyaul's `ip.sx` jumps to the 1st read address without loading it |
| The IP's code starts at 0x06002100, right after the 0x100-byte header | libyaul's `ip.sx` layout (header, then the IP's code and data) |
| ISO 9660 primary volume descriptor at sector 16, directory records | The ISO 9660 / ECMA-119 standard |
| VDP2 registers (TVMD, RAMCTL, CYCA/B, BGON, CHCTLA, BMPNA, MPOFN, scroll and zoom, BKTAU/BKTAL, PRINA), colour RAM and VRAM layout | Titan's VDP2 emulation (`vdp2_regs.hpp`, `vdp2_defs.hpp`) |
| 5x7 font | Drawn for Titan (`firmware/tools/make_font.py`) |
