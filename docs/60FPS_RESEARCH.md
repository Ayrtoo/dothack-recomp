# Native 60 FPS 3D Gameplay Research — `.hack//INFECTION` (PAL / `SLES_522.37`)

This document records the reverse-engineering investigation of `.hack//INFECTION`'s frame-rate pacing and game-logic timers across `HACK.01E` (`base`) and `GCMN.PRG` (`ovl_gcmn`).

## Summary Verdict

**Native 60 FPS 3D gameplay is NOT safely achievable via a small set of runtime hooks.**

Unlocking the VSync cadence itself is trivial (clamping `ccSystem::SetFrameRate` at `0x10B4A0` to `1`), which makes `GCMN.PRG` render at 60 FPS — **but at 2.0× game speed**. The CyberConnect2 engine has **no global delta-time or speed-scaling variable** in 3D gameplay. Across `ovl_gcmn` and `base`, almost every gameplay system (player physics, camera orbit, enemy AI, attack hitboxes, combo/skill windows, particles, effects, event scripts, and cooperative coroutine sleeps) is tick-locked to **1 logical step per rendered frame**.

For normal play, keep the default `--vsync-hz 60` (60 FPS ALTIMIT Desktop, Title screen, and menus; smooth 30 FPS 3D gameplay with 60 Hz host pacing) or use `--vsync-hz 50` for exact PAL-native 25/50 Hz timing.

---

## 1. VSync & Frame-Interval Pacing (`base`)

With `$gp = 0x00286DF0`:

| Symbol / Field | Address | Role |
| --- | --- | --- |
| `g_ccSystem` | `0x0027FC60` (`-0x7190($gp)`) | Pointer to `ccSystem` (`0xE40` bytes, initialized in `0x10A010`) |
| `g_ccSystem->frameRate` | `*(uint32_t*)(*0x27FC60 + 0x00)` | Target VBlanks per tick: `1` = 60 FPS (Desktop/Title/Demo), `2` = 30 FPS (`GCMN.PRG`) |
| `g_ccSystem->vsyncElapsed` | `*(uint32_t*)(*0x27FC60 + 0x04)` | Incremented in `VSyncCallBack` (`0x109FE0`), reset after VSync wait |
| `g_ccSystem->frameCount` | `*(uint32_t*)(*0x27FC60 + 0x358)` | Incremented `+1` per completed logical tick |
| `g_rawVBlankCount` | `0x0027FC68` (`-0x7188($gp)`) | Monotonic raw VBlank interrupt counter |

### Pacing Loop
1. `VSyncCallBack` (`0x109FE0`, registered via `sceGsSyncVCallback` at `0x10BD78` in `ccSystem::SetScreenModeMain` `0x10B4E0`) increments `g_ccSystem->vsyncElapsed` and `g_rawVBlankCount`.
2. `main` (`0x159E80`) wakes the cooperative `ccTscb` thread list (`ccThControl`), sleeps until all threads yield, calls `ccSystem::Ctrl` (`0x10AD70`), and calls `ccAddPlayTime` (`0x168080`).
3. `ccSystem::Ctrl` (`0x10AD70`) flushes draw layers (`0x141DA0`), waits `sceGsSyncPath(0, 0)`, then loops `sceGsSyncV(0)` (`0x10D0F0`) while `g_ccSystem->vsyncElapsed < g_ccSystem->frameRate`.
4. `ccSystem::SetFrameRate(sys, n)` (`0x10B4A0`) sets `sys->frameRate = n`. All 2D overlays (`DEMO.PRG`, `DESKTOP.PRG`, `TOPPAGE.PRG`) set `1`; the `GCMN.PRG` loader (`0x169690`, at `0x1697C0`) sets `2` right before entering 3D gameplay (`ovl_gcmn::sub_004C20B0`), and `ccEvent::Execute` (`0x1A58D0`, at `0x1AEC5C`) resets it to `2`.

---

## 2. Absence of Runtime Delta-Time & PAL 50 Hz Compensation

- `ccSystem::GetFrameRate` (`0x10B4B0`) has **zero callers in `ovl_gcmn`**. It is only read in `base` and `ovl_desktop` for controller rumble countdowns (`0x10AD70`), playtime tracking (`0x168080`), secondary stat timers (`0x17CA10`), and 2D menu cursor interpolation/blinking (`0x1B5070`, `0x1B79A0`, `ovl_desktop`).
- To compensate for the PAL 50 Hz broadcast rate (`sceGsResetGraph` mode `0x3` in `0x10B4E0`), CyberConnect2 baked compile-time `60/50 = 1.2` constants directly into selected routines rather than introducing a runtime delta-time:
  - `1.2f` (`0x3F99999A`): 77 occurrences across 43 `ovl_gcmn` functions and 20 occurrences across 5 `base` functions (e.g. `ccEvent::CamzMovMain` `0x1B1C50`, `ccEvent::Execute` `0x1A58D0`).
  - `0x133` (`307/256 ≈ 1.1992` Q8.8 animation step): hardcoded in 12 `ovl_gcmn` animation setup sites.
  - `0.8333f` (`0x3F555555`): 4 `base` effect routines (`0x1C9518`, `0x1CBA28`, `0x1D3FB0`, `0x1D66C4`).

