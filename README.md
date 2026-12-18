<!-- Modified for Titan on 2026-12-18. Based on documentation by Ymir contributors. -->
# Titan

Titan is a Sega Saturn emulator for [Arcadia](https://github.com/Rabiehw1/Arcadia). It is a fork of [Ymir](https://github.com/ymir-emu/Ymir) by StrikerX3 and the Ymir contributors, and like Ymir it is licensed under the GPLv3 (see [LICENSE](LICENSE)). Titan sits beside Coppermine (Xbox) and Holly (Dreamcast) in Arcadia, and its name follows theirs: Sega's Saturn-based arcade board was the ST-V, "Sega Titan Video".

Titan integrates with Arcadia through these features.

- the program is `titan.exe`, with its own settings file (`Titan.toml`) and user profile folder (`%APPDATA%\titan\titan`);
- session files for launchers (below);
- a Windows release on every push to `main`, with the Visual C++ runtime DLLs in the zip, so no Visual C++ Redistributable install is needed;
- no update checks of its own, since Arcadia installs Titan's updates.

Titan ships its own clean-room Saturn firmware, `titan-ipl.bin` (source in [firmware/](firmware/), rules and plan in [docs/titan-firmware.md](docs/titan-firmware.md)). It boots discs without a Sega BIOS and is used whenever the profile has no IPL ROM of its own. It is new: the boot path and the core services work on Titan's test disc, while commercial games, saves (backup memory) and the audio CD player still need work. A Saturn IPL ROM in the profile's `roms\ipl` folder is used instead when present.

## Game menu

Press **Xbox Guide** or **Esc** during play to open the game menu. Press either
again or press **B** to close it. Use the D-pad or arrow keys to navigate and
**A** or **Enter** to select. Opening the menu releases captured mice and keeps
fullscreen active. In Settings, Esc goes back or cancels input binding.

During the Power On opening, Start, A or Esc skips the movie. Release the button
before opening the menu. F2 remains the default quick-save key and Shift+F2
undoes a save.

## Launching, logs and releases

Arcadia starts Titan as:

```
titan.exe -config_path <data folder> -logs_path <logs folder> --disc <disc image>
```

`-config_path` and `-logs_path` are the options every Arcadia emulator shares; in Titan they are the same as `--profile` and `--logs-path`.


- `--profile` (`-p`) selects the Titan profile folder containing `Titan.toml`, `roms\ipl`, `backup`, `savestates` and so on.
- `--logs-path` picks the folder for `titan.log` and `last-session.json`. Without it, Titan uses `$TITAN_LOGS`, or `<profile>\logs` when `--profile` is given; otherwise it writes no session files.
- `titan.log` collects Titan's output. `last-session.json` records the version, commit, start and end times, the game and whether the run `exited`, `failed` or `crashed`, with a short detail. The previous run's files are kept as `titan.prev.log` and `last-session.prev.json`.

Every push to `main` is tagged `v<series>.<run>` (series in `.github/release-series`) and published with:

- `titan-<version>-windows-x86_64.zip`, with `titan.exe` at the top, plus a copy named `titan-windows-x86_64.zip`;
- `titan-<version>-windows-x86_64-avx2.zip`, the same built for processors with AVX2, plus `titan-windows-x86_64-avx2.zip`. Arcadia installs it on PCs that support AVX2;
- `manifest.json`: schema 1, with `name`, `console` (`saturn`), `version`, `tag`, `commit` and, under `assets.windows-x86_64` and `assets.windows-x86_64-avx2`, each zip's name, URL, size and SHA-256;
- `SHA256SUMS` for every file.

## Getting started

Download the [latest Titan release](https://github.com/Rabiehw1/Titan/releases/latest).
Choose the standard x86-64 ZIP if you are unsure whether your processor supports AVX2.
Extract the entire archive and keep `titan-ipl.bin` beside `titan.exe`. Arcadia can
choose the package and manage updates for you.

Launch a disc from Arcadia or run `titan.exe --disc "D:\Games\Saturn\Game.cue"`.
Keep each CUE sheet beside its BIN files. Titan also reads CHD, CCD, MDS and ISO
images. Use `--fullscreen` to start in fullscreen or `--paused` to inspect a game
before emulation starts. Run `titan.exe --help` for all command-line options.

## Help and development

See [troubleshooting](TROUBLESHOOTING.md), [build instructions](COMPILING.md),
[changes](CHANGELOG.md) and [contribution guidelines](CONTRIBUTING.md).
Report [Titan issues](https://github.com/Rabiehw1/Titan/issues) with the build
version and steps to reproduce. Review session files for private paths before sharing.

## Credits

Titan builds on Ymir by StrikerX3 and its contributors. See [credits](CREDITS.md)
for upstream links, modification details and licensing.
