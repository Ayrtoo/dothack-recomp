# Launching & CLI Reference — `.hack//IMOQ` Quadrilogy (Europe / PAL)

> [!IMPORTANT]
> **European (PAL) Discs Only:** This recompilation was built, run, and tested exclusively using the **European (PAL) PlayStation 2 releases** listed below (`En,Fr,De,Es,It`). US/NTSC (`SLUS-*`) and Japanese (`SLPS-*`) disc images are **not** supported.

This document covers all ways to launch, configure, control, customize, share Memory Card saves across, and build the native Windows static recompilations of the complete **`.hack//IMOQ` PAL quadrilogy**:

- **`.hack//INFECTION` (Part 1)** — `SLES-52237` · `game\infection-pal\HACK.01E` · `dothack-infection-recomp.exe`
- **`.hack//MUTATION` (Part 2)** — `SLES-52467` · `game\mutation-pal\HACK.02E` · `dothack-mutation-recomp.exe`
- **`.hack//OUTBREAK` (Part 3)** — `SLES-52469` · `game\outbreak-pal\HACK.03E` · `dothack-outbreak-recomp.exe`
- **`.hack//QUARANTINE` (Part 4)** — `SLES-52468` · `game\quarantine-pal\HACK.04E` · `dothack-quarantine-recomp.exe`

---

## Table of Contents

