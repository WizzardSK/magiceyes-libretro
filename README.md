# magiceyes libretro core

A libretro core of [magiceyes](https://github.com/zdiemer/magiceyes), the emulator for Game Park Holdings' handhelds (GP2X F100/F200, GP2X Wiz, GP2X Caanoo), for RetroArch and other libretro frontends. magiceyes runs a game's ARM program on Unicorn and reimplements the device's video, audio, input and DRM hardware; its libretro frontend came from upstream's `feat/libretro-core` branch. This fork keeps it on the `libretro` branch, with the builds, fixes and docs below; magiceyes' own documentation is in [README.magiceyes.md](README.magiceyes.md) and `docs/`.

The core is preliminary and not on the libretro buildbot yet.

<table>
  <tr>
    <td align="center"><img src="docs/img/libretro/knightlore-title.png" width="250" alt="Knight Lore"><br><sub><b>Knight Lore</b></sub></td>
    <td align="center"><img src="docs/img/libretro/knightlore.png" width="250" alt="Knight Lore"><br><sub><b>Knight Lore</b></sub></td>
    <td align="center"><img src="docs/img/libretro/madbomber-title.png" width="250" alt="Mad Bomber"><br><sub><b>Mad Bomber</b></sub></td>
  </tr>
  <tr>
    <td align="center"><img src="docs/img/libretro/madbomber.png" width="250" alt="Mad Bomber"><br><sub><b>Mad Bomber</b></sub></td>
    <td align="center"><img src="docs/img/libretro/lbreakout-title.png" width="250" alt="LBreakout"><br><sub><b>LBreakout</b></sub></td>
    <td align="center"><img src="docs/img/libretro/lbreakout.png" width="250" alt="LBreakout"><br><sub><b>LBreakout</b></sub></td>
  </tr>
</table>

<sub>GP2X freeware from the openhandhelds archive, in the core on Linux aarch64 (25.12.2026).</sub>

## Status

| Area | Status |
|---|---|
| GP2X games, static (their own SDL inside) | ✅ working: Mad Bomber, LBreakout |
| GP2X games, dynamic (the firmware's glibc and libraries) | ✅ working with the firmware (below): Knight Lore |
| GP2X Wiz and Caanoo games | ⚠️ untested in the core; magiceyes runs them, their rootfs has to be staged by hand (see [docs/LIBRETRO.md](docs/LIBRETRO.md)) |
| Video (RGB565, the size follows the game) | ✅ working |
| Sound | ✅ working |
| RetroPad, touch screen through the pointer | ✅ RetroPad working; ⚠️ touch untested |
| Savestates | ✅ upstream's fixed 96 MB state; rewind and run-ahead are heavy |
| Linux x86_64, aarch64 | ✅ aarch64 tested in RetroArch; x86_64 runs the smoke test in CI |
| Windows x86_64 | ⚠️ built, untested |
| Android arm64-v8a, x86_64 | ⚠️ built, untested |
| libretro buildbot | ⚠️ `.gitlab-ci.yml` written, not submitted yet |

## Installing

- The core for your platform from the [libretro-latest release](https://github.com/WizzardSK/magiceyes-libretro/releases/tag/libretro-latest) (`magiceyes_libretro_linux-x86_64.so`, `_linux-aarch64.so`, `_windows-x86_64.dll`), renamed to `magiceyes_libretro.so` (`.dll`) in RetroArch's cores folder, and [`magiceyes_libretro.info`](magiceyes_libretro.info) in its info folder.
- Content: a game's `.gpe`, or the game's `.zip` as it was published (the core unpacks it and starts the `.gpe` inside).
- Static games need nothing else. Dynamic games need the GP2X firmware's root file system: put GPH's full firmware zip, `F100_4.0.0_080307.zip` (or another F100/F200 zip with `gp2xfs.tar.gz` inside), in `system/magiceyes/firmware/`, and at the next start the core unpacks it into `system/magiceyes/rootfs/`. The firmware is not distributed with the core.
- Games write their files (high scores, options) to `saves/magiceyes/saves/`, one folder per game.

## Controls

| RetroPad | GP2X |
|---|---|
| D-pad | joystick, with its diagonals |
| B, A, Y, X | A, B, X, Y (the same positions) |
| L, R | L, R |
| Start, Select | Start, Select |
| L3 | stick click |

## Core options

| Option | Values | Notes |
|---|---|---|
| Timing model | Synchronized / Asynchronous | Synchronized (default): one 60 Hz slice of the guest per frame, stopped between frames, so pause and frame advance hold the game; Asynchronous: the guest runs free, as in standalone magiceyes |
| Pointer/touch input | Enabled / Disabled | the frontend's pointer as the F200, Wiz and Caanoo touch screen |

## What this fork changed

- `aarch64_memhook.py`, a patch for magiceyes' Unicorn: Unicorn 2.0.1 forces its memory-hook slow path only in the x86-64 backend, so on an ARM64 host the hooks behind the blitter, the timers and the display registers never ran, and games stopped on their loading screen.
- `stat64` reports files as root's, as `getuid()` does. With the host's owner passed through, libmikmod judged the game's folder read-only, SDL_mixer's `Mix_OpenAudio` failed, and games ran silent or stopped on an error screen (Knight Lore's red one) whenever the host user was not root.
- The firmware staging at load, the CI below, and `ME_LIBRETRO_PRESS` / `ME_LIBRETRO_DUMP` in the smoke host (`tools/test/libretro_smoke.c`), to press buttons and write frames in a test without a frontend.

## Building

The core is built against magiceyes' patched Unicorn: `.ci/libretro-build.sh` clones Unicorn 2.0.1, applies `host/engine/fork-patches/patches.list` in order, builds it with CMake and Ninja, and then the core with `Makefile.libretro`.

```
bash .ci/libretro-build.sh unix    # magiceyes_libretro.so (x86_64 or aarch64, native)
bash .ci/libretro-build.sh win     # magiceyes_libretro.dll (cross-compiled with MinGW-w64)
bash .ci/libretro-build.sh android arm64-v8a   # magiceyes_libretro_android.so (the NDK in ANDROID_NDK_HOME; or x86_64)
```

The workflow in `.github/workflows/libretro.yml` builds the Linux, Windows and Android cores, runs Mad Bomber in the smoke host on both Linux architectures and publishes the release; `.gitlab-ci.yml` is the recipe for the libretro buildbot. The libretro frontend is in `host/libretro/`, its notes in [docs/LIBRETRO.md](docs/LIBRETRO.md).

## License

GPL-2.0, as magiceyes. The games and the firmware are not part of it and are not distributed here.