> **Note on `--vsync-hz 50` vs `--vsync-hz 60`:** `--vsync-hz 50` produces exact original PAL timing (25 FPS 3D / 50 FPS Desktop). `--vsync-hz 60` (the default) provides smoother 30 FPS 3D / 60 FPS Desktop pacing with no audio desync, with only a slight ~1.2× speed factor on the PAL-compensated subset of animations/events.

---

## 3. Subsystem Audit

| Subsystem | Key Functions | Per-Tick Coupling |
| --- | --- | --- |
| **Skeletal Animation (`ccAnm`)** | `ccAnm::_AnimateForward` (`0x151820`), `ccAnm::SetAnmCtrlWork` (`0x14FBE0`), `ccAnmCtrlFloat_Set` (`0x145550`) | **Supports fractional Q8.8 subframes**, interpolating keyframes smoothly. However, 119 `ovl_gcmn` functions (241 call sites) synchronize hitboxes, SFX, and combo windows against integer frames and separate tick counters. |
| **Player Movement & Physics** | `ovl_gcmn::sub_004230A0`, `sub_00423680`, `sub_004BB270`, `WORLD_MAN::SetCharPosition` (`0x1A1080`) | Hardcoded per-tick velocity constants (`6.2f`, `1.3f`, `0.08f` smoothing) and direct `pos += vel` integration with no `dt`. |
| **Camera Orbit & Shake** | `ccThCamera` (`0x160C00`), `cameraPosCalc` (`0x161EB0`), `avoidObstacle` (`0x162AD0`), `cameraShake` (`0x163380`) | Hardcoded stick orbit factors, fixed `0x1F4` angle steps, fixed damping divisors (`300.0f`, `4.0f`), and per-tick integer shake countdowns at `0x28B570`. |
| **Cooperative Coroutine Sleeps** | `ccBreathThread` (`0x1598C0`), `ccTscb::Breath` (`0x1593A0`) | **377 calls across 82 `ovl_gcmn` functions** (368× `Breath(1)`) and **195 calls across 46 `base` functions**, waking once per rendered frame. |
| **Battle, AI, Cooldowns, Status** | `ovl_gcmn` state machines | **1,759 hardcoded `±1` struct-field counter sites across 478 functions** and **359 direct float `+=`/`-=` integrators across 145 functions**. |
| **Particles & Skill Effects** | `ccEffObj::Animate` (`0x13B280`), `ccParticle::Main` (`0x1BD760`), `ccEffect::Main` (`0x1C21E0`, 34 KB), `ccEffect::MainStr` (`0x1D74A0`) | Integer frame counters (`uint16_t` / `int16_t` `+1` per tick) and switch-driven per-tick state machines. |
| **Cutscenes & Event Scripts** | `ccStream::DecodeFrameSection` (`0x14D2E0`), `ccEvent::Execute` (`0x1A58D0`, 40 KB) | Streamed cutscenes decode whole integer frames (`sra $a1, $v1, 8` at `0x14D3B4`) without pose interpolation; event scripts rely on `ccBreathThread` and `1.2f` steps. |
| **3D Draw Submission** | `ccAnm::Draw` (`0x151A90`), `ccSystem::Ctrl` (`0x10AD70`) | No persistent scene graph: each gameplay thread emits transient DMA/VIF packets directly during its logic tick. |

---

## 4. Viable Future Paths (If 60 FPS Visuals Are Pursued Later)

Because scaling ~500+ tightly coupled game-logic functions safely is impractical and fragile, any future 60 FPS visual enhancement should leave the guest 30 Hz simulation untouched and operate at the rendering/presentation boundary:

1. **Host-side camera & transform interpolation:** Capture per-frame `ccCam` view matrices and `ccObj`/`ccAnm` world transforms across two consecutive 30 Hz ticks and replay an interpolated Vulkan render pass on the intermediate 60 Hz frame.
2. **Presentation-level frame interpolation:** Generate intermediate display frames on the Vulkan presenter using motion estimation while keeping 2D HUD layers cleanly composited.
