# Titan's clean-room Saturn firmware

A replacement for the Saturn's IPL (BIOS) ROM, written from scratch for
Titan. The rules for this work, the plan and the source of every behaviour
are in [docs/titan-firmware.md](../docs/titan-firmware.md). Read the rules
before changing anything here.

Titan uses `titan-ipl.bin` (shipped next to `titan.exe`) when the profile
has no IPL ROM of its own.

## What it does

- **Start-up:** both SH-2s start at the same reset vector; the slave is told
  apart by BCR1. The master sets up the BIOS interface in high work RAM
  (vector tables, the service pointers at `0x06000300` and so on), switches
  the CPU to SCU interrupt vectors and shows Titan's screen.
- **Disc boot:** asks the CD drive to authenticate the disc and boots only an
  original Saturn disc; loads the boot header (IP) from the system area to
  `0x06002000`, checks its hardware ID, loads the first file of the root
  directory to the header's 1st read address and starts the header's code
  at `0x06002100` on its master stack. It never reads, checks, copies or
  creates security data.
- **Services:** SCU interrupt handlers (`SYS_SETUINT`/`SYS_GETUINT`) with
  priority-based nesting, CPU vectors (`SYS_SETSINT`/`SYS_GETSINT`), the SCU
  interrupt mask (`SYS_SETSCUIM`/`SYS_CHGSCUIM`), the priority table
  (`SYS_CHGUIPR`), clock change (`SYS_CHGSYSCK`), semaphores and the slave
  CPU's entry point. The audio CD player and the backup memory library are
  still to come; the CD player entry restarts the firmware for now.

## Building

You need a big-endian SH-2 C compiler and SH binutils. On Ubuntu:

```
sudo apt-get install binutils-sh-elf libgmp-dev libmpfr-dev libmpc-dev
git clone --depth 1 --branch releases/gcc-13.3.0 https://github.com/gcc-mirror/gcc
mkdir gcc-build && cd gcc-build
../gcc/configure --target=sh-elf --prefix=$HOME/sh-elf --with-as=/usr/bin/sh-elf-as \
  --with-ld=/usr/bin/sh-elf-ld --enable-languages=c --disable-nls --disable-shared \
  --disable-threads --disable-libssp --disable-libquadmath --disable-libgomp \
  --disable-libatomic --without-headers --with-newlib --with-multilib-list=m2 \
  --with-endian=big --disable-werror
make -j$(nproc) all-gcc all-target-libgcc && make install-gcc install-target-libgcc
```

Then `PATH=$HOME/sh-elf/bin:$PATH make` here builds `build/titan-ipl.bin`
(always 512 KiB).

## Testing

`tools/fwrun` runs an IPL image headless on Titan's emulator core and
prints the CPU state, the firmware's boot log and any memory you ask for.
Build it with the rest of Titan's core:

```
cmake -B build-fw -DYmir_LIBRARY_ONLY=ON -DTitan_FIRMWARE_TOOLS=ON
cmake --build build-fw --target fwrun
```

To enable firmware diagnostics in a local frontend build, pass
`-DTitan_IPL_HASH=$(build-fw/firmware/tools/fwrun firmware/build/titan-ipl.bin --ipl-hash)`
to CMake. Only the exact image identified at build time gets Titan diagnostics.
Other images and builds without an identity keep generic CPU reporting.
Both Windows workflows use the loader hash of the firmware they test and ship.

`tests/bootdisc` builds a small homebrew test disc (Titan's own boot header
and program, `pip install pycdlib` for the ISO) that uses the services and
records what worked. `tests/run_bootdisc.sh` boots it and checks the
results; the release workflow runs it on every push.

The firmware's debug log lives in low work RAM and is written only while
the firmware boots. Diagnostics never print a game's code.
