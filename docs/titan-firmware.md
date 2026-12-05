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
  hardware and for the interface homebrew uses.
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

1. **Build and load.** An SH-2 toolchain in CI, an image that sets up the
   hardware and shows a Titan screen, and Titan using it when no IPL ROM is
   present.
2. **Disc boot.** Read the disc's system area through the CD block, check
   the hardware ID, load the initial program and the first read file, set
   up the CPUs and stacks, and start the game.
3. **System calls.** The interrupt, interrupt-mask, semaphore and
   clock-change services games call through the BIOS vector area, added in
   the order games in Titan need them.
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
| | |
