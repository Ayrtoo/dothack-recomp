<div align="center">

<p align="center">
  <img src="docs/assets/banner.png" alt=".hack//Recompilation" width="100%">
</p>

# .hack//Recompilation

### A native recompilation project for the original .hack//IMOQ quadrilogy

**INFECTION · MUTATION · OUTBREAK · QUARANTINE**

*Preserving the original PlayStation 2 experience while building a path toward native execution on modern systems.*

<a href="https://recomplauncher.com/game/dothack-recomp"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

</div>

---

> [!IMPORTANT]
> **All four `.hack//IMOQ` PAL games are playable natively on Windows at full feature parity** — **`.hack//INFECTION` (`SLES-52237`)**, **`.hack//MUTATION` (`SLES-52467`)**, **`.hack//OUTBREAK` (`SLES-52469`)**, and **`.hack//QUARANTINE` (`SLES-52468`)** — sharing one unified `PS2Recomp` runtime with:
> - **Hardware Vulkan GS & Modern Presentation**: 1x–4x internal scaling, 4x MSAA, 3D trilinear mipmaps, 16x anisotropic filtering, two-level Vulkan texture & persistent descriptor caching, double-buffered zero-copy Win32 GL interop, 4-tap SSAA + CAS sharpening (`--sharpness`), IGN deband dithering (`--dither`), gamma & post-FX presets (`--post-fx off|crt|vibrant`), opt-in **Depth- & HUD-Aware 60 FPS GPU motion-compensated 3D frame interpolation** (`--frame-interp`, `Ctrl+F4`), and async HD texture dumping / 128 MiB LRU packs (`--texture-pack`).
> - **True Hor+ Widescreen**: `4:3`, `16:10`, `16:9`, `21:9`, and `Auto` with aspect-correct 4:3 HUD/portraits/minimaps/menus, seamless edge-to-edge menu backdrops, full-width 3D battle VFX, and world-projected battle UI (HP bars, target reticles, `[ENEMY]` tags, damage numbers, speech bubbles).
> - **Full Audio + SPU2 Hardware DSP**: PSS MPEG2 A/V sync + SPU2 Gaussian interpolation, 16-bit AutoDMA `BVOL`/`MMIX`, smooth hardware sweeps, **hardware `NON` noise generator & `PMON` pitch modulation**, C1 soft-knee limiter, **24 kHz 39-tap FIR + full IIR/Comb/All-Pass SPU2 hardware reverb on both cores** (`SD_REV_MODE_SPACE`), `F3` mute, and Master Volume / Mute-on-Unfocus mixer.
> - **Controllers, QoL & Visual Save States**: XInput **and native zero-SDK PlayStation DualShock 4 / DualSense (+Edge) USB & Bluetooth HID + hot-plug reconnect + dual-motor rumble + lightbar status pulses**, couch `F2` chord (`PS/Guide` or `Select+R3`), Classic & Modern KB+M presets, **4-Tab `F2` Quick Settings (`Display` | `Audio & FX` | `Controls` | `States`) + interactive Controls Remapper**, Fast-Forward (`F4`/`` ` ``), Pause-on-Unfocus (`--pause-unfocused`), timestamped PNG screenshots (`F12`), **Instant Save States with embedded `240×120` thumbnails** (`F1` / `Shift+F1` / `Ctrl+1..5` LZ4 `PS2RSTAT`), and **shared virtual `mc0` Memory Card carryover (`Part 1 → Part 2 → Part 3 → Part 4`) with atomic writes + 5-copy rolling `.backups/`** + PS2 save importer (`tools/scripts/import_ps2_save.py`).
> - **Full PAL Multi-Language Pipeline (`En/Fr/De/It/Es`)**: `-DDOTHACK_PAL_LANG=E|F|G|I|S` with automatic relocation of all 62 SDK stubs and 36/36 (35/35 Quarantine) CyberConnect2 engine hooks across all 16 non-English PAL ELFs (end-to-end verified on French `HACK.01F`).
>
> See **[docs/LAUNCHING_AND_CLI.md](docs/LAUNCHING_AND_CLI.md)** for the complete multi-game launching guide, shared `mc0` & community PS2 save import, Save States, 60 FPS GPU interpolation, post-FX, DualSense/remapper controls, HD texture pack tools, `settings.ini` schema, environment variables, and PAL multi-language (`--lang E|F|G|I|S`) build instructions, and **[docs/60FPS_RESEARCH.md](docs/60FPS_RESEARCH.md)** for the `gcmn.prg` frame-rate reverse-engineering study.

## The IMOQ Games

The project supports the complete original four-game `.hack` quadrilogy released for the PlayStation 2.

| Game | Product IDs | Boot ELF | Native Executable | Current Project Status |
|---|---|---|---|---|
| **.hack//INFECTION Part 1** | `SLES-52237` (PAL) / `SLUS-20267` (US) | `HACK.01E` | `dothack-infection-recomp.exe` | ✅ **Playable natively on Windows (PAL)** |
| **.hack//MUTATION Part 2** | `SLES-52467` (PAL) / `SLUS-20562` (US) | `HACK.02E` | `dothack-mutation-recomp.exe` | ✅ **Playable natively on Windows (PAL)** |
| **.hack//OUTBREAK Part 3** | `SLES-52469` (PAL) / `SLUS-20563` (US) | `HACK.03E` | `dothack-outbreak-recomp.exe` | ✅ **Playable natively on Windows (PAL)** |
| **.hack//QUARANTINE Part 4** | `SLES-52468` (PAL) / `SLUS-20564` (US) | `HACK.04E` | `dothack-quarantine-recomp.exe` | ✅ **Playable natively on Windows (PAL)** |

## Status Legend

| Symbol | Meaning |
|:---:|---|
| ✅ | Working / verified |
| 🟡 | Partial, experimental, or currently in development |
| ❌ | Not working / not implemented |
| ➖ | Not started or not yet tested |

## Current Progress

### Per-Game Progress (Europe PAL — `En,Fr,De,Es,It`)

| Feature | INFECTION | MUTATION | OUTBREAK | QUARANTINE |
|---|:---:|:---:|:---:|:---:|
| Recompilation target generated (base + 4 MWo3 overlays) | ✅ | ✅ | ✅ | ✅ |
| Runtime boot / initialization | ✅ | ✅ | ✅ | ✅ |
| Initial logo sequence & PSS opening movie | ✅ | ✅ | ✅ | ✅ |
| PSS movie audio & A/V synchronization | ✅ | ✅ | ✅ | ✅ |
| Title screen, New Game / Load Game & ALTIMIT Desktop apps | ✅ | ✅ | ✅ | ✅ |
| Keyboard, interactive `F2` Controls Remapper, Modern KB+M, mouse camera, XInput & native Sony DS4/DualSense (+USB/BT rumble, hot-plug & lightbar) | ✅ | ✅ | ✅ | ✅ |
| 3D Gameplay (Root Towns, Chaos Gate, Fields, Combat, Dungeons, Cutscenes, Late-Game Servers `Δ/Θ/Λ/Σ/Ω`) | ✅ | ✅ | ✅ | ✅ |
| SPU2 Audio (ADPCM + AutoDMA, Gaussian interp, **Hardware `NON`/`PMON` + 24 kHz Reverb DSP**, `F3` mute) | ✅ | ✅ | ✅ | ✅ |
| Hardware Vulkan GS (1x–4x scale, 4x MSAA, mipmaps, 16x AF, 2-level tex/desc cache, double-buffered GL interop, CAS/Post-FX, **Depth+HUD 60 FPS GPU Interp**, HD packs) | ✅ | ✅ | ✅ | ✅ |
| Selectable Aspect Ratios (`4:3`/`16:10`/`16:9`/`21:9`/`Auto`) + 4:3 HUD, full-width 3D VFX & world-projected battle UI | ✅ | ✅ | ✅ | ✅ |
| 4-Tab `F2` Menu (`States` thumbnails + Remapper), couch `PS`/`Select+R3` chord, Fast-Forward (`F4`/`` ` ``), Pause-on-Unfocus, `F12` Screenshots & `settings.ini` | ✅ | ✅ | ✅ | ✅ |
| **Instant Save States** (`F1` / `Shift+F1` / `Ctrl+1..5` + `F2 → States` embedded `240×120` thumbnails) | ✅ | ✅ | ✅ | ✅ |
| Memory Card Save / Load (`mc0`) with **atomic writes + 5-copy rolling `.backups/`** & PS2 Save Importer (`.psv`/`.psu`/`.max`/`.cbs`/`.sps`/`.xps`) | ✅ | ✅ | ✅ | ✅ |
| Shared `mc0` IMOQ Clear-Data (`Data Flag`) conversion (`CONVERT` P1→P2→P3→P4) | ✅ | ✅ | ✅ | ✅ |