1. [Quick Start (All 4 IMOQ Games)](#1-quick-start-all-4-imoq-games)
2. [Recommended Presets by Monitor](#2-recommended-presets-by-monitor)
3. [PowerShell Launchers (`play_dothack.ps1` & `play_<game>.ps1`)](#3-powershell-launchers-play_dothackps1--play_gameps1)
4. [Batch Launchers (`play_<game>.bat`)](#4-batch-launchers-play_gamebat)
5. [Direct Binary CLI Reference (`dothack-<game>-recomp.exe`)](#5-direct-binary-cli-reference-dothack-game-recompexe)
6. [Shared `mc0` Virtual Memory Card & IMOQ Save-Data Conversion](#6-shared-mc0-virtual-memory-card--imoq-save-data-conversion)
7. [In-Game Quick Settings Menu (`F2`) & Hotkeys](#7-in-game-quick-settings-menu-f2--hotkeys)
8. [Controls, Native DualSense/DS4, Modern KB+M & Interactive Remapper](#8-controls-native-dualsenseds4-modern-kbm--interactive-remapper)
9. [HD Texture Dumping & Replacement Packs](#9-hd-texture-dumping--replacement-packs)
10. [Persistent Settings (`settings.ini`) & File Locations](#10-persistent-settings-settingsini--file-locations)
11. [Environment Variables Reference](#11-environment-variables-reference)
12. [Ultrawide / VRR Monitor Check & 60 FPS GPU Interpolation Notes](#12-ultrawide--vrr-monitor-check--60-fps-gpu-interpolation-notes)
13. [Building, Regenerating & Running Tests on Windows](#13-building-regenerating--running-tests-on-windows)

---

## 1. Quick Start (All 4 IMOQ Games)

Run any of the following from the repository root (`dothack-recomp/`):

- **Unified Multi-Game Launcher (`play_dothack.ps1`):**
  ```powershell
  .\play_dothack.ps1 -Game infection  -Configure
  .\play_dothack.ps1 -Game mutation   -Aspect 21:9 -Resolution 3440x1440 -Fullscreen -GsScale 3 -Msaa 4 -Aniso 16
  .\play_dothack.ps1 -Game outbreak   -Aspect 21:9 -Resolution 3440x1440 -Fullscreen -GsScale 3 -Msaa 4 -Aniso 16
  .\play_dothack.ps1 -Game quarantine -Aspect 21:9 -Resolution 3440x1440 -Fullscreen -GsScale 3 -Msaa 4 -Aniso 16
  ```

- **Interactive Display & Resolution Picker (recommended on first run, shared across all 4 games):**
  ```powershell
  .\play_infection.ps1 -Configure   # or play_mutation.ps1 / play_outbreak.ps1 / play_quarantine.ps1
  ```
  Detects your primary monitor resolution, lets you choose **Aspect Ratio**, **Output Resolution** (presets or custom `WxH`), **Display Mode**, and **Internal GPU Render Scale**, merges your choices into `%LOCALAPPDATA%\dothack-recomp\settings.ini` (preserving your `[audio]`, `[input]`, and `[controls]` settings), and launches the chosen game.

- **Standard Launch (uses saved `settings.ini`, or defaults to `4:3`, Vulkan 2x, 4x MSAA, 16x AF, 60 Hz):**
  ```powershell
  .\play_infection.ps1
  .\play_mutation.ps1
  .\play_outbreak.ps1
  .\play_quarantine.ps1
  ```
  Or double-click **`play_infection.bat`**, **`play_mutation.bat`**, **`play_outbreak.bat`**, or **`play_quarantine.bat`** in File Explorer.

- **Change Anything Live In-Game:**
  Press **`F2`** (or **`PS/Guide`** / **`Select+R3`** on a gamepad) anytime to open the 4-Tab Quick Settings overlay (**`Display`** | **`Audio & FX`** | **`Controls`** | **`States`** with live save-state thumbnails + Interactive Controls Remapper, navigable with keyboard, mouse, or gamepad). Press **`F1`** / **`Shift+F1`** for Instant Save/Load States (`Ctrl+1..5` selects slot), **`F3`** to mute/unmute audio, **`F4`** (or hold `` ` ``) for Fast-Forward (`2x`/`3x`), **`Ctrl+F4`** for opt-in Depth+HUD-aware 60 FPS GPU 3D frame interpolation, and **`F12`** for a timestamped PNG screenshot. Changes take effect immediately and auto-save to `settings.ini`.

---

## 2. Recommended Presets by Monitor

All examples below work identically with `.\play_infection.ps1`, `.\play_mutation.ps1`, `.\play_outbreak.ps1`, `.\play_quarantine.ps1`, or `.\play_dothack.ps1 -Game <name>`:

| Monitor / Use Case | PowerShell Command | Direct Binary / `.bat` Flags |
|---|---|---|
| **3440×1440 Ultrawide (21:9) — Best Quality** | `.\play_dothack.ps1 -Game mutation -Aspect 21:9 -Resolution 3440x1440 -Fullscreen -GsScale 3 -Msaa 4 -Aniso 16` | `--aspect 21:9 --resolution 3440x1440 --fullscreen --gs-scale 3 --msaa 4 --aniso 16` |
| **3440×1440 Ultrawide (21:9) — Balanced / High Headroom** | `.\play_dothack.ps1 -Game outbreak -Aspect 21:9 -Resolution 3440x1440 -Fullscreen -GsScale 2 -Msaa 4 -Aniso 16` | `--aspect 21:9 --resolution 3440x1440 --fullscreen --gs-scale 2 --msaa 4 --aniso 16` |
| **3440×1440 Ultrawide + Modern KB+M + Mute Unfocused** | `.\play_dothack.ps1 -Game quarantine -Aspect 21:9 -Resolution 3440x1440 -Fullscreen -GsScale 3 -Msaa 4 -Aniso 16 -ControlPreset kbm -MuteUnfocused` | `--aspect 21:9 --resolution 3440x1440 --fullscreen --gs-scale 3 --msaa 4 --aniso 16 --control-preset kbm --mute-unfocused` |
| **2560×1440 QHD (16:9)** | `.\play_infection.ps1 -Aspect 16:9 -Resolution 2560x1440 -Fullscreen -GsScale 3 -Msaa 4 -Aniso 16` | `--aspect 16:9 --resolution 2560x1440 --fullscreen --gs-scale 3 --msaa 4 --aniso 16` |
| **1920×1080 Full HD (16:9)** | `.\play_infection.ps1 -Aspect 16:9 -Resolution 1920x1080 -Fullscreen -GsScale 2 -Msaa 4 -Aniso 16` | `--aspect 16:9 --resolution 1920x1080 --fullscreen --gs-scale 2 --msaa 4 --aniso 16` |
| **1920×1200 / 2560×1600 (16:10 Laptop / Handheld)** | `.\play_infection.ps1 -Aspect 16:10 -Resolution 1920x1200 -Fullscreen -GsScale 2 -Msaa 4 -Aniso 16` | `--aspect 16:10 --resolution 1920x1200 --fullscreen --gs-scale 2 --msaa 4 --aniso 16` |
| **Auto-Fit Any Window / Monitor** | `.\play_infection.ps1 -Aspect auto -Fullscreen -GsScale 2 -Msaa 4 -Aniso 16` | `--aspect auto --fullscreen --gs-scale 2 --msaa 4 --aniso 16` |
| **Authentic PS2 4:3 (Crisp Upscaled)** | `.\play_infection.ps1 -Aspect 4:3 -Resolution 1440x1080 -GsScale 2 -Msaa 4 -Aniso 16` | `--aspect 4:3 --resolution 1440x1080 --gs-scale 2 --msaa 4 --aniso 16` |
| **Authentic PAL 50 Hz Baseline (CPU Software GS)** | `.\play_infection.ps1 -Gs cpu -Aspect 4:3 -VsyncHz 50 -Filter nearest` | `--gs cpu --aspect 4:3 --vsync-hz 50 --filter nearest` |

> [!TIP]
> **Aspect Ratio vs. Output Resolution vs. Internal Scale:**
> - **Aspect Ratio (`--aspect`)** sets the 3D camera FOV (Hor+ widescreen) and display framing (`4:3`, `16:10`, `16:9`, `21:9`, `auto`). Pure 2D screens (Logos, Title, ALTIMIT Desktop) stay cleanly pillarboxed at 4:3 automatically, while 3D gameplay menus (`PERSONAL`, `PARTY`, `Chaos Gate`) extend their translucent backdrop edge-to-edge with aspect-correct 4:3 UI panels on top.
> - **Output Resolution (`--resolution`)** sets the window dimensions (e.g. `3440x1440`, `2560x1440`, `1920x1080`, `1440x1080`). You can combine them freely—for example, `4:3` or `16:9` pillarboxed inside a `3440x1440` fullscreen display, or `21:9` filling edge-to-edge.
> - **Internal Scale (`--gs-scale 1..4`)** sets the Vulkan PS2 framebuffer supersampling multiplier (`2x` = `1024×1024` in 4:3 / `2048×1024` in 21:9; `3x` = `3072×1536` in 21:9).

---

## 3. PowerShell Launchers (`play_dothack.ps1` & `play_<game>.ps1`)

`play_dothack.ps1` accepts `-Game infection|mutation|outbreak|quarantine` (default `infection`), clears stale `DOTHACK_*` environment variables, validates parameters, optionally runs `-Configure`, and launches the matching native executable + boot ELF. The four convenience scripts (`play_infection.ps1`, `play_mutation.ps1`, `play_outbreak.ps1`, `play_quarantine.ps1`) expose the exact same switches pre-bound to their respective game.

```powershell
.\play_dothack.ps1 -Game <infection|mutation|outbreak|quarantine> [parameters]
.\play_<game>.ps1 [parameters]
```

| Parameter | Alias(es) | Accepted Values | Description |
|---|---|---|---|
| `-Game` | — | `infection`, `mutation`, `outbreak`, `quarantine` | (`play_dothack.ps1` only) Select which IMOQ volume to launch. |
| `-Configure` | `-SelectDisplay` | Switch | Interactive pre-launch picker for Aspect Ratio, Resolution, Fullscreen/Windowed, and GPU Scale (merges into `settings.ini`). |
| `-Help` | — | Switch | Prints binary `--help` usage text and exits. |
| `-Mc0` | — | Directory path | Override Virtual Memory Card 0 (`mc0:`) directory for saves / IMOQ save conversion. |
| `-Iso` | — | File path | Explicitly specify the PS2 disc ISO path for CD/DVD streaming (normally auto-discovered). |
| `-Aspect` | — | `4:3`, `16:10`, `16:9`, `21:9`, `auto` | Display & 3D Hor+ aspect ratio. |
| `-HudAspect` | — | `4:3`, `stretch` | 2D HUD, portraits, minimaps, and menus aspect in widescreen (`4:3` default). |
| `-Resolution` | `-WindowSize`, `-Res` | `WxH` or `W:H` (`640..7680` × `480..4320`) | Initial window/output resolution (e.g. `3440x1440`, `2560x1440`). |
| `-Fullscreen` / `-NoFullscreen` | — | Switch | Start in native borderless fullscreen or force windowed mode. |
| `-Gs` | — | `auto`, `vulkan`, `cpu` | GS rasterizer backend (`auto` prefers Vulkan with CPU fallback). |
| `-GsScale` | — | `1`..`4` | Vulkan internal resolution scale (`2` default; `3` recommended for 1440p/ultrawide). |
| `-Msaa` | — | `1`, `2`, `4` | Vulkan hardware MSAA sample count (`4` default when supported). |
| `-Mipmaps` / `-NoMipmaps` | — | Switch | Enable/disable GPU trilinear mipmaps on 3D textures (default on). |
| `-Aniso` | — | `1`, `2`, `4`, `8`, `16` | Vulkan hardware anisotropic texture filtering (`16` default, clamped to GPU max). |
| `-TexturePack` | — | Directory path | Load optional HD PNG replacement textures from `<dir>` (scanned recursively). |
| `-DumpTextures` | — | Directory path | Dump unique decoded VRAM textures as `<hash>_<W>x<H>.png` into `<dir>`. |
| `-Filter` | — | `sharp`, `bilinear`, `nearest` | Final presentation scaling filter (`sharp` default, 4-tap rotated-grid SSAA + CAS). |
| `-FrameInterp` | — | `off`, `60`, `on`, `auto` | Opt-in GPU motion-compensated 3D frame interpolation (`off` default; `Ctrl+F4` cycles live). |
| `-Sharpness` | — | `0`..`100` | Destination-pitch CAS sharpening strength percentage (`28` default). |
| `-Dither` / `-NoDither` | — | Switch | Enable/disable Interleaved Gradient Noise (IGN) deband dithering (default on). |
| `-Gamma` | — | `0.80`..`1.30` | Display gamma curve adjustment (`1.00` default). |
| `-PostFx` | — | `off`, `crt`, `vibrant` | Optional post-processing shader preset (`off` default). |
| `-PauseUnfocused` / `-NoPauseUnfocused` | — | Switch | Pause emulation when the game window loses focus. |
| `-FastForwardSpeed` | — | `2`, `3` | Fast-forward multiplier for `F4` toggle / `` ` `` hold (`2` default). |
| `-Fps` | — | `0` (uncapped) or `15`..`1000` | Host display presentation FPS cap (`60` default). |
| `-Vsync` / `-NoVsync` | — | Switch | Enable/disable OpenGL swap-interval VSync (`-NoVsync` recommended for FreeSync/G-Sync). |
| `-VsyncHz` | — | `30`..`120` | Guest VBlank rate in Hz (`50` = PAL native, `60` = NTSC-parity smooth default). |
| `-Volume` | — | `0`..`100` | Master audio volume percentage (`100` default). |
| `-Mute` / `-NoMute` | — | Switch | Start muted or unmuted (toggle anytime with `F3`). |
| `-MuteUnfocused` / `-NoMuteUnfocused` | — | Switch | Automatically mute audio while the game window is unfocused. |
| `-ControlPreset` | — | `classic`, `kbm` | Keyboard/mouse control layout (`classic` or `kbm` Modern KB+M combat preset). |
| `-Rumble` / `-NoRumble` | — | Switch | Enable/disable XInput gamepad vibration (default on). |
| `-Deadzone` | — | `0.0`..`0.5` | Gamepad radial analog stick deadzone (`0.12` default). |
| `-MouseCamera` / `-NoMouseCamera` | — | Switch | Start with captured mouse-look camera (RMB hold always orbits). |
| `-MouseSensitivity` | — | `0.1`..`5.0` | Mouse-look sensitivity multiplier (`1.0` default). |
| `-MouseInvertY` / `-NoMouseInvertY` | — | Switch | Invert vertical mouse-look axis. |
| `-NoSaveSettings` | — | Switch | Prevent writing interactive/configurator changes to `settings.ini`. |
| `-Turbo` | — | Switch | Run guest execution unthrottled. |
| `-Profile` | — | Switch | Enable runtime frame/GS profiling logs on `stderr`. |

---

## 4. Batch Launchers (`play_<game>.bat`)

Each game has a standalone Windows batch launcher (`play_infection.bat`, `play_mutation.bat`, `play_outbreak.bat`, `play_quarantine.bat`) that prints a quick controls/hotkeys summary and forwards any CLI arguments straight to its native executable:

```bat
play_infection.bat
play_mutation.bat --aspect 21:9 --resolution 3440x1440 --fullscreen --gs-scale 3 --msaa 4 --aniso 16
play_outbreak.bat --control-preset kbm --volume 80 --mute-unfocused --mc0 C:\my_shared_mc0
play_quarantine.bat --texture-pack C:\path\to\hd_textures
play_quarantine.bat --help
```

To invoke the interactive pre-launch display picker from `cmd.exe`:

```bat
powershell -ExecutionPolicy Bypass -File play_dothack.ps1 -Game mutation -Configure
```

---

## 5. Direct Binary CLI Reference (`dothack-<game>-recomp.exe`)

All four sibling Release binaries live in `build\app\extern\PS2Recomp\ps2xRuntime\`:
- `dothack-infection-recomp.exe` (default ELF: `game\infection-pal\HACK.01E`)
- `dothack-mutation-recomp.exe` (default ELF: `game\mutation-pal\HACK.02E`)
- `dothack-outbreak-recomp.exe` (default ELF: `game\outbreak-pal\HACK.03E`)
- `dothack-quarantine-recomp.exe` (default ELF: `game\quarantine-pal\HACK.04E`)

```text
Usage: dothack-<game>-recomp.exe [options] [elf_path]
```

If `[elf_path]` is omitted, each binary automatically resolves its configured default boot ELF relative to the working directory and executable directory, and auto-discovers its sibling `<folder>.iso` (e.g. `game\mutation-pal.iso`) for CD/DVD streaming. All value-taking flags accept both `--flag value` and `--flag=value`.

### Display & Rendering Options

| Flag | Values | Default | Notes |
|---|---|---|---|
| `-h`, `--help` | — | — | Print CLI usage summary and exit (`0`). |
| `--gs <backend>` | `auto`, `vulkan`, `cpu` | `auto` | `auto` uses hardware Vulkan GS when available and falls back to CPU software GS. |
| `--gs-scale <N>` | `1`..`4` | `2` | Vulkan internal resolution scale. Horizontal scale automatically expands for `16:9` / `21:9`. |
| `--msaa <N>` | `1`, `2`, `4` | `4` | Vulkan hardware MSAA samples (clamped to GPU capability). |
| `--mipmaps` / `--no-mipmaps` | — | On | Auto-generated `vkCmdBlitImage` mip chains + trilinear filtering for 3D linear `STQ` textures (`mipLevels=1` on 2D UI). |
| `--aniso <N>` | `1`, `2`, `4`, `8`, `16` | `16` | Hardware anisotropic filtering on 3D mipmapped Vulkan samplers (keeps distant floors, grass, and walls razor-sharp at shallow viewing angles). |
| `--texture-pack <dir>` | Directory path | Off | Optional HD texture replacement pack directory (also persisted via `texture_pack=` in `settings.ini`). Zero overhead when unset. |
| `--dump-textures <dir>` | Directory path | Off | Export unique VRAM textures encountered during play as `<16hex>_<W>x<H>.png` (not persisted in `settings.ini`). |
| `--aspect <mode>` | `4:3`, `16:10`, `16:9`, `21:9`, `auto` | `4:3` | 3D Hor+ aspect ratio (`21:9` targets `3440:1440`). |
| `--hud-aspect <mode>` | `4:3`, `stretch` | `4:3` | Keeps 2D HUD, portraits, menus, and minimaps aspect-correct in widescreen while pinning world-projected UI to 3D targets and extending translucent menu backdrops edge-to-edge. |
| `--resolution <WxH>` | `640..7680` × `480..4320` | Aspect-based | Output/window resolution (`WxH` or `W:H`, e.g. `3440x1440`, `3440:1440`, `2560x1440`). Aliases: `--window-size`, `--res`. |
| `--fullscreen` / `--no-fullscreen` | — | Windowed | Start in native borderless fullscreen or force windowed mode (overrides `settings.ini`). |
| `--filter <mode>` | `sharp`, `bilinear`, `nearest` | `sharp` | Presentation upscaling shader (`sharp` uses 4-tap rotated-grid SSAA downscaling + destination-pitch CAS). |
| `--frame-interp <mode>` | `off`, `60` (`on`), `auto` | `off` | Opt-in Depth- & HUD-aware 4-level GLSL 3.3 coarse-to-fine GPU motion-compensated 3D frame interpolation with Vulkan Depth+2D-HUD flow guide (zero allocation when `off`) & scene-cut auto-bypass (`60` = phase-locked 16.67 ms cadence; `auto` = scales to 90/120/144 Hz VRR). |
| `--sharpness <0..100>` | `0`..`100` | `28` | Destination-pitch Contrast Adaptive Sharpening (CAS) strength percentage. |
| `--dither` / `--no-dither` | — | On | Interleaved Gradient Noise (IGN) deband dithering to eliminate banding on dark gradients. |
| `--gamma <0.80..1.30>` | `0.80`..`1.30` | `1.00` | Display gamma curve adjustment. |
| `--post-fx <mode>` | `off`, `crt`, `vibrant` | `off` | Optional post-processing preset (`crt` = subtle scanlines & vignette; `vibrant` = gentle saturation boost). |

### Timing, QoL & Performance Options

| Flag | Values | Default | Notes |
|---|---|---|---|
| `--fps <N>`, `--max-fps <N>` | `0` or `15`..`1000` | `60` | Host presentation frame cap (`0` = uncapped). |
| `--vsync` / `--no-vsync` | — | Off | Toggle OpenGL swap-interval VSync (can also be toggled live in `F2`). |
| `--vsync-hz <N>` | `30`..`120` | `60` | Guest EE VBlank interrupt rate (`50` = original PAL timing, `60` = NTSC-parity 60 FPS Desktop/menus & 30 FPS `gcmn.prg` gameplay). |
| `--pause-unfocused` / `--no-pause-unfocused` | — | Off | Automatically pause emulation while the game window is unfocused (`[PAUSED]` badge). |
| `--fast-forward-speed <2\|3>` | `2`, `3` | `2` | Speed multiplier for Fast-Forward (`F4` toggle or hold `` ` ``). |
| `--turbo` | — | Off | Unthrottled guest execution (primarily for fast-forwarding / automated runs). |

### Audio Options (with SPU2 Hardware DSP & Reverb)

The SPU2 audio engine runs 4-point Gaussian interpolation, 16-bit AutoDMA `BVOL`/`MMIX` routing, smooth hardware volume sweeps, **authentic hardware `NON` 16-bit LFSR noise generator (`ATTR[13:8]` clock) & `PMON` voice-to-voice pitch modulation**, C1 soft-knee limiting, and a full **24 kHz 39-tap half-band FIR + IIR/Comb/All-Pass SPU2 hardware reverb DSP** on both cores (actively used by all four IMOQ titles via `SD_REV_MODE_SPACE`).

| Flag | Values | Default | Notes |
|---|---|---|---|
| `--volume <0..100>` | `0`..`100` | `100` | Master host audio volume percentage (controls both SPU2 voices/BGM/reverb and PSS movie audio). |
| `--mute` / `--no-mute` | — | Off | Start with audio muted or unmuted (toggle live anytime with `F3`). |
| `--mute-unfocused` / `--no-mute-unfocused` | — | Off | Automatically mute audio while the window does not have focus. |

### Input & Persistence Options

| Flag | Values | Default | Notes |
|---|---|---|---|
| `--control-preset <mode>` | `classic`, `kbm` | `classic` | Select Classic Keyboard or Modern KB+M action preset (overridable per-action in `[controls]` of `settings.ini`). |
| `--rumble` / `--no-rumble` | — | On | Forward PS2 actuator commands (`scePadSetActAlign` / `scePadSetActDirect`) to XInput controller vibration. |
| `--deadzone <F>` | `0.0`..`0.5` | `0.12` | Circular radial deadzone for physical gamepad analog sticks (replaces PS2's `±37.5%` square deadzone). |
| `--mouse-camera` / `--no-mouse-camera` | — | Off | Start with captured mouse-look right-stick camera. Holding **Right Mouse Button** orbits the camera even when capture is off. |
| `--mouse-sensitivity <F>` | `0.1`..`5.0` | `1.0` | Mouse-look camera sensitivity multiplier. |
| `--mouse-invert-y` / `--no-mouse-invert-y` | — | Off | Invert vertical mouse-look axis. |
| `--no-save-settings` | — | Off | Prevent interactive changes in `F2`/hotkeys from writing to `settings.ini`. |
| `--mc0 <dir>` | Directory path | Auto (`game\mc0` if present, else `<elfDir>\mc0`) | Override the Virtual Memory Card 0 directory used for `mc0:` saves and IMOQ `CONVERT` detection. |
| `--iso <path>` | File path | Auto (`<elfParent>\<elfDirName>.iso`) | Explicitly specify the PS2 disc ISO path for CD/DVD streaming. |

### One Program for All Four Games (`dothack-recomp.exe`)

The all-in-one Windows zip also has a small front program. It unpacks a PAL disc image (`.iso`) and starts the matching game program:

```powershell
.\dothack-recomp.exe --prepare --infection=C:\discs\infection.iso --data C:\dothack-data
.\dothack-recomp.exe --play=infection --data C:\dothack-data --fullscreen
```

| Option | Description |
|---|---|
| `--prepare` | Unpack the given discs into `<data>\game\<game>`, without a window, printing `progress <0-1> <text>` lines. Files that are already unpacked are kept. Without a disc, it only checks the games unpacked before: exit code 0 if there is at least one and all are up to date, otherwise 1. |
| `--infection=`, `--mutation=`, `--outbreak=`, `--quarantine=` | The `.iso` for each game. Only the European (PAL) discs work; other discs are refused. |
| `--play=<game>` | Start `infection`, `mutation`, `outbreak`, or `quarantine` from the unpacked files. All other options go to the game. |
| `--data <dir>` | Folder for the unpacked games, `mc0`, settings, save states, screenshots, and cache. Defaults to `RECOMPLAUNCHER_DATA`. |

It is a Windows program, so it prints nothing in an open console unless its output is piped (`| Out-Host`). The four game programs work without it, exactly as described above.

---

## 6. Shared `mc0` Virtual Memory Card & IMOQ Save-Data Conversion

All four `.hack//IMOQ` volumes natively support PS2 Memory Card carryover (`CONVERT` on the Title Screen of Parts 2, 3, and 4) using a single shared Virtual Memory Card 0 directory:

### Automatic `mc0` Resolution Precedence

1. Explicit `--mc0 <dir>` CLI flag or `DOTHACK_MC0_DIR` environment variable.
2. Shared parent directory **`game\mc0\`** (automatically used by all 4 games whenever `game\mc0\` exists).
3. Per-game fallback **`game\<game>-pal\mc0\`** (if `game\mc0\` does not exist).

### Native PAL Memory Card Directory Layout (inside `game\mc0\`)

| Volume | PS2 Memory Card Directory | Save Slots | Conversion Source (`CONVERT`) |
|---|---|---|---|
| **Part 1 — INFECTION** | `BESLES-52237DOTHACK\` | `dhdata01`..`dhdata12` | — |
| **Part 2 — MUTATION** | `BESLES-52467DOTHACK\` | `dhdata01`..`dhdata12` | Reads Part 1 (`BESLES-52237DOTHACK\`) |
| **Part 3 — OUTBREAK** | `BESLES-52469DOTHACK\` | `dhdata01`..`dhdata12` | Reads Part 2 (`BESLES-52467DOTHACK\`) |
| **Part 4 — QUARANTINE** | `BESLES-52468DOTHACK\` | `dhdata01`..`dhdata12` | Reads Part 3 (`BESLES-52469DOTHACK\`) |

- Because all four directories coexist inside `game\mc0\` just like on a physical PS2 8 MB Memory Card, beating Part 1 (with Clear Data / Data Flag saved) lets Part 2 immediately import your character, items, Ryu Books, and flags via **Title Screen → `CONVERT` → Memory Card Slot 1**, and likewise for Part 2 → Part 3 and Part 3 → Part 4.
- **Atomic Writes & Rolling Auto-Backups:** Every `mc0:` save stages into a temporary sibling file (`*.ps2tmp`), flushes to disk, copies the existing target file into `<mc0>\.backups\<subdir>\<name>.<timestamp>.bak` (retaining the **5 newest backups** per file), and atomically replaces the target (`MoveFileExW` with `MOVEFILE_WRITE_THROUGH`). `.backups` and `*.ps2tmp` are automatically hidden from PS2 `sceMcGetDir`.
- Existing `game\infection-pal\mc0\BESLES-52237DOTHACK\` saves were non-destructively copied into `game\mc0\` while preserving the original folder untouched.

### Importing Community / External PS2 Saves (`tools/scripts/import_ps2_save.py`)

Use `tools/scripts/import_ps2_save.py` (pure Python standard library) to inspect or import external PS2 save containers (`.psv`/`.zip`, `.psu`, `.max` Action Replay MAX LZARI, `.cbs` CodeBreaker RC4+zlib, `.sps`/`.xps` SharkPort/X-Port) directly into a PAL `mc0` directory, automatically expanding NTSC-U Vol. 1 `dhdata` (34,096 B → 36,228 B PAL `ccSaveDataEx`), updating headers/icons, and verifying/recomputing the `.hack` 16-bit byte-sum checksum:

```powershell
# Inspect any container or existing mc0 directory (lists slots, Kite level, playtime, Data Flag, checksum status):
python tools\scripts\import_ps2_save.py --inspect path\to\save.max

# Import into a PAL mc0 directory for any volume (infection | mutation | outbreak | quarantine):
python tools\scripts\import_ps2_save.py path\to\save.psv --game mutation --mc0 game\mc0
```

### Instant Save States (`F1` / `Shift+F1` / `Ctrl+1..5` & `F2 → States`)

In addition to native PS2 Memory Card (`mc0`) saves, all four games support **Instant Save States** using a self-validating, LZ4-compressed `PS2RSTAT` container with an embedded **`240×120` RGBA thumbnail (`THMB` chunk)** stored under `%LOCALAPPDATA%\dothack-recomp\savestates\` (override via `DOTHACK_SAVESTATE_DIR`):

- **`F1`** — Quick Save to the active slot (`1`–`5`, default `1`; pulses DualSense/DS4 lightbar green).
- **`Shift+F1`** — Quick Load from the active slot (pulses DualSense/DS4 lightbar cyan).
- **`Ctrl+1`..`Ctrl+5`** — Switch active Quick Save slot (`1`–`5`).
- **`F2` → `States` Tab** — Visual Save-State Manager showing all 5 slots with fast prefix-decompressed `240×120` screenshot previews, formatted timestamps, file sizes, active overlay tags, and gamepad/mouse/keyboard **`[Load]`**, **`[Save]`**, and **`[Delete]`** buttons.
- Captures and atomically restores full EE/RDRAM/scratchpad/timers/syscalls, GS VRAM + Vulkan/CPU caches, GIF arbiter, VU0/VU1, IOP/SPU2 (+reverb, `NON`/`PMON` & ADMA), VFS descriptors, `EeScheduler`, and `overlay_linker` state at a deterministic scheduler safe point. Saving is safely deferred/blocked (with a red lightbar pulse + HUD toast) while PSS MPEG playback or an open `mc0` write is in flight.

---

## 7. In-Game Quick Settings Menu (`F2`) & Hotkeys

Press **`F2`** (or **`PS/Guide`** / **`Select+R3`** on any gamepad) at any time to open the 4-tab ALTIMIT-styled Quick Settings overlay (**`Display`** | **`Audio & FX`** | **`Controls`** | **`States`**). While open, game inputs are suppressed so menu navigation never moves your character or triggers attacks.
- **Navigation:** Keyboard (`Up`/`Down`/`W`/`S`, `Left`/`Right`/`A`/`D`/`Enter`/`Space`, `Tab` or `Q`/`E` to switch tabs), Mouse (click tabs/rows/buttons, Left/Right-click to adjust), **or Gamepad** (D-Pad/Left Stick, `Cross`/`A` confirm, `Circle`/`B` back, `L1`/`R1` switch tabs).
- **Close:** `F2`, `PS/Guide`, `Select+R3`, `Esc`, `Circle`/`B`, or clicking outside / **`X`**.
- **HUD Toasts & Badges:** Brief 2.5 s ALTIMIT status toasts confirm Save/Load States, `F12` screenshots, and remapper updates; top-right badges show `[FF 2x]`/`[FF 3x]` and `[PAUSED]` when active.

### `F2` Menu Tabs

1. **`Display` (12 rows):** Aspect Ratio `[F7]`, 2D HUD Aspect, Resolution, Display Mode `[F11]`, Internal Scale `[F8]`, Hardware MSAA `[F6]`, 3D Mipmaps (Trilinear), Anisotropic Filter (`1x`–`16x`), Display Filter `[F10]`, **60 FPS Frame Interp `[Ctrl+F4]`** (`Off` / `60` / `Auto`), VSync (`Off (VRR / FreeSync)` / `On`), Host FPS Cap `[F9]`.
2. **`Audio & FX` (11 rows):** Master Volume `[F3]`, Mute When Unfocused, **Pause When Unfocused**, **Fast-Forward Speed** (`2x` / `3x`), **CAS Sharpness** (`0%`–`100%`), **IGN Deband Dither**, **Display Gamma** (`0.80`–`1.30`), **Post-FX Preset** (`Off` / `Subtle CRT` / `Vibrant`), **Save State Slot** (`1`–`5`), **Quick Save `[F1]`**, **Quick Load `[Shift+F1]`**.
3. **`Controls` (7 rows):** Control Preset (`Classic KB` / `Modern KB+M`), **Customize Keybindings...** (opens the 2-column Interactive Controls Remapper for all 24 PS2 actions), Gamepad Rumble (`On` / `Off`), Analog Deadzone (`0%`–`40%`), Mouse Camera `[F5]`, Mouse Sensitivity (`0.2x`–`3.0x`), Mouse Invert Y (`On` / `Off`).
4. **`States` (5 visual slots):** Live `240×120` embedded thumbnail previews, timestamps, file sizes, active `[F1 Active]` indicator, and **`[Load]`** / **`[Save]`** / **`[Delete]`** controls.

The `F2` status footer displays live backend & controller telemetry, e.g.:
`Vulkan 3x 4xMSAA 16xAF | Zero-Copy GL Interop | Interp:60+DepthGuide | DualSense (USB) | Sony HID | HD:12/48 | Auto-Saved`

### Direct Window Hotkeys

| Hotkey | Action |
|---|---|
| `F1` / `Shift+F1` | Quick Save State / Quick Load State (active slot `1`–`5`) |
| `Ctrl+1`..`Ctrl+5` | Select active Quick Save State slot (`1`–`5`) |
| `F2` (or gamepad `PS/Guide` / `Select+R3`) | Open / close 4-Tab Quick Settings overlay, Visual Save States & Controls Remapper |
| `F3` | Mute / unmute master audio |
| `F4` (or hold `` ` ``) | Toggle (or hold) Fast-Forward (`2x` / `3x`) |
| `Ctrl+F4` | Cycle 60 FPS GPU Motion-Compensated 3D Interpolation (`Off` → `60` → `Auto`) |
| `F5` | Toggle captured Mouse-Look Camera (`Esc` also releases capture) |
| `F6` | Cycle Hardware MSAA (`1x` → `2x` → `4x`) |
| `F7` | Cycle Aspect Ratio (`4:3` → `16:10` → `16:9` → `21:9` → `Auto`) |
| `F8` | Cycle Vulkan Internal Scale (`1x` → `2x` → `3x` → `4x`) |
| `F9` | Cycle Host FPS Cap (`60` → `90` → `120` → `144` → `Uncapped`) |
| `F10` | Cycle Display Filter (`Sharp` → `Bilinear` → `Nearest`) |
| `F11` or `Alt+Enter` | Toggle Borderless Fullscreen |
| `F12` | Save timestamped PNG screenshot to `%LOCALAPPDATA%\dothack-recomp\screenshots\` |

---

## 8. Controls, Native DualSense/DS4, Modern KB+M & Interactive Remapper

- **Xbox / XInput & Native Sony PlayStation Controllers (Zero-SDK Windows HID):** Standard Xbox/XInput controllers AND native Sony **DualShock 4** (USB/BT, VID `0x054C` PID `0x05C4`/`0x09CC`/`0x0BA0`) and **DualSense / DualSense Edge** (USB/BT, PID `0x0CE6`/`0x0DF2`) controllers are auto-detected on Port 0 with **full dual-motor rumble** (including Bluetooth `0xA2`-seeded IEEE 802.3 CRC-32 output reports), **USB/BT hot-plug disconnect & reconnect resilience** (immediately clearing sticks/buttons on unplug and re-initializing enhanced BT reports on reconnect), **lightbar status pulses** (green on Save State, cyan on Load State, red on blocked save, smoothly fading back to subtle PlayStation blue), couch **`F2` menu chord (`PS/Guide` or `Select+R3`)**, and smooth circular analog deadzones — no DS4Windows or Steam Input required. Active controller identity & transport (`XInput`, `DualShock 4 (USB/BT)`, `DualSense (USB/BT)`) is shown in the `F2` status footer.
- **Interactive In-Game Remapper (`F2` → `Controls` → `Customize Keybindings...`):** Rebind any of the 24 PS2 actions live with keyboard keys, mouse buttons, or mouse wheel; press `Delete`/`Backspace` or Right-Click a row to reset that action to the active preset default, or pick **`Reset All to Preset`**. Changes immediately apply and persist under `[controls]` in `settings.ini`.

### Keyboard & Mouse Presets (`--control-preset` or `F2` → Control Preset)

| PS2 Control | Classic KB (`classic`) | Modern KB+M (`kbm`) | Typical `.hack//IMOQ` Action |
|---|---|---|---|
| Left Analog Stick | `W` / `A` / `S` / `D` | `W` / `A` / `S` / `D` | Move Kite / navigate |
| Right Analog Stick | `I` / `J` / `K` / `L`, **RMB Hold**, or **`F5` Mouse Capture** | `I` / `J` / `K` / `L`, **RMB Hold**, or **`F5` Mouse Capture** | Orbit camera |
| D-Pad | Arrow Keys (`↑` `↓` `←` `→`) | Arrow Keys (`↑` `↓` `←` `→`) | Menu navigation / camera |
| Cross (`×`) | `X` or `Space` | **Left Click**, `Space`, or `X` | Confirm / Attack / Talk |
| Circle (`○`) | `C` | `F`, `Backspace`, or `C` | Cancel / Back |
| Square (`□`) | `Z` | `E`, **Mouse Side (MB4)**, or `Z` | Party Commands / Battle Menu |
| Triangle (`△`) | `V` | `Q`, **Middle Click**, or `V` | Personal Menu / Skills |
| `L1` / `R1` | `Q` / `E` | **Wheel Up** / `Left Shift` · **Wheel Down** / `R` | Cycle targets / Switch tabs / Rotate camera |
| `L2` / `R2` | `1` / `3` | `1` / `3` | Camera reset / Secondary triggers |
| `L3` / `R3` | `Left Ctrl` / `Right Ctrl` | `Left Ctrl` / `Right Ctrl` | Stick clicks |
| Start | `Enter` | `Enter` or `M` | Pause / Skip cutscene |
| Select | `Right Shift` | `Tab` or `Right Shift` | Toggle Minimap mode |

*(Mouse button and mouse wheel bindings are automatically ignored when the window is unfocused or while the `F2` overlay is open.)*

### Custom Per-Action Remapping (`[controls]` in `settings.ini`)

Add a `[controls]` section to `%LOCALAPPDATA%\dothack-recomp\settings.ini` to override any individual action on top of your active preset. Each value is a comma-separated list of key or mouse tokens:

```ini
[controls]
cross=MouseLeft,Space,X
circle=F,Backspace,MouseExtra
triangle=Q,MouseMiddle
square=E,MouseSide
l1=WheelUp,LeftShift
r1=WheelDown,R
select=Tab
start=Enter,M
```

- **Supported action keys:** `up`, `down`, `left`, `right`, `cross`, `circle`, `square`, `triangle`, `l1`, `r1`, `l2`, `r2`, `l3`, `r3`, `start`, `select`, `ls_up`, `ls_down`, `ls_left`, `ls_right`, `rs_up`, `rs_down`, `rs_left`, `rs_right` (aliases like `dpad_up`, `move_up`, `cam_up` are also accepted).
- **Supported tokens:** Letters `A`–`Z`, digits `0`–`9`, `Space`, `Enter`, `Tab`, `Backspace`, `Escape`, `Up`/`Down`/`Left`/`Right`, `LeftShift`/`RightShift`, `LeftCtrl`/`RightCtrl`, `LeftAlt`/`RightAlt`, `Insert`, `Delete`, `Home`, `End`, `PageUp`, `PageDown`, punctuation (`Minus`, `Equal`, `Comma`, `Period`, `Slash`, `Semicolon`, `Apostrophe`, `Grave`, `LeftBracket`, `RightBracket`, `Backslash`), and mouse inputs (`MouseLeft`/`LMB`, `MouseRight`/`RMB`, `MouseMiddle`/`MMB`, `MouseSide`/`MB4`, `MouseExtra`/`MB5`, `WheelUp`, `WheelDown`).
- Saving settings from `F2` or `-Configure` preserves your `[controls]` overrides intact.

---

## 9. HD Texture Dumping & Replacement Packs

The Vulkan GS backend includes an optional, zero-overhead content-hash texture dump and HD replacement system.

### Step 1 — Dump Original Textures

Launch with `--dump-textures <dir>` (or `-DumpTextures <dir>`) and play through the areas/menus whose textures you want to upscale:

```powershell
.\play_infection.ps1 -Aspect 21:9 -DumpTextures C:\dothack_tex_dump
```

Each unique decoded VRAM texture is exported once as `<16-char-hex-hash>_<W>x<H>.png` (for example, `a1b2c3d4e5f60718_256x256.png`). Hashes are computed purely from decoded RGBA texel content (independent of dynamic PS2 VRAM address `TBP0` / `CBP`), and PS2's `0..128` alpha range is automatically expanded to standard PNG `0..255` alpha for editing/upscaling tools.

### Step 2 — Upscale & Load Your HD Texture Pack

Drop upscaled RGBA PNG replacements (preserving the 16-hex-digit hash prefix, e.g. `a1b2c3d4e5f60718.png` or `a1b2c3d4e5f60718_ui_icon.png` in any subfolder structure) into a pack folder and launch with `--texture-pack <dir>` (or set `texture_pack=` under `[display]` in `settings.ini`):

```powershell
.\play_infection.ps1 -Aspect 21:9 -Resolution 3440x1440 -Fullscreen -GsScale 3 -Msaa 4 -Aniso 16 -TexturePack C:\dothack_hd_pack
```

- Replacement PNGs can be any higher resolution (e.g., 2x, 4x, or 8x original dimensions; oversized 4K textures use an automatic staging fallback); decoded PNGs are cached in a 128 MiB RAM LRU for hitch-free area transitions, texture dumping runs asynchronously on a background worker thread, PS2 `REGION_CLAMP` half-texel bounds are automatically scaled to HD dimensions, full GPU mipmap chains + anisotropic filtering are generated for 3D HD textures, and PNG `0..255` alpha maps back to PS2 `0..128` blend alpha.
- When active, the `F2` status footer shows `HD:<loaded>/<total>` (e.g. `HD:24/120`). When neither `--texture-pack` nor `--dump-textures` is configured, hashing is completely bypassed with zero performance cost.

### Step 3 — Cross-Game HD Texture Pack Catalog (`tools/scripts/hd_texture_catalog.py`)

Because Parts 1–4 share many UI icons, fonts, portraits, and environment textures, `tools/scripts/hd_texture_catalog.py` audits dumps, deduplicates hashes across all 4 IMOQ volumes, scaffolds an organized pack skeleton, validates replacements, and writes a JSON manifest:

```powershell
python tools\scripts\hd_texture_catalog.py audit    C:\dothack_tex_dump
python tools\scripts\hd_texture_catalog.py dedup    C:\dump_p1 C:\dump_p2 C:\dump_p3 C:\dump_p4 --out C:\dothack_shared_dump
python tools\scripts\hd_texture_catalog.py skeleton C:\dothack_shared_dump --out C:\dothack_hd_pack
python tools\scripts\hd_texture_catalog.py verify   C:\dothack_hd_pack --dump C:\dothack_shared_dump
python tools\scripts\hd_texture_catalog.py manifest C:\dothack_hd_pack --out C:\dothack_hd_pack\manifest.json
```

---

## 10. Persistent Settings (`settings.ini`) & File Locations

### Priority Order

```text
Built-in Defaults  <  settings.ini  <  Environment Variables  <  CLI Flags
```

CLI flags always win for the current session. Changing a setting interactively via `F2` or hotkeys atomically updates `settings.ini` unless `DOTHACK_HEADLESS=1` or `--no-save-settings` is set.

### File Locations on Windows

| File / Folder | Path | Purpose |
|---|---|---|
| Persistent Settings | `%LOCALAPPDATA%\dothack-recomp\settings.ini` | Shared across all 4 IMOQ titles; auto-loaded on launch (override via `DOTHACK_SETTINGS_PATH`). |
| Instant Save States | `%LOCALAPPDATA%\dothack-recomp\savestates\` | LZ4-compressed `PS2RSTAT` quick-save slots `1`–`5` per game (override via `DOTHACK_SAVESTATE_DIR`). |
| In-Game Screenshots | `%LOCALAPPDATA%\dothack-recomp\screenshots\` | Timestamped PNG captures saved by pressing `F12`. |
| Vulkan Pipeline Cache | `%LOCALAPPDATA%\dothack-recomp\vk_pipeline_cache.bin` | Persistent GPU pipeline cache shared across all 4 titles for stutter-free startup. |
| Shared Memory Card 0 | `game\mc0\BESLES-52{237,467,469,468}DOTHACK\` | Shared PS2 `mc0:` save slots (`dhdata01`..`dhdata12`) for all 4 volumes + `CONVERT` carryover. |
| Game ELFs & Disc Data | `game\{infection,mutation,outbreak,quarantine}-pal\HACK.0{1..4}E` & `game\<game>-pal.iso` | User-provided legally dumped PAL disc images and extracted disc trees. |

When `RECOMPLAUNCHER_DATA` is set (RecompLauncher does this), all of these move into that one folder: `settings.ini`, `savestates\`, `screenshots\` and `cache\vk_pipeline_cache.bin`. `DOTHACK_SETTINGS_PATH` and `DOTHACK_SAVESTATE_DIR` still win over it. The memory card follows `--mc0`, which `dothack-recomp.exe` sets to `mc0\` in the same folder.

### Example `settings.ini`

```ini
# dothack-recomp persistent settings (CLI flags override these values)
[display]
aspect=21:9
hud_aspect=4:3
gs_scale=3
msaa=4
mipmaps=1
aniso=16
filter=sharp
frame_interp=off
sharpness=28
dither=1
gamma=1.00
post_fx=off
pause_unfocused=0
fast_forward_speed=2
fps=60
vsync=0
vsync_hz=60
fullscreen=1
window_size=3440x1440
# texture_pack=C:\dothack_hd_pack

[audio]
volume=100
muted=0
mute_unfocused=1

[input]
control_preset=kbm
rumble=1
mouse_camera=0
mouse_sensitivity=1.00
mouse_invert_y=0
deadzone=0.12

[controls]
# Optional per-action overrides on top of control_preset:
# cross=MouseLeft,Space,X
# select=Tab
```

---

## 11. Environment Variables Reference

### Runtime, Display, Audio & Input Configuration (Normally Set by CLI / `settings.ini`)

| Variable | Values | Equivalent CLI Flag |
|---|---|---|
| `DOTHACK_GS_BACKEND` | `auto`, `vulkan`, `cpu` | `--gs` |
| `DOTHACK_GS_SCALE` | `1`..`4` | `--gs-scale` |
| `DOTHACK_GS_MSAA` | `1`, `2`, `4` | `--msaa` |
| `DOTHACK_VK_MIPMAPS` | `0` / `1` | `--mipmaps` / `--no-mipmaps` |
| `DOTHACK_VK_ANISO` | `1`, `2`, `4`, `8`, `16` | `--aniso` |
| `DOTHACK_TEXTURE_PACK` | Directory path | `--texture-pack` |
| `DOTHACK_DUMP_TEXTURES` | Directory path | `--dump-textures` |
| `DOTHACK_VK_NO_GL_INTEROP` | `0` / `1` | Force CPU `UploadFrame` presentation instead of Win32 Vulkan-to-OpenGL zero-copy interop (troubleshooting). |
| `DOTHACK_ASPECT` | `4:3`, `16:10`, `16:9`, `21:9`, `auto` | `--aspect` |
| `DOTHACK_HUD_ASPECT` | `4:3`, `stretch` | `--hud-aspect` |
| `DOTHACK_WINDOW_SIZE` | `WxH` or `W:H` | `--resolution` / `--window-size` / `--res` |
| `DOTHACK_FULLSCREEN` | `0` / `1` | `--fullscreen` / `--no-fullscreen` |
| `DOTHACK_DISPLAY_FILTER` | `sharp`, `bilinear`, `nearest` | `--filter` |
| `DOTHACK_FRAME_INTERP` | `off`, `60`, `on`, `auto` | `--frame-interp` |
| `DOTHACK_SHARPNESS` | `0`..`100` | `--sharpness` |
| `DOTHACK_DITHER` | `0` / `1` | `--dither` / `--no-dither` |
| `DOTHACK_GAMMA` | `0.80`..`1.30` | `--gamma` |
| `DOTHACK_POST_FX` | `off`, `crt`, `vibrant` | `--post-fx` |
| `DOTHACK_PAUSE_UNFOCUSED` | `0` / `1` | `--pause-unfocused` / `--no-pause-unfocused` |
| `DOTHACK_FAST_FORWARD_SPEED` | `2`, `3` | `--fast-forward-speed` |
| `DOTHACK_SAVESTATE_DIR` | Directory path | Override Instant Save States directory. |
| `DOTHACK_MAX_FPS` | `0` or `15`..`1000` | `--fps` / `--max-fps` |
| `DOTHACK_VSYNC` | `0` / `1` | `--vsync` / `--no-vsync` |
| `DOTHACK_VSYNC_HZ` | `30`..`120` | `--vsync-hz` |
| `DOTHACK_TURBO` | `0` / `1` | `--turbo` |
| `DOTHACK_VOLUME` | `0`..`100` | `--volume` |
| `DOTHACK_MUTE` | `0` / `1` | `--mute` / `--no-mute` |
| `DOTHACK_MUTE_UNFOCUSED` | `0` / `1` | `--mute-unfocused` / `--no-mute-unfocused` |
| `DOTHACK_CONTROL_PRESET` | `classic`, `kbm` | `--control-preset` |
| `DOTHACK_RUMBLE` | `0` / `1` | `--rumble` / `--no-rumble` |
| `DOTHACK_DEADZONE` | `0.0`..`0.5` | `--deadzone` |
| `DOTHACK_MOUSE_CAMERA` | `0` / `1` | `--mouse-camera` / `--no-mouse-camera` |
| `DOTHACK_MOUSE_SENSITIVITY` | `0.1`..`5.0` | `--mouse-sensitivity` |
| `DOTHACK_MOUSE_INVERT_Y` | `0` / `1` | `--mouse-invert-y` / `--no-mouse-invert-y` |
| `DOTHACK_SETTINGS_PATH` | File path | Override location of `settings.ini`. |
| `RECOMPLAUNCHER_DATA` | Directory path | Keep `settings.ini`, save states, screenshots, and the pipeline cache in this folder (see [File Locations](#file-locations-on-windows)). |
| `DOTHACK_NO_SAVE_SETTINGS` | `0` / `1` | `--no-save-settings` |
| `DOTHACK_MC0_DIR` | Directory path | `--mc0` |
| `DOTHACK_ISO_PATH` | File path | `--iso` |

### Diagnostics, Profiling & Automated Testing

| Variable | Values | Purpose |
|---|---|---|
| `DOTHACK_PROFILE` | `0` / `1` | Print periodic FPS, GS draw/readback, SPU2 audio/reverb peak, and frame-pacing metrics to `stderr`. |
| `DOTHACK_AUDIO_DUMP_WAV` | Base file path | Capture 48 kHz 16-bit stereo SPU2 output (`<base>.wav`) + isolated post-`EVOL` wet reverb bus (`<base>_wet.wav`) with periodic 0.5 s RIFF header flushing (works in both windowed and headless modes). |
| `DOTHACK_PROFILE_IOP` | `0` / `1` | Include IOP/SPU2 profiling breakdown. |
| `DOTHACK_VERBOSE_LOGS` | `0` / `1` | Enable verbose boot/subsystem diagnostic logs. |
| `DOTHACK_HEADLESS` | `0` / `1` | Run without opening a window (never writes `settings.ini`). |
| `DOTHACK_FAST_HEADLESS` | `0` / `1` | Run headless loop without real-time sleep pacing. |
| `DOTHACK_MAX_FRAMES` | Integer | Cleanly exit after `N` host frames. |
| `DOTHACK_MAX_VSYNCS` | Integer | Cleanly exit after `N` guest VSync ticks. |
| `DOTHACK_SCREENSHOT_DIR` | Directory | Save PNG screenshots during execution. |
| `DOTHACK_SCREENSHOT_EVERY` | Integer | Capture a screenshot every `N` host frames. |
| `DOTHACK_SCREENSHOT_VSYNC_EVERY` | Integer | Capture a screenshot every `N` guest VSync ticks. |
| `DOTHACK_INPUT_SCRIPT` | Script string | Deterministic scripted pad inputs (e.g. `v1500-1520:CROSS,v3500-3560:LY=0`). |
| `DOTHACK_AUTOTEST_SAVESTATE_VSYNC` | Integer | Trigger an automated Instant Save State at guest VSync `N`. |
| `DOTHACK_AUTOTEST_LOADSTATE_VSYNC` | Integer | Trigger an automated Instant Load State at guest VSync `N`. |
| `DOTHACK_SAVESTATE_TEST_PATH` | File path | Explicit `.ps2state` path used by automated save/load state tests. |

---

## 12. Ultrawide / VRR Monitor Check & 60 FPS GPU Interpolation Notes

- **Verifying `3440×1440` Zero-Copy Interop & VRR/FreeSync Pacing:**
  1. Launch on your ultrawide monitor with `.\play_dothack.ps1 -Game infection -Aspect 21:9 -Resolution 3440x1440 -Fullscreen -GsScale 3 -Msaa 4 -Aniso 16` (or `mutation` / `outbreak` / `quarantine`).
  2. Press **`F2`** and check the bottom status line to confirm **`Vulkan 3x 4xMSAA 16xAF | Zero-Copy GL Interop`** is active (double-buffered Vulkan-to-OpenGL ring with zero CPU readback and zero `glFinish()` stalls).
  3. Toggle **`VSync`** live inside `F2` between **`Off (VRR / FreeSync)`** (recommended on FreeSync / G-Sync monitors) and **`On`** (fixed-refresh displays) to pick whichever gives the smoothest frame pacing on your display.
- **30 FPS Simulation + Opt-In Depth- & HUD-Aware 60 FPS GPU Motion-Compensated 3D Interpolation (`--frame-interp`, `Ctrl+F4`):**
  Desktop, Title, and menus run at native **60 FPS**, while 3D gameplay (`gcmn.prg`) is hard-coupled to a 30 FPS fixed-step simulation (`ccSystem::SetFrameRate(2)` with 1,759+ hardcoded per-tick timers, 359 direct integrators, and 377 coroutine waits; see **[docs/60FPS_RESEARCH.md](docs/60FPS_RESEARCH.md)**). To deliver fluid 60 FPS (or 90/120/144 Hz VRR) camera/world motion across all four IMOQ games with **zero risk of 2x physics/timer bugs**, enable **60 FPS Frame Interpolation** via `--frame-interp 60` (or `auto` for high-refresh VRR displays, or live with `Ctrl+F4` / `F2`): a 4-level coarse-to-fine GLSL 3.3 optical-flow pyramid with 5-point coarse candidate propagation (`±8%..10%` yaw span) and a zero-overhead-when-Off **Vulkan Depth + 2D-HUD hardware flow guide** (`RGBA8` zero-copy Win32 GL interop) locks opaque and translucent 2D HUD mathematically (`0.00` MAE), protects depth boundaries against parallax bleed, and auto-bypasses on scene cuts.
---

## 13. Building, Regenerating & Running Tests on Windows

Requires **Visual Studio 2022 Build Tools with MSVC toolset `14.44`** (no Vulkan SDK required—Vulkan headers and `volk` are bundled and SPIR-V shaders are deterministic).

### Build All Four IMOQ Executables (`build/app`)

```cmd
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" -vcvars_ver=14.44
cmake --build build/app --config Release --target dothack_all --parallel
```

Or build an individual game target (`ps2EntryRunner` for INFECTION, `dothack_mutation`, `dothack_outbreak`, `dothack_quarantine`).

### Regenerate & Build Non-English PAL Editions (`En/Fr/De/It/Es`)

All 16 non-English PAL ELFs across all 4 volumes resolve **62/62 exact SDK stubs** and **36/36 (35/35 Quarantine) exact relocated CyberConnect2 hooks**:

```powershell
python tools\scripts\build_pal_pipeline.py --game all
# Or generate a specific non-English PAL edition (--lang E|F|G|I|S; default E = English):
python tools\scripts\build_pal_pipeline.py --game infection --lang F
# Configure and build that language into an isolated build directory (-DDOTHACK_PAL_LANG=F):
cmake -S . -B build\app_fr -G Ninja -DCMAKE_BUILD_TYPE=Release -DDOTHACK_PAL_LANG=F
cmake --build build\app_fr --config Release --target ps2EntryRunner --parallel
```

### Build & Run Unit Tests (`build/tools`)

```cmd
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" -vcvars_ver=14.44
cmake --build build/tools --config Release --target ps2x_tests --parallel
```

Run tests from `extern\PS2Recomp` (required so relative test fixtures resolve):

```powershell
Push-Location extern\PS2Recomp
$env:DOTHACK_HEADLESS = '1'
$env:PS2_GS_BACKEND = 'vulkan'; ..\..\build\tools\ps2xTest\ps2x_tests.exe
$env:PS2_GS_BACKEND = 'cpu';    ..\..\build\tools\ps2xTest\ps2x_tests.exe
Remove-Item Env:PS2_GS_BACKEND, Env:DOTHACK_HEADLESS
Pop-Location
ctest --test-dir build/tools/ps2xTest -C Release -R gs_cache --output-on-failure
```
