#!/bin/sh
# Boots the test disc on Titan's firmware with fwrun and checks the results
# the test program records (tests/bootdisc/prog.c).
# Usage: run_bootdisc.sh <fwrun> <titan-ipl.bin> <bootdisc.iso>
set -eu
fwrun=$1 ipl=$2 disc=$3
out=$("$fwrun" "$ipl" --disc "$disc" --frames 300 --peek 06003F00:6 --peek 06000CF0:3)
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
check "$6" 06002FFC "program started on the header's stack"
check "$faults" "00000000 00000000 00000000" "no CPU faults"
exit $fail