## Installation (Windows — Pre-Built Self-Contained Installers)

No compiler, Visual Studio, or external runtime dependencies are required if you use the pre-built Windows installers. Each installer bundles the compiled native executable, FFmpeg runtime DLLs, MSVC x64 CRT DLLs, launchers, and documentation — with **no copyrighted PS2 game assets, no save files, and no telemetry**.

### 1. Download & Verify Checksums (Recommended for Public Auditability)
Download the Setup `.exe` for the volume(s) you want and `SHA256SUMS.txt` from Releases:
- `dothack-infection-recomp-setup.exe` (`.hack//INFECTION` Part 1 — `SLES-52237`)
- `dothack-mutation-recomp-setup.exe` (`.hack//MUTATION` Part 2 — `SLES-52467`)
- `dothack-outbreak-recomp-setup.exe` (`.hack//OUTBREAK` Part 3 — `SLES-52469`)
- `dothack-quarantine-recomp-setup.exe` (`.hack//QUARANTINE` Part 4 — `SLES-52468`)

Verify the SHA-256 hash in PowerShell before running:
```powershell
Get-FileHash .\dothack-infection-recomp-setup.exe -Algorithm SHA256
# Compare output against SHA256SUMS.txt
```

**Prefer a plain folder?** `dothack-recomp-v<version>-windows-x64.zip` has all four games in one zip. [RecompLauncher](https://recomplauncher.com) installs it and sets each game up from your PAL `.iso`; on your own, add your game files as in step 3, or see [`dothack-recomp.exe`](docs/LAUNCHING_AND_CLI.md#one-program-for-all-four-games-dothack-recompexe).

### 2. Run the Installer
1. Double-click the Setup `.exe` (no administrator privileges required; installs per-user by default).
2. Choose an install folder and optionally check **Create a desktop shortcut**.

### 3. Add Your Own PAL PS2 Game Files
Because copyrighted disc assets are never distributed with this project, you must provide files from your own legally obtained PAL PS2 discs:
1. Extract your PAL disc image for the volume you installed:
   - **INFECTION (`SLES-52237`)** → `<InstallDir>\game\infection-pal\` (so `HACK.01E` and `DATA\` sit directly inside)
   - **MUTATION (`SLES-52467`)** → `<InstallDir>\game\mutation-pal\` (so `HACK.02E` and `DATA\` sit directly inside)
   - **OUTBREAK (`SLES-52469`)** → `<InstallDir>\game\outbreak-pal\` (so `HACK.03E` and `DATA\` sit directly inside)
   - **QUARANTINE (`SLES-52468`)** → `<InstallDir>\game\quarantine-pal\` (so `HACK.04E` and `DATA\` sit directly inside)
   - *(Optional)* You can also place `<title>-pal.iso` in that folder for direct ISO streaming.
2. **Sharing Saves Across Part 1 → Part 4 (`mc0`)**: By default, each installed game saves to `<InstallDir>\game\mc0\`. To carry over Clear-Data (`CONVERT`) across volumes automatically, point all four games at one shared folder via `--mc0 C:\path\to\shared_mc0` (or copy your `BESLES-52237DOTHACK` folder into the next volume's `game\mc0\`).

### 4. Launch & Configure
- Open **Play `.hack//<TITLE>`** from the Start Menu or Desktop shortcut (or run `Configure Display` to pick aspect ratio, resolution, fullscreen mode, and GPU scale).
- Press **`F2`** at any time in-game to adjust display, audio, controls, or save states.

---

## Quick Start — Launching & CLI (From Source Checkout)

> Full documentation: **[docs/LAUNCHING_AND_CLI.md](docs/LAUNCHING_AND_CLI.md)**

From the repository root on Windows (all 4 games share `%LOCALAPPDATA%\dothack-recomp\settings.ini` and auto-use `game\mc0\` when present for seamless IMOQ save carryover):

```powershell
# Unified multi-game launcher (-Game infection | mutation | outbreak | quarantine):
.\play_dothack.ps1 -Game mutation -Configure
.\play_dothack.ps1 -Game outbreak -Aspect 21:9 -Resolution 3440x1440 -Fullscreen -GsScale 3 -Msaa 4 -Aniso 16
.\play_dothack.ps1 -Game quarantine -Aspect 16:9 -Resolution 2560x1440 -Fullscreen -GsScale 3 -Msaa 4 -Aniso 16

# Dedicated per-game PowerShell launchers (all support -Configure, -Mc0, -Iso, and all CLI flags):
.\play_infection.ps1 -Configure
.\play_mutation.ps1
.\play_outbreak.ps1
.\play_quarantine.ps1

# Dedicated per-game Batch launchers (double-click or forward CLI flags directly):
.\play_infection.bat --aspect 21:9 --resolution 3440x1440 --fullscreen --gs-scale 3 --msaa 4 --aniso 16
.\play_mutation.bat --aspect 21:9 --resolution 3440x1440 --fullscreen --gs-scale 3 --msaa 4 --aniso 16
.\play_outbreak.bat --aspect 21:9 --resolution 3440x1440 --fullscreen --gs-scale 3 --msaa 4 --aniso 16
.\play_quarantine.bat --aspect 21:9 --resolution 3440x1440 --fullscreen --gs-scale 3 --msaa 4 --aniso 16
```

### Key In-Game Hotkeys

- **`F1` / `Shift+F1`** — Quick Save / Quick Load State · **`Ctrl+1..5`** — Select Save Slot (`1`–`5`)
- **`F2`** (or gamepad **`PS/Guide`** / **`Select+R3`**) — 4-Tab Quick Settings Menu (`Display` | `Audio & FX` | `Controls` | `States` with live save-state thumbnails + Interactive Controls Remapper; keyboard, mouse & gamepad navigable; auto-saved to `%LOCALAPPDATA%\dothack-recomp\settings.ini`)
- **`F3`** — Mute / Unmute Master Audio
- **`F4`** (or hold `` ` ``) — Fast-Forward (`2x` / `3x`) · **`Ctrl+F4`** — Cycle 60 FPS 3D GPU Frame Interpolation (`Off` / `60` / `Auto`)
- **`F5`** (or hold **Right Mouse Button**) — Mouse-Look Camera (`Esc` releases)
- **`F6`** — Cycle MSAA (`1x` / `2x` / `4x`) · **`F7`** — Cycle Aspect (`4:3` / `16:10` / `16:9` / `21:9` / `Auto`) · **`F8`** — Cycle GPU Scale (`1x`–`4x`)
- **`F9`** — Cycle FPS Cap · **`F10`** — Cycle Filter (`Sharp` / `Bilinear` / `Nearest`) · **`F11`** / **`Alt+Enter`** — Borderless Fullscreen
- **`F12`** — Save Timestamped Screenshot (PNG to `%LOCALAPPDATA%\dothack-recomp\screenshots\`)

## Project Goals

`.hack//Recompilation` aims to provide a maintainable native recompilation of the complete IMOQ series while keeping an accurate 4:3/50 Hz baseline alongside optional modern visual and control enhancements.

| Goal | Status |
|---|:---:|
| Accurate original 4:3 presentation & CPU GS baseline | ✅ |
| Generalized PSS movie playback & audio sync | ✅ |
| Keyboard, mouse camera & modern gamepad (+XInput rumble) | ✅ |
| Main-menu, ALTIMIT Desktop, and 3D gameplay compatibility | ✅ |
| Memory Card save / load (`mc0`) | ✅ |
| Configurable internal resolution scaling (Vulkan 1x–4x + 4x MSAA + mipmaps) | ✅ |
| Selectable output resolutions (`800×600` up to `3840×2160` / `3440×1440` + custom) | ✅ |
| True Hor+ widescreen (`16:10`, `16:9`, `21:9`, `Auto`) without stretching | ✅ |
| Widescreen-aware 4:3 HUD, minimaps & world-projected battle UI | ✅ |
| Complete PAL IMOQ quadrilogy (INFECTION, MUTATION, OUTBREAK, QUARANTINE) + shared `mc0` | ✅ |
| Full-campaign playthrough verification & US (`SLUS`) region support | 🟡 |

## Building & Reproducing Installers (Windows / MSVC 14.44)

Clone the repository (everything is self-contained — no submodules required):

```cmd
git clone https://github.com/Ayrtoo/dothack-recomp.git
cd dothack-recomp
```

From the repository root (no Vulkan SDK required):

```cmd
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" -vcvars_ver=14.44
cmake -S . -B build/app -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/app --target dothack_all --parallel 4
```

*(Note: If parallel post-build FFmpeg DLL copying hits a file-copy race on the final link step, re-run the build command with `--parallel 1`.)*

All four sibling Release executables are emitted into `build/app/extern/PS2Recomp/ps2xRuntime/` sharing a single `ps2_runtime` static library:
- `dothack-infection-recomp.exe` (target `ps2EntryRunner`)
- `dothack-mutation-recomp.exe` (target `dothack_mutation`)
- `dothack-outbreak-recomp.exe` (target `dothack_outbreak`)
- `dothack-quarantine-recomp.exe` (target `dothack_quarantine`)

### Reproducing the Windows Setup Installers (Public Auditability)

To independently rebuild the four Setup `.exe` installers from source and verify they match release hashes/contents (requires [Inno Setup](https://jrsoftware.org/isinfo.php)):

```powershell
.\packaging\windows\build_installers.ps1 -OutDir dist\installers
```

This runs [packaging/windows/dothack_installer.iss](packaging/windows/dothack_installer.iss), generates `SHA256SUMS.txt`, and scans the resulting installers to confirm zero local/user paths are embedded.

To build the all-in-one zip (all four games, no installer, with `recomplauncher.json` and the third-party licenses), run this after the installers so both end up in the same `SHA256SUMS.txt`:

```powershell
.\packaging\windows\build_zip.ps1 -OutDir dist\installers
```

See [docs/LAUNCHING_AND_CLI.md](docs/LAUNCHING_AND_CLI.md#13-building-regenerating--running-tests-on-windows) for individual targets, PAL recompilation pipeline (`tools/scripts/build_pal_pipeline.py`), and unit-test commands.

## Project Structure

```text
dothack-recomp/
├── build/
│   ├── app/                      # 4-game native executables + shared ps2_runtime build tree
│   └── tools/                    # Recompiler (ps2_analyzer / ps2_recomp) & ps2x_tests build tree
├── config/pal/                   # Per-game PAL recompiler & overlay configs (infection..quarantine)
├── docs/
│   ├── LAUNCHING_AND_CLI.md      # Complete multi-game launcher, CLI, mc0, hotkey, HD pack & INI ref
│   └── 60FPS_RESEARCH.md         # gcmn.prg 30 FPS vs 60 FPS reverse-engineering findings
├── extern/
│   └── PS2Recomp/                # Vendored project PS2Recomp runtime/recompiler fork
├── game/                         # User-provided PAL ISOs, extracted disc files & shared game/mc0/
├── generated/pal/                # Generated base + 4 MWo3 overlay sources for all 4 PAL games
├── include/dothack/
│   └── imoq_hooks.h              # Parameterized CyberConnect2 engine hook configuration
├── packaging/licenses/           # Third-party licenses shipped in the all-in-one zip
├── packaging/windows/            # Inno Setup installer script & builder, all-in-one zip builder
├── src/
│   ├── launcher/                 # dothack-recomp.exe: unpacks a PAL .iso & starts the chosen game
│   ├── overlay_linker.cpp        # Shared IMOQ hooks (Hor+ 3D, 4:3 HUD/minimaps, battle UI, IOP free)
│   └── games/                    # Per-game hook tables (infection/mutation/outbreak/quarantine)
├── tools/scripts/
│   ├── build_pal_pipeline.py     # Parameterized IMOQ PAL extraction/analysis/recomp pipeline (--lang E|F|G|I|S)
│   ├── find_pal_symbols.py       # Relocation-invariant MIPS SDK/engine symbol locator
│   ├── import_ps2_save.py        # Community PS2 save importer (.psv/.psu/.max/.cbs/.sps/.xps -> PAL mc0)
│   ├── hd_texture_catalog.py     # Cross-game HD texture pack audit, dedup, skeleton & manifest CLI
│   └── pal_profiles/             # Per-game PAL JSON profiles (infection..quarantine)
├── play_dothack.ps1              # Unified multi-game PowerShell launcher (-Game ... -Configure)
├── play_{infection,mutation,outbreak,quarantine}.{ps1,bat}
└── README.md
```

## PS2Recomp

This project uses **PS2Recomp** (vendored directly under `extern/PS2Recomp`) with a hardware Vulkan GS backend, deterministic SPIR-V shaders, Win32 Vulkan-to-OpenGL interop, persistent pipeline cache, and XInput/raylib host integration.

## Roadmap

### Phase 1 — INFECTION Boot Foundation

- [x] Generate and run the INFECTION recompilation target (base + overlays).
- [x] Establish stable EE scheduling, IOP/SPU2 audio, and PSS movie A/V sync.
- [x] Render accurate native 4:3 PS2 output.

### Phase 2 — Playable INFECTION

- [x] Reach the title screen, ALTIMIT Desktop apps, and full 3D gameplay.
- [x] Implement keyboard, mouse-camera, and gamepad (+XInput rumble) input.
- [x] Validate Mac Anu, Field, Combat, Skills, Dungeons, Cutscenes, and Memory Card save/load.
- [ ] Complete full-campaign playthrough verification through final boss & post-game.

### Phase 3 — Modern Visual & UX Enhancements

- [x] Hardware Vulkan GS backend with 1x–4x internal scaling, 4x MSAA, 3D trilinear mipmaps, 16x anisotropic filtering, two-level texture & persistent descriptor caches, double-buffered zero-copy GL interop, CAS/CRT/Vibrant post-FX + IGN dithering, opt-in Depth- & HUD-Aware 60 FPS GPU motion-compensated 3D interpolation, and async HD texture dumping / 128 MiB LRU packs + catalog tool.
- [x] True Hor+ widescreen (`16:10`, `16:9`, `21:9`, `Auto`) with aspect-correct 4:3 HUD, minimaps, edge-to-edge menu backdrops, full-width 3D VFX, and world-projected battle UI.
- [x] 4-Tab `F2` in-game settings overlay (`States` visual thumbnail manager + interactive Controls Remapper, couch `PS`/`Select+R3` chord), Fast-Forward (`F4`/`` ` ``), Pause-on-Unfocus, `F12` timestamped PNG screenshots, HUD toasts, `F3` audio mute + volume/unfocus mixer, `-Configure` launcher picker, and persistent `settings.ini`.
- [x] Native zero-SDK PlayStation DualShock 4 & DualSense (+Edge) USB/Bluetooth HID input + hot-plug reconnect + dual-motor rumble + lightbar status pulses alongside XInput, Modern KB+M preset (`--control-preset kbm`), and `[controls]` remapping.
- [x] SPU2 4-point Gaussian interpolation, 16-bit AutoDMA `BVOL`/`MMIX` routing, smooth hardware volume sweeps, hardware `NON` noise generator & `PMON` pitch modulation, C1-continuous soft-knee limiting, and full 24 kHz 39-tap FIR + IIR/Comb/All-Pass SPU2 hardware reverb DSP (`SD_REV_MODE_SPACE`).
- [x] Instant Save States (`F1` / `Shift+F1` / `Ctrl+1..5` + `F2 → States`) with LZ4-compressed `PS2RSTAT` containers, embedded `240×120` RGBA thumbnails, complete EE/IOP/SPU2/VU/GS/overlay state capture, and atomic `mc0` writes with a 5-copy rolling `.backups/` ring.

### Phase 4 — Complete IMOQ Support

- [x] Generalize the PAL recompilation pipeline, CMake multi-target build, and parameterized CyberConnect2 hooks for all four titles.
- [x] Bring `.hack//MUTATION` (`SLES-52467`), `.hack//OUTBREAK` (`SLES-52469`), and `.hack//QUARANTINE` (`SLES-52468`) to full native Windows feature parity with `.hack//INFECTION` (`SLES-52237`), including shared `mc0` inter-game save-data conversion (`CONVERT`).
- [ ] Add US (`SLUS-20267` / `SLUS-20562` / `SLUS-20563` / `SLUS-20564`) region parity alongside PAL.
- [ ] Complete full-campaign end-to-end playthrough verification across all four volumes.

## Game Files

**No copyrighted game data should be distributed with this repository.**

Users are expected to provide their own legally obtained game files from the original PlayStation 2 releases. Generated code, configuration, runtime work, and reverse-engineering information should be kept separate from copyrighted disc assets wherever possible.

## Legal

`.hack//Recompilation` is an independent preservation, research, and compatibility project.

`.hack`, the IMOQ games, their characters, artwork, audio, video, code, trademarks, and other original assets are the property of their respective rights holders. This project is not affiliated with or endorsed by CyberConnect2, Bandai/Bandai Namco, Sony Interactive Entertainment, or other rights holders.

The project does not aim to distribute original game disc images or copyrighted game assets.

## Credits and Acknowledgements

- **CyberConnect2** — original developer of the `.hack` games.
- **Bandai** — original publisher of the North American IMOQ releases.
- **PS2Recomp contributors** — the recompilation framework and runtime that form the technical base of this project.
- **dothacktranslate** — `.hack//Recompilation` development and project-specific PS2Recomp work.

---

<div align="center">

### .hack//Recompilation

**INFECTION · MUTATION · OUTBREAK · QUARANTINE**

</div>
