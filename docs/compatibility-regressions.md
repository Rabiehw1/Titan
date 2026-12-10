# Titan compatibility regressions

The v0.1.33 fixes were verified through opening gameplay on Windows. The same boot and timing paths serve many games. A change in one subsystem can bring back a freeze or move it to another title. Use these checkpoints when modifying the affected code.

| Area | Risk and Windows checkpoint |
| --- | --- |
| SH-2 startup, SMPC, and slave interrupts | Changes to slave vectors, stack recovery, or interrupt masks can stall Astal before gameplay, Highway 2000 before its first race, Virtual On Net Link before its first battle, and VR Golf ’97 before its first shot. |
| SMPC clock switching, VDP timing, and sound RAM | A clock switch must return after a fresh VBlank-out and keep initialized external sound RAM. Check Bedlam Boot Camp, the first playable scene in Die Hard Trilogy and Sega Ages Volume 1, and Grand Slam’s first inning. |
| SCU interrupt dispatch | Preserve the relocated vector table, callback frame, and interrupt nesting. Check BlackFire’s first mission, Resident Evil’s title-to-gameplay transition, and a Slam ’n Jam ’96 match. |
| Disc boot and CD selector reset | Preserve exact partial-sector loads and allow a valid header with an unset IP size. Check Mr. Bones and Rise 2. The old CD connection must remain queryable until a global selector reset completes. Check Independence Day past the Fox logo and into the Grand Canyon mission. |
| Sound command handoff | Preserve the standard sound mailbox pointer at firmware handoff. Check Defcon 5 past the intro and into Hangar A. |
| SCU DMA | A CD transfer must remain busy until completion. An invalid first indirect entry must complete without an illegal interrupt or stray writes. Check that Grand Slam loads its first match and accepts pitch selection. |
| Disc-specific settings | Creature Shock’s T-01304H profile needs its bus timing to reach ship combat. Dark Savior’s MK-81304 profile uses open-bus reads for the master SH-2’s upper cache aliases. Check movement and pause in the timed cargo-ship prologue, and confirm that replacing the disc restores the normal mappings. |

The [compatibility workflow](../.github/workflows/titan-compatibility.yml) runs when a push or pull request changes the relevant implementation, test, or build files. It can also run on demand. It builds Titan’s clean-room firmware and runs the homebrew boot disc checks in [run_bootdisc.sh](../firmware/tests/run_bootdisc.sh), then runs [fwcompat](../firmware/tools/fwcompat.cpp) for DMA and disc-profile behavior. The test inputs are synthetic and need no retail discs or user BIOS.

When modifying those subsystems, run the relevant Windows checkpoint as well. The automated suite checks hardware behavior and firmware handoff. The library sweep covered first gameplay for the tested disc revisions, so later stages and other revisions still need their own verification.
