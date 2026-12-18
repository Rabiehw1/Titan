# Titan review checks

Baseline for all checks: main `6af8e2fa9e5a9ba9093e53395944667d16ebc44a`.
The checks below require no tag or release. Never push a test to main to run them.
Use a branch starting with `validation-` to skip the public prerelease job.

## #9 Branch names

Raw branch refs could put path separators in a ZIP name. The original ref stays
in checkout and display. A slug, ref digest and 12 commit digits identify
each test build. A rerun replaces its own prerelease. Different commits now
retain distinct prereleases. Run `python3 .github/scripts/test-branch-name.py`.
The checks passed for slash and hyphen variants at the same and different
commits, repeated punctuation, non-ASCII, long and ordinary names.

## #20 Firmware diagnostics

The watcher previously read Titan's boot log, fault and trap addresses even
for unknown firmware and retained cursors across resets. The Windows builds
now use the core loader hash from the tested IPL. Local build instructions
are in [the firmware guide](../firmware/README.md). After building fwrun,
run `sh firmware/tests/run_watch.sh build-fw firmware/build/titan-ipl.bin`.
The test loads the same image under a new name, resets, changes one byte,
then loads a blank image. Expect all four CPU samples and only the first
two faults and traps. No third-party firmware is required. The test passed with the Linux core and the verified Titan v0.1.36
release IPL (loader hash `1B43C465D1916E789C87AFC4DEF82FD1`), including
JSON session output in José 日本. A simulated bus also confirmed that unknown
images never access Titan-specific addresses.
An official external BIOS is excluded by the clean-room rules.

## #21 Windows log folder

The narrow environment lookup could lose non-ASCII characters. With no
CLI override, the Windows build now gets the native wide value directly.
The path selection block passed isolated tests with a simulated Windows
environment and the native Linux environment, including the CLI override,
empty environment and profile fallback. On Windows, run with `TITAN_LOGS`
pointing to folders named José and 日本, then with `--logs-path` overriding it.
Check both log files and their rotated copies. An inaccessible folder should
not abort emulation.

## #22 Optional tools

Both targets used to consult `Titan_CUECHECK`. Each now has its own default-on
switch. The four combinations passed clean Linux CMake 3.31.6 / Ninja target
generation with `-DYmir_LIBRARY_ONLY=ON -DYmir_ENABLE_TESTS=OFF -DYmir_ENABLE_IPO=OFF`
and independent `-DTitan_CUECHECK=ON|OFF` and `-DTitan_REWINDCHECK=ON|OFF`.
Inspect `ninja -C <build> -t targets` for `titan-cuecheck` and
`titan-rewindcheck`. Both tools built using GCC 14.2.
Reconfiguring a shared build tree in all four modes and building each
enabled target also passed, as did all seven synthetic CUE layouts from
`tools/cuecheck/check_cue_layouts.py`. No tracked minimal preset disabled both tools.

## #23 Release inputs

Baseline commit `6af8e2f` already gated production tagging and publication
on main and pinned the standard and AVX2 release inputs. The branch workflow
still used the floating controller database and unchecked DXC. It now shares
the same pins and cache checks. The downloaded controller file, license and
DXC ZIP matched all three SHA-256 values in `.github/release-inputs.env`.
Appending a byte broke each digest. Microsoft's v1.9.2609 GitHub release
metadata independently confirmed the ZIP digest. Both x64 DLLs matched
the corresponding files in the verified Titan v0.1.36 ZIP byte for byte. Actionlint 1.7.7 passed
both workflows. Windows packaging and live GitHub runs remain untested.

## Rollback

Revert the commits for the affected finding in newest-first order, then
repeat its checks. No persistence or firmware image format changed.
Reverting #22 restores the combined switch. Reverting #20 requires rebuilding
both the core and frontend. Keep publishing disabled while reverting workflow
controls, and keep existing test tags intact.
