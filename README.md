<div align=center>

<img src="extras/screenshots/banner.png" alt="Banner" width="35%">

</div>

<h1 align=center>LEGO Star Wars: The Complete Saga · PS Vita Port (Enhanced)</h1>

<p align=center>
  <a href="#features--improvements">Features</a> •
  <a href="#setup-instructions-for-players">How to Install</a> •
  <a href="#in-game-overlay">In-Game Overlay</a> •
  <a href="#controls">Controls</a> •
  <a href="#known-issues">Known Issues</a> •
  <a href="#build-instructions-for-developers">How to Compile</a> •
  <a href="#credits">Credits</a> •
  <a href="#license">License</a>
</p>

**LEGO Star Wars: The Complete Saga** is a LEGO-themed action-adventure game spanning Episodes I–VI of the Skywalker Saga.

This repository contains an enhanced PS Vita loader for **the Android release of LEGO Star Wars: The Complete Saga v2.0.2.02 (20202)**, built on top of the original [lswtcs-vita](https://github.com/gm666q/lswtcs-vita) port by Jan Smialkowski and the [Android SO Loader by TheFloW](https://github.com/TheOfficialFloW/gtasa_vita).

> **AI Assistance Notice:** The fixes, reverse-engineering work, audio backend rewrite, caching layer, and in-game overlay enhancements in this release were developed with AI assistance. Although tested on real PS Vita hardware, **bugs may still occur**.

---

## Disclaimer

**LEGO® STAR WARS™: THE COMPLETE SAGA** software © 2022 TT Games Publishing Ltd. LEGO, the LEGO logo, the Brick and the Knob configurations and the Minifigure are trademarks of the LEGO Group. © 2022 The LEGO Group. LucasArts and the LucasArts logo are registered trademarks of Lucasfilm Ltd. © 2022 Lucasfilm Entertainment Company Ltd. or Lucasfilm Ltd. ® or TM as indicated, which are owned by Disney Enterprises, Inc. All rights reserved.

This project is **unofficial** and is not endorsed or affiliated with any of the trademark holders.

**No copyrighted game files are included.** To play this port, you must own a legal copy of the Android game (`.apk` + data files) and extract them yourself.

---

## Features & Improvements

Compared to the original upstream port:
- **Custom OpenSL ES Audio Backend (`source/reimpl/opensl_vita.c`):** Completely replaces VitaSDK's buggy `libOpenSLES.a` (which suffered from a use-after-free bug causing crackling and dropped SFX). Uses a static 32-voice mixer, Q16.16 fixed-point resampling, double-buffered 44.1 kHz stereo output, and a dedicated audio thread pinned to Core 3 (with CapUnlocker) or Core 2.
- **Cutscene Freeze & Loop Fix:** Fixed engine cutscenes freezing on frame 1 and looping endlessly (`SO_CONTINUE_TYPED` ABI fix for `float dt`).
- **Gameplay Crash Fix:** Fixed CDRAM heap corruption race condition via thread-safe `vitaGL` heap handling (`HAVE_CUSTOM_HEAP=1`) and missing zero-initialization in `textures.c` (see [`patches/vitaGL.patch`](patches/vitaGL.patch)).
- **Right Analog Camera Fix:** Patched two unsigned VFP conversions (`vcvt.u32.f32` → `vcvt.s32.f32`) in `MoveGameCamera` so camera rotation works in all directions (left/right/up/down).
- **Persistent DXT1 Texture Cache & Faster I/O:** Morton-swizzled DXT1 textures are cached to `ux0:data/lswtcs/tex_dxt1.cache` using a 512 KB write-behind RAM buffer (capped at 24 MB), paired with tuned 32 KB FIOS2 / read-ahead blocks.
- **In-Game Overlay (replaces separate `configurator.bin`):** Full English OpenGL ES 2.0 overlay with live settings, dynamic responsive scaling & scrolling for `960×544`, `720×408`, and `640×368`, and selectable toggle shortcut (default `L + R + START`).
- **PS Vita Button Icons:** Procedurally renders crisp `@2x` PS Vita button icons (Cross, Circle, Square, Triangle, L/R, L2/R2, L3/R3, ST/SL, D-Pad) directly into the game's `QFont2DButtons` atlas.
- **Boot Language Select Removed:** Skips the mandatory startup language picker; language is configurable from the Overlay (`SYSTEM` tab).
- **Locked 60 FPS Cap & Plugin-Friendly 444 MHz Default:** Runs with V-Sync always ON at a fixed 60 FPS cap. Sets CPU clock to 444 MHz once at startup so external plugins like PSVshell can freely override it.
- **Quality-of-Life Additions:** Mini-HUD (FPS / frame ms / free RAM / battery %, selectable corner — no system clock), live Brightness pass (50–150%), Front Touchscreen toggle, separate Right Stick X/Y sensitivity, Swap Analog Sticks, full 12-button & 4-rear-zone remapper, and one-click DXT1 Cache clear.

---

## Setup Instructions (For Players)

1. **Firmware:** 3.60 / 3.65 Ensō recommended.
2. **Required Plugins:** Install/update [kubridge](https://github.com/bythos14/kubridge/releases/) (**v0.3.1 or newer**) and [FdFix](https://github.com/TheOfficialFloW/FdFix/releases/) (skip `fd_fix.skprx` if you use rePatch):
   ```ini
   *KERNEL
   ur0:tai/kubridge.skprx
   ur0:tai/fd_fix.skprx
   ```
3. **Shader Compiler:** Ensure `ur0:/data/libshacccg.suprx` is present (use [ShaRKBR33D](https://github.com/Rinnegatamante/ShaRKBR33D/releases/latest) if needed).
4. **Game Data (v2.0.2.02 / 20202 required):**
   - Extract `lib/armeabi-v7a/libTTapp.so` from your legal `.apk` to `ux0:data/lswtcs/libTTapp.so`.
     - Expected SHA-1: `291321330a3789414cab7d411dae64debc990ad6`
   - Copy `Audio.dat`, `Levels.dat`, `Others.dat`, and `Textures.dat` to `ux0:data/lswtcs/`.
5. **Install VPK:** Install `lswtcs.vpk`.
6. *(Optional)* Install [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker) to let the dedicated audio mixer thread use the 4th CPU core.

> **First Launch Notice:** The very first launch may take noticeably longer while the loader verifies `libTTapp.so` and builds persistent cache files (`ux0:data/lswtcs/tex_dxt1.cache`). Subsequent launches will load significantly faster.

---

## In-Game Overlay

Press **`L + R + START`** anytime in-game (changeable in `SYSTEM` to `SELECT + START` or `L + SELECT`).

| Tab | Options |
| :--- | :--- |
| **GRAPHICS (LIVE)** | Shadows, Reflections, Bloom, Speed Blur, Brightness (50–150%), Mini-HUD (`Off` / `FPS` / `FPS + ms` / `FPS + Bat%` / `Full`), HUD Position (4 corners), Game FPS (`FPSDISPLAY`), PS Vita Icons (`[RESTART]`) |
| **DISPLAY [RESTART]** | Resolution (`960×544` / `720×408` / `640×368`), MSAA (`Off` / `2x` / `4x`), Triple Buffering, Anisotropy (`Off` / `2x` / `4x` / `8x`), Texture Filter, Mipmaps, Save & Restart |
| **CONTROLS** | Analog Deadzone, Right Stick Sens X/Y, Invert Camera X/Y, Swap Analog Sticks, Front Touchscreen On/Off, Rear Touchpad On/Off, 12-button remapper, 4 rear touch zones, Reset Controls |
| **SYSTEM** | Live Stats, Language (`Auto` / `EN` / `FR` / `DE` / `ES` / `IT` / `DA`), Overlay Shortcut, DXT1 Cache size & Clear/Restart, Debug Logs, Reset All Defaults, Save & Close, Restart Game |

- Navigation: `L` / `R` switch tabs, `D-Pad Up/Down` select, `Left/Right` or `Cross (X)` change, `Circle (O)` close & save.
- All settings are persisted to `ux0:data/lswtcs/config.txt`.

---

## Controls

| Vita Button | Default Action |
| :---: | :--- |
| Left Stick / D-Pad | Move |
| Right Stick | Camera |
| Cross (`X`) | Jump |
| Circle (`O`) | Special (Force / Build / Use) |
| Square (`[]`) | Action (Attack) |
| Triangle (`/\`) | Tag (Switch character) |
| L1 / R1 | Character toggle |
| Rear Touchpad (4 zones) | L2 / R2 / L3 / R3 (remappable) |
| Start | Pause / Menu |
| Select | Back / Cancel |

All 12 action buttons, rear touchpad zones, touchscreens, and stick swap/sensitivity are customizable inside the Overlay.

---

## Known Issues

- **Bugs may still occur** — this build is community/AI-assisted and has not been exhaustively tested across 100% of episodes and bonus levels.
- First launch takes longer while building the DXT1 texture cache (`ux0:data/lswtcs/tex_dxt1.cache`).
- Fixed 60 FPS cap (the 30 FPS toggle was removed from the Overlay; V-Sync is always enabled).
- Minor audio stutter can occasionally happen during heavy streaming bursts.

---

## Build Instructions (For Developers)

Requirements:
- [`vitasdk-softfp`](https://github.com/vitasdk-softfp/vdpm)
- [`vitaShaRK`](https://github.com/Rinnegatamante/vitaShaRK)
- [`vitaGL`](https://github.com/Rinnegatamante/vitaGL) at base commit `0346b5fb3c2dbaef4cc8ab55073a4bf8dbdd2c9c`, patched with [`patches/vitaGL.patch`](patches/vitaGL.patch), compiled with:
  ```bash
  make -j$(nproc) SOFTFP_ABI=1 NO_DEBUG=1 NO_SPLASHSCREEN=1 SAFE_DRAW=1 SAFE_ETC1=1 HAVE_CUSTOM_HEAP=1 install
  ```
- **No external `libOpenSLES.a` is needed** — the loader ships its own `source/reimpl/opensl_vita.c`.

Quick build options:
- **GitHub Actions:** Push to GitHub — `.github/workflows/build.yml` builds `lswtcs.vpk` automatically.
- **Docker (Windows):** Run `.\build_docker.ps1` → outputs `.\out\lswtcs.vpk`.
- **WSL / Ubuntu Linux:** Run `chmod +x build_wsl.sh && ./build_wsl.sh` → outputs `./out/lswtcs.vpk`.
- **Manual CMake:**
  ```bash
  cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
  cmake --build build -j$(nproc)
  ```

---

## Credits

See [CREDITS.md](CREDITS.md) for the complete list of contributors, libraries, and third-party licenses.

---

## License

The loader source code in this repository is distributed under the **MIT License** — see [LICENSE](LICENSE).

> **Important Binary / Third-Party Notice:** Compiled releases (`lswtcs.vpk` / `eboot.bin`) statically link **`vitaGL`** and **`vitaShaRK`**, which are licensed under **LGPL-3.0**. Modifications applied to `vitaGL` are published in [`patches/vitaGL.patch`](patches/vitaGL.patch), and the full LGPL-3.0 / GPL-3.0 license texts are included in `patches/` (`vitaGL-COPYING.LESSER`, `vitaGL-COPYING`). See [CREDITS.md](CREDITS.md) for every component's license.
