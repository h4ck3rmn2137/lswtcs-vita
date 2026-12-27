# Changelog (vs. upstream `lswtcs-vita`)

## Audio
- Completely removed VitaSDK's buggy `libOpenSLES.a` (fixed critical use-after-free in `avail_buffers[32]`).
- Implemented custom `source/reimpl/opensl_vita.c`: static 32-voice pool, zero heap allocation in audio path, Q16.16 resampling to 44.1 kHz stereo, double-buffered `sceAudioOut` mixer thread pinned to Core 3 (CapUnlocker) or Core 2.
- Registered `AndroidNuSoundClockThread` on Core 2 at elevated priority (80) to reduce streaming stalls during background I/O.

## Fixes & Stability
- **Cutscenes:** Fixed cutscenes freezing on frame 1 and looping forever (`SO_CONTINUE_TYPED` / `SO_CONTINUE_VOID_TYPED` ABI fix for `float dt`).
- **Right Analog Camera:** Patched two `vcvt.u32.f32` instructions in `MoveGameCamera` to `vcvt.s32.f32` so left/up camera movement works properly.
- **Gameplay Crash:** Fixed CDRAM heap corruption race condition by rebuilding `vitaGL` with `HAVE_CUSTOM_HEAP=1` and adding missing `vgl_memset` zero-initialization in `textures.c` (`patches/vitaGL.patch`).
- **Menu Text Boxes:** Patched `SmartTextEx` to strip unwanted mobile touch-hitbox rectangles around menu labels.
- **Language Screen:** Disabled mandatory boot-time language selection (`NuLanguageConsoleSelectable` hook + `Text_SetLanguage` override).
- **VitaGL Splashscreen:** Disabled via `NO_SPLASHSCREEN=1`.

## Performance & Loading
- Added persistent Morton-swizzled DXT1 texture cache (`ux0:data/lswtcs/tex_dxt1.cache`, capped at 24 MB) with a 512 KB in-RAM write-behind buffer.
- Tuned FIOS2 RAM cache and `io.c` read-ahead buffer to 32 KB blocks.
- One-time SHA-1 verification of `libTTapp.so` cached by file size to speed up subsequent launches.
- Removed `CPU Clock` spam: sets `444 MHz` once at boot so external plugins (e.g. PSVshell) can freely override clocks.
- Locked to fixed 60 FPS cap with V-Sync always ON (removed broken 30 FPS toggle).

## In-Game Overlay & QoL
- Replaced external `configurator.bin` with a native OpenGL ES 2.0 in-game Overlay (100% English) with full GL state save/restore (including vertex attributes 0..2).
- Dynamic responsive scaling & vertical scrollbar for `960×544`, `720×408`, and `640×368`.
- Added procedural `@2x` PS Vita button icons (`vita_buttons.c`) with fixed `@2x` UV scaling for `QFont2DButtons`.
- Reorganized tabs: `GRAPHICS (LIVE)`, `DISPLAY [RESTART]` (moved Anisotropy & Texture Filter here), `CONTROLS`, `SYSTEM` (moved Language here).
- Added:
  - Expanded Mini-HUD (`Off` / `FPS` / `FPS + ms` / `FPS + Bat%` / `Full` with free RAM & battery %, 4 corner positions — no system clock).
  - Live Brightness pass (50–150%, implemented as fullscreen blend pass since `NuVideoSetBrightnessPS` is a stub).
  - Front Touchscreen On/Off toggle.
  - Separate Right Stick X/Y sensitivity + Swap Analog Sticks.
  - Full 12-button & 4-rear-touch-zone remapper.
  - Selectable Overlay toggle shortcut (`L+R+START` / `SELECT+START` / `L+SELECT`).
  - DXT1 Cache size display & Clear/Restart button.
