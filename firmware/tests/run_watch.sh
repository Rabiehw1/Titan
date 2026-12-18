#!/bin/sh
# Run from the repository root after building fwrun.
set -eu
build=$1
ipl=$2
hash=$("$build/firmware/tools/fwrun" "$ipl" --ipl-hash)
cmake -B "$build" -DTitan_IPL_HASH="$hash"
cmake --build "$build" --target watch-test
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cp "$ipl" "$tmp/renamed.bin"
logs="$tmp/José 日本"
"$build/firmware/tools/watch-test" "$tmp/renamed.bin" "$logs"
cat "$logs/titan.log"
test "$(grep -c '^\[cpu\]' "$logs/titan.log")" = 4
test "$(grep -c '^\[firmware\] CPU fault:' "$logs/titan.log")" = 2
test "$(grep -c '^\[firmware\] unimplemented BIOS' "$logs/titan.log")" = 2
for sp in 00000001 00000002; do
    grep -q "^\[firmware\] CPU fault: .*SP=$sp" "$logs/titan.log"
done
grep -q '"state": "exited"' "$logs/last-session.json"
