# Credits & Third-Party Notices

This enhanced PS Vita port of **LEGO Star Wars: The Complete Saga** builds on the work of the PS Vita homebrew community and open-source libraries listed below.

## Core Port & Base Repositories
- **Jan Smialkowski (`gm666q`)** — Original [`lswtcs-vita`](https://github.com/gm666q/lswtcs-vita) port (MIT License)
- **Andy "The FloW" Nguyen** — Original Android `.so` loader ([`gtasa_vita`](https://github.com/TheOfficialFloW/gtasa_vita)), [`so_util`](https://github.com/TheOfficialFloW/so_util), original [`kubridge`](https://github.com/TheOfficialFloW/kubridge), and [`FdFix`](https://github.com/TheOfficialFloW/FdFix)
- **Volodymyr Atamanenko (`v-atamanenko`)** — [`soloader-boilerplate`](https://github.com/v-atamanenko/soloader-boilerplate), [`FalsoJNI`](https://github.com/v-atamanenko/FalsoJNI), and sound/porting guidance (MIT License)
- **Rinnegatamante** — [`vitaGL`](https://github.com/Rinnegatamante/vitaGL) (LGPL-3.0), [`vitaShaRK`](https://github.com/Rinnegatamante/vitaShaRK) (LGPL-3.0), [`ShaRKBR33D`](https://github.com/Rinnegatamante/ShaRKBR33D), [`math-neon`](https://github.com/Rinnegatamante/math-neon) Vita port (MIT License), and rendering/audio assistance
- **bythos14** — Community [`kubridge`](https://github.com/bythos14/kubridge) v0.3.1+ fork (GPL-3.0, external runtime plugin)
- **GrapheneCt** — [`CapUnlocker`](https://github.com/GrapheneCt/CapUnlocker) (4th CPU core unlock support)
- **CatoTheYounger97** — APK & game data extraction guide

## Libraries, Algorithms & Patterns Used in Final Build
| Component | Author / Source | License | Role |
| :--- | :--- | :--- | :--- |
| `lswtcs-vita` loader base | Jan Smialkowski, Volodymyr Atamanenko, Rinnegatamante, Andy Nguyen | MIT | Core Android SO loader |
| `FalsoJNI` (`lib/falso_jni`) | Volodymyr Atamanenko | MIT | Minimal JNI bridge |
| `so_util` (`lib/so_util`) | Andy Nguyen | MIT | Dynamic ARMv7 `.so` loader & hook utility |
| `fios` (`lib/fios`) | `soloader-boilerplate` contributors | MIT | PS Vita FIOS2 async I/O & RAM cache wrapper |
| `libc_bridge` (`lib/libc_bridge`) | VitaSDK / `soloader-boilerplate` contributors | MIT | `SceLibcBridge` stubs |
| `xxHash` (`lib/xxhash`) | Yann Collet | BSD 2-Clause | Fast texture hashing for DXT1 cache |
| `sha1` (`lib/sha1`) | Brad Conte | Public Domain | One-time `libTTapp.so` integrity verification |
| `font8x8.h` (`source/utils/font8x8.h`) | Public domain 8×8 ASCII bitmap font | Public Domain | Overlay & Mini-HUD bitmap text |
| `opensl_vita.c` audio thread pattern | Adapted from [SoLoud](https://github.com/jarikomppa/soloud) `vita_homebrew` backend (Jari Komppa) | Zlib / libpng | Dedicated double-buffered `sceAudioOut` mixer thread |
| `vitaGL` (static link, patched) | Rinnegatamante | LGPL-3.0 | OpenGL ES 2.0 → `sceGxm` backend (`patches/vitaGL.patch`) |
| `vitaShaRK` (static link) | Rinnegatamante | LGPL-3.0 | Runtime `SceShaccCg` shader compiler |
| `math-neon` (static link) | Lachlan Tychsen-Smith (port by Rinnegatamante) | MIT | ARM NEON single-precision math |
| `vitasdk-softfp` | VitaSDK contributors | Various (permissive / GCC runtime) | SoftFP ARMv7 Vita toolchain |
| `kubridge.skprx` (external plugin) | Andy Nguyen / bythos14 | GPL-3.0 | Required runtime kernel plugin (not bundled) |
| `FdFix` / `rePatch` (external plugin) | Andy Nguyen / dots-tb | — | Required runtime suspend/resume fd fix (not bundled) |

## Additional Tools & Testing
- **PrincessLog** — Used during development/debugging for live UDP logging.
- **AI Assistance** — Fixes, ARMv7 reverse-engineering analysis, custom OpenSL ES backend rewrite, texture caching, and in-game overlay enhancements were created with AI assistance.

## Trademark & Game Rights
**LEGO® Star Wars™: The Complete Saga** © TT Games Publishing Ltd. / The LEGO Group / Lucasfilm Ltd. / Disney Enterprises, Inc. This project contains no original game code, executables, or assets.
