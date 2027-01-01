<div align="center">

<p align="center">
  <img src="docs/assets/banner.png" alt=".hack//Recompilation" width="100%">
</p>

# .hack//Recompilation

### Native Windows static recompilation of the original `.hack//IMOQ` PS2 quadrilogy

**INFECTION · MUTATION · OUTBREAK · QUARANTINE**

<a href="https://recomplauncher.com/game/dothack-recomp"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

</div>

---

> [!IMPORTANT]
> **European (PAL) PS2 ROMs Required:** All four games were built, run, and tested exclusively using the **European (PAL) `En,Fr,De,Es,It` PlayStation 2 releases** (`SLES-52237`, `SLES-52467`, `SLES-52469`, `SLES-52468`). US/NTSC (`SLUS-*`) and Japanese (`SLPS-*`) discs are **not** currently supported.
>
> **No copyrighted game data is distributed with this project.** You must supply files from your own legally obtained PAL PS2 discs.

## Supported Games (Europe / PAL)

| Volume | PAL Serial | Boot ELF | Native Executable | Status |
|---|---|---|---|---|
| **.hack//INFECTION** (Part 1) | `SLES-52237` | `HACK.01E` | `dothack-infection-recomp.exe` | ✅ Playable on Windows |
| **.hack//MUTATION** (Part 2) | `SLES-52467` | `HACK.02E` | `dothack-mutation-recomp.exe` | ✅ Playable on Windows |
| **.hack//OUTBREAK** (Part 3) | `SLES-52469` | `HACK.03E` | `dothack-outbreak-recomp.exe` | ✅ Playable on Windows |
| **.hack//QUARANTINE** (Part 4) | `SLES-52468` | `HACK.04E` | `dothack-quarantine-recomp.exe` | ✅ Playable on Windows |

## Highlights

- **Hardware Vulkan GS:** 1x–4x internal resolution scaling, 4x MSAA, 3D trilinear mipmaps, 16x anisotropic filtering, zero-copy Win32 Vulkan↔GL interop, CAS sharpening / CRT / Vibrant post-FX, opt-in depth+HUD-aware **60 FPS GPU 3D frame interpolation** (`Ctrl+F4`), and HD PNG texture replacement packs.
- **True Hor+ Widescreen:** `4:3`, `16:10`, `16:9`, `21:9`, and `Auto` with aspect-correct 4:3 HUD/portraits/minimaps, edge-to-edge menu backdrops, and world-projected 3D battle UI.
- **Full Audio & SPU2 DSP:** Synchronized PSS MPEG2 FMVs, Gaussian interpolation, hardware noise/pitch modulation, and 24 kHz SPU2 hardware reverb.
- **Modern Controls, QoL & Saves:** XInput + native Sony DualShock 4 / DualSense USB & Bluetooth HID (rumble + lightbar), Classic & Modern KB+M presets, interactive `F2` Quick Settings & Controls Remapper, Instant Save States with thumbnails (`F1` / `Shift+F1`), Fast-Forward (`F4`), and shared `mc0` Memory Card carryover (`Part 1 → Part 4`) with rolling backups.
- **PAL Multi-Language Builds:** Source builds support English, French, German, Italian, and Spanish (`-DDOTHACK_PAL_LANG=E|F|G|I|S`).

See **[docs/LAUNCHING_AND_CLI.md](docs/LAUNCHING_AND_CLI.md)** for the full CLI, launcher, hotkey, `settings.ini`, HD texture pack, and PS2 save importer reference, and **[docs/60FPS_RESEARCH.md](docs/60FPS_RESEARCH.md)** for frame-rate notes.

## Installation (Windows)

Download the latest release from **[Releases](https://github.com/Ayrtoo/dothack-recomp/releases)** (no compiler or external runtimes required).

### Option A — RecompLauncher / All-in-One Portable Zip (Easiest)
1. Install through **[RecompLauncher](https://recomplauncher.com)** (or extract `dothack-recomp-v<version>-windows-x64.zip`).
2. Select your European (PAL) `.iso` for each volume — `dothack-recomp.exe` validates the disc, unpacks its files, shares `mc0` across all four volumes, and launches directly into the game.

### Option B — Standalone Per-Volume Setup Installers
1. Verify checksums against `SHA256SUMS.txt` (`Get-FileHash .\dothack-infection-recomp-setup.exe -Algorithm SHA256`).
2. Run `dothack-<volume>-recomp-setup.exe` (per-user install, no admin required).
3. Extract your European (PAL) PS2 disc into `<InstallDir>\game\<volume>-pal\` so `HACK.01E`–`HACK.04E` and `DATA\` sit directly inside.
4. Launch **Play** from the Start Menu or Desktop shortcut (or run `Configure Display`). To share saves across Part 1 → Part 4, pass `--mc0 C:\path\to\shared_mc0`.

### Key In-Game Hotkeys

| Key | Action |
|---|---|
| `F2` (or `PS/Guide` / `Select+R3`) | Quick Settings Overlay (`Display` · `Audio & FX` · `Controls` · `States`) |
| `F1` / `Shift+F1` / `Ctrl+1..5` | Quick Save / Quick Load State / Select Slot |
| `F3` / `F4` (or hold `` ` ``) | Mute Audio / Fast-Forward (`2x`–`3x`) |
| `Ctrl+F4` / `F5` (or hold RMB) | Cycle 60 FPS 3D Interpolation / Mouse-Look Camera |
| `F6` / `F7` / `F8` / `F11` / `F12` | Cycle MSAA / Aspect / GPU Scale / Fullscreen / PNG Screenshot |

## Building & Packaging from Source (Windows / MSVC 14.44)

Everything is self-contained (vendored `extern/PS2Recomp`, no Vulkan SDK required):

```cmd
git clone https://github.com/Ayrtoo/dothack-recomp.git
cd dothack-recomp
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" -vcvars_ver=14.44
```

1. Place your European (PAL) disc files (`HACK.01E`–`HACK.04E` and `PRG_PR\*.PRG`) in `game\<volume>-pal\` and generate the recompiled sources:
   ```powershell
   python tools\scripts\build_pal_pipeline.py --game all
   ```
2. Configure and build all four games + `dothack-recomp.exe` (version is read from `CMakeLists.txt`):
   ```cmd
   cmake -S . -B build/app -G Ninja -DCMAKE_BUILD_TYPE=Release
   cmake --build build/app --target dothack_all --parallel 4
   ```
   *(If a parallel post-build DLL copy races on the final link, re-run with `--parallel 1`.)*
3. *(Optional)* Rebuild the reproducible Windows Setup installers (requires Inno Setup) and the all-in-one portable zip into the same `SHA256SUMS.txt`:
   ```powershell
   .\packaging\windows\build_installers.ps1 -OutDir dist\installers
   .\packaging\windows\build_zip.ps1 -OutDir dist\installers
   ```

See [docs/LAUNCHING_AND_CLI.md](docs/LAUNCHING_AND_CLI.md#13-building-regenerating--running-tests-on-windows) for individual targets, non-English PAL languages, and unit tests.

## Legal & Credits

`.hack//Recompilation` is an independent preservation and compatibility project and is not affiliated with or endorsed by CyberConnect2, Bandai Namco, Sony Interactive Entertainment, or other rights holders. No copyrighted disc images or game assets are included.

- **CyberConnect2** & **Bandai** — original `.hack` creators and publishers.
- **PS2Recomp contributors** — static recompilation framework and runtime base.
- **Contributors** — project-specific PS2Recomp work, engine hooks, Vulkan GS backend, and RecompLauncher integration.
