#!/bin/sh
# Boots the test disc on Titan's firmware with fwrun and checks the results
# the test program records (tests/bootdisc/prog.c).
# Usage: run_bootdisc.sh <fwrun> <titan-ipl.bin> <bootdisc.iso>
set -eu
fwrun=$1 ipl=$2 disc=$3
out=$("$fwrun" "$ipl" --disc "$disc" --frames 300 --pad 1 --peek 06003F00:40 --peek 06000CF0:3 --peek 06000D00:9)
echo "$out"
results=$(echo "$out" | sed -n 's/^06003F00: //p')
faults=$(echo "$out" | sed -n 's/^06000CF0: //p')
set -- $results
fail=0
check() { if [ "$1" != "$2" ]; then echo "FAIL: $3 (got $1, want $2)"; fail=1; else echo "ok: $3"; fi; }
[ $((0x$1)) -gt 100 ] && echo "ok: VBlank handler ran $((0x$1)) times" || { echo "FAIL: VBlank handler ran $((0x$1)) times"; fail=1; }
check "$2" 600DF00D "program main loop"
check "$3" 5A7E0001 "slave CPU entry"
check "$4" 00000001 "clock change to 352 mode"
check "$5" 1B0071B0 "boot header code"
check "$6" 06003000 "program started on the header's stack"
check "$faults" "00000000 00000000 00000000" "no CPU faults"
check "$7 $8" "00000000 00000000" "trapped calls return 0"
check "$9" 00000000 "CD block disc-changed flag cleared at hand-off"
shift 9
check "$1" 00010001 "backup library reports the internal backup RAM"
check "$2" 00000000 "backup library status, write, read and verify succeed"
check "$3" 00000001 "backup library lists the saved file"
check "$4" 00000001 "backup library reads back what was written"
check "$5" 00001234 "VDP2 register image buffer is writable RAM"
check "$6" 06002E00 "slave CPU started on the header’s stack"
check "$7" 00001011 "semaphore acquire, contention, independent index and release"
check "$8" 00000001 "master SH-2 interrupt vector defaults"
check "$9" 00000001 "slave SH-2 interrupt vector defaults"
check "${10}" 01010000 "internal backup partition aliases and invalid device selection"
check "${11}" 000000F1 "optimized peripheral-only request reaches the pad even with SF initially clear"
check "${12}" 00002000 "reset vector uses the cache-through ROM mirror"
check "${13}" 00000001 "slave BIOS vector calls use the slave VBR"
check "${14}" 0000BFFE "the SCU interrupt mask survives a clock change"
check "${15}" 00000001 "total CD session info includes the TOC lead-out"
check "${16}" 00000007 "SCU services and dispatch use the shared BIOS callback table"
check "${17}" 5A7E0164 "SSHON starts a direct slave vector entry"
check "${18}" 00000001 "INTBACK status acquisition takes about 300 microseconds"
check "${19}" 00000001 "SYS_SETUINT leaves an explicitly installed SH-2 vector in place"
check "${20}" 00000003 "SCU mask services discard stale VBlank requests"
check "${21}" 00000003 "SCU routes higher-priority interrupts and withdraws them when masked"
check "${23}" 00000001 "system clock changes stop both SCU timers"
check "${24}" 00000001 "clock service returns once VBlank-out is available"
check "${25}" 00000001 "the SCU dispatcher is restored in a relocated master vector table"
check "${26}" 00000001 "SSHON enables the slave input-capture interrupt"
check "${27}" 00000001 "slave BIOS calls leave master interrupt masks intact"
check "${28}" 00000001 "SSHON recovers from reused slave stack metadata"
check "${29}" 00000700 "standard sound command mailbox initialized at hand-off"
check "${30}" 00000001 "CD connection changes when selector reset completes"
check "${31}" 00000001 "clock changes retain sound RAM"
set -- $(echo "$out" | sed -n 's/^06000D00: //p')
check "$1" 00000002 "two trap records"
check "$2 $4 $5" "000005E4 00000011 00000022" "ROM trap record (address, arguments)"
check "$6 $8 $9" "06000360 00000033 00000044" "RAM trap record (address, arguments)"
# Exercise the hardware defaults and discs with an unset IP size.
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
python3 - "$disc" "$tmp/default-stacks.iso" <<'PY'
import pathlib
import sys

disc = bytearray(pathlib.Path(sys.argv[1]).read_bytes())
assert disc.startswith(b"SEGA SEGASATURN ")
disc[0xE0:0xE4] = bytes(4)  # Optional initial-program size
disc[0xE8:0xF0] = bytes(8)
pathlib.Path(sys.argv[2]).write_bytes(disc)
PY
out=$("$fwrun" "$ipl" --disc "$tmp/default-stacks.iso" --frames 300 --peek 06003F00:15 --peek 06000CF0:3)
echo "$out"
set -- $(echo "$out" | sed -n 's/^06003F00: //p')
check "$2" 600DF00D "unset IP size and default stacks reached the main loop"
check "$3" 5A7E0001 "default stacks reached the slave entry"
check "$6" 06002000 "default master stack"
check "${15}" 06001000 "default slave stack"
check "$(echo "$out" | sed -n 's/^06000CF0: //p')" "00000000 00000000 00000000" "no CPU faults with default stacks"
# Read a 2048-byte sector and a five-byte tail into the former scratch address.
python3 - "$disc" "$tmp/low-ram.iso" <<'PY'
import pathlib
import sys
disc = bytearray(pathlib.Path(sys.argv[1]).read_bytes())
root = 16 * 2048 + 156
directory = int.from_bytes(disc[root+2:root+6], "little") * 2048
first = directory + disc[directory]
first += disc[first]
lba = int.from_bytes(disc[first+2:first+6], "little")
start = lba * 2048
end = start + 2048
size = 2053
disc[first+10:first+14] = size.to_bytes(4, "little")
disc[first+14:first+18] = size.to_bytes(4, "big")
disc[0xf0:0xf4] = (0x00200000).to_bytes(4, "big")
disc[0x100:0x104] = bytes.fromhex("AFFE0009")  # Spin once the program is loaded.
disc[start:start+8] = bytes.fromhex("ABCDEF1234567890")
disc[end:end+8] = bytes.fromhex("1122334455AABBCC")
pathlib.Path(sys.argv[2]).write_bytes(disc)
PY
out=$("$fwrun" "$ipl" --disc "$tmp/low-ram.iso" --frames 300 --peek 00200000:2 --peek 00200800:2)
check "$(echo "$out" | sed -n 's/^00200000: //p')" "ABCDEF12 34567890" "tail load preserves start of program in low RAM"
check "$(echo "$out" | sed -n 's/^00200800: //p')" "11223344 55000000" "tail load writes exactly five bytes"
exit $fail
