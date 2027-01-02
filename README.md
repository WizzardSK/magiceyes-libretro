# Portux libretro core

Portux runs the native programs of Linux handhelds in RetroArch and other libretro frontends. It began as a libretro core of [magiceyes](https://github.com/zdiemer/magiceyes) (named for the MagicEyes chips in GPH's handhelds) and was renamed Portux (portable + Linux) on 27.12.2026, as it now runs much more than those handhelds; its option keys and folders changed from `magiceyes` to `portux` with it (the core moves an existing `system/magiceyes` and `saves/magiceyes` over by itself). magiceyes is the emulator for Game Park Holdings' handhelds (GP2X F100/F200, GP2X Wiz, GP2X Caanoo), for RetroArch and other libretro frontends. magiceyes runs a game's ARM program on Unicorn and reimplements the device's video, audio, input and DRM hardware. This fork also runs the games of other Linux handhelds on it: the OpenPandora (ARM), the native (PDK) games of Palm/HP webOS (HP TouchPad, Palm Pre), and the MIPS ones, the Dingoo A320 under Dingux, the GCW Zero under OpenDingux (and the Anbernic RG350 family, which runs its packages), the Anbernic RS-90 under OpenDingux 2022, and the RetroFW handhelds (RS-97 and its kin), plus the ARM ones with MiyooCFW (BittBoy, PocketGo) and the FunKey S; its libretro frontend came from upstream's `feat/libretro-core` branch. This fork keeps it on the `libretro` branch, with the builds, fixes and docs below; the standalone emulator (its viewer, Windows bundle, test harness and MCP server) and its documentation are upstream's, not in this branch.

The core is preliminary and not on the libretro buildbot yet.

## Status

| Area | Status |
|---|---|
| GP2X games, static (their own SDL inside) | ✅ working: Mad Bomber, LBreakout |
| GP2X games, dynamic (the firmware's glibc and libraries) | ✅ working with the firmware (below): Knight Lore |
| GP2X Wiz and Caanoo games | ✅ working with the firmware (below): New Super Pang, L'Abbaye des Morts, Epic Freefall |
| OpenPandora games (`.pnd`) | ✅ working with the firmware (below): Sqrxz 3, Blockrage, Black-Box, Fachoda Complex; OpenGL ES 1.1 and 2.0 games on the host's GPU (Linux; ES 1.1 emulated over ES 2.0 where the host has no ES 1), also through the GLES build of SDL 1.2 (`SDL_OPENGLES`): Dino Defense, CPUVextor; X11 games through a stand-in Xlib that draws (windows, events, images, pixmaps, GCs, polygons, lines and arcs, clipping) for Allegro, SDL-on-X11 and Qt 4's X11 paint engine: Excellent Bifurcation, BeastieWorker, Retrobattle, Deadly Caves, Skull; ❌ GTK games (Golly), Qt 4 still in progress (Tubularix) |
| webOS games (`.ipk`, PDK: SDL 1.2 and libpdl) | ✅ working with the webOS Doctor (below): HP TouchPad and Palm Pre apps, multi-touch as the pointer, the picture turned for phone games; ❌ web (HTML/JS) apps, which need Luna |
| Maemo games (`.deb`, Nokia N900, and N800/770 packages) | ✅ working with the N900 firmware and the Fremantle packages (below): Angry Birds, Galaga, PAC-MAN CE, Bounce, Siberdrome; X11 and Qt 4 through the stand-in Xlib; ❌ GLES on X11 (QML with QGLWidget) |
| MeeGo Harmattan games (`.deb`, Nokia N9) | ✅ working with the N9 firmware (below): Doodle Jump, Duck Hunt, Flappy Bird, Bejeweled 2, Monopoly, The Sims 3; ❌ Unity games, GT Racing |
| Sharp Zaurus programs (`.ipk`, Qtopia) | ✅ working with the Cacko ROM (below), Java programs through Jeode |
| LeapFrog Didj, Leapster Explorer, LeapPad Explorer, Leapster GS, LeapPad2 (cartridge dumps, `.lfp`, `.tar` packages) | ✅ working with each device's firmware (below) |
| Samsung Smart TV (Orsay) native apps (the store's `.zip` with `game.so`) | ✅ working with `portux_rootfs-eabi.zip`, no TV firmware needed: Angry Birds, Family Band, Haunted Mine, Popstar 2, Pop Star Run off, Ostrich Fury, Cyberbike; ❌ web (JavaScript) apps, and some native ones still stay black |
| Sailfish OS | ⚠️ in progress, not usable from RetroArch yet |
| Dingux games (Dingoo A320, MIPS) | ✅ working with the firmware (below), always with asynchronous timing |
| GCW Zero games (`.opk`) | ✅ working with the firmware (below): OpenTyrian, Cave Story, SuperTux; with the OpenDingux beta 2020 firmware also glutexto; ❌ no analog stick, no SDL2/GLES games yet |
| RS-90 games (`.opk`) | ✅ working with the firmware (below): Homing Fever, Snek (SDL 1.2 on KMS/DRM, 240x160) |
| RetroFW games (`.opk`) | ✅ working with the firmware (below): Biniax2, Vorton, Zelda: Navi's Quest |
| MiyooCFW games | ✅ working with the firmware (below): Cave Story, OpenTyrian, Wolfenstein 3D |
| FunKey S games (`.opk`) | ✅ working with the firmware (below): Heboris, XRick, Dinothawr (240x240) |
| Video (RGB565, the size follows the game) | ✅ working |
| Content through the frontend's VFS (Android storage access framework) | ✅ copied into `saves/portux/cache/vfs/` with its folder (a `.zip`, `.pnd` or `.opk` alone), then loaded from there |
| Sound | ✅ working (OSS `/dev/dsp`, and ALSA for the GCW Zero) |
| RetroPad, touch screen through the pointer | ✅ RetroPad working; ⚠️ touch untested |
| Savestates | ✅ upstream's fixed 96 MB state; rewind and run-ahead are heavy |
| Linux x86_64, aarch64 | ✅ aarch64 tested in RetroArch; x86_64 runs the smoke test in CI |
| Windows x86_64 | ⚠️ built, untested |
| Android arm64-v8a, x86_64 | ⚠️ built, untested |
| libretro buildbot | ⚠️ `.gitlab-ci.yml` written, not submitted yet |

## Installing

- The core for your platform from the [libretro-latest release](https://github.com/WizzardSK/portux-libretro/releases/tag/libretro-latest) (`portux_libretro_linux-x86_64.so`, `_linux-aarch64.so`, `_windows-x86_64.dll`), renamed to `portux_libretro.so` (`.dll`) in RetroArch's cores folder, and [`portux_libretro.info`](portux_libretro.info) in its info folder.
- Content: a game's `.gpe`, or the game's `.zip` as it was published (the core unpacks it and starts the `.gpe` inside, or a Dingux `.dge`); an OpenPandora `.pnd` (bare or in a zip); a webOS `.ipk`; a Maemo or MeeGo Harmattan `.deb`; a Sharp Zaurus `.ipk`; a Samsung Orsay store `.zip`; a LeapFrog cartridge dump, `.lfp` or `.tar` package; a GCW Zero, RS-90, RetroFW or FunKey S `.opk`; a MiyooCFW game's zip.
- `portux_rootfs-eabi.zip` (and `portux_rootfs-armhf.zip` for the Miyoo Mini) from the release, where a device below needs it: unzipped into `system/portux/`, which gives `system/portux/rootfs-eabi/`.
- Static GP2X games need nothing else. Everything else needs the device's firmware, put in `system/portux/firmware/`; at the next start the core installs what it needs from it. The firmware is not distributed with the core.

| Device | Firmware file | Installed into |
|---|---|---|
| GP2X | GPH's `F100_4.0.0_080307.zip` (or another F100/F200 zip with `gp2xfs.tar.gz` inside) | `system/portux/rootfs/` |
| GP2X Wiz | GPH's `Wiz_1.1.0_090617.zip` | `system/portux/firmware/fw/wiz/` |
| GP2X Caanoo | GPH's `v1.6.1_rev167_caanoo.zip`, plus `portux_rootfs-eabi.zip` from the release | `system/portux/firmware/fw/caanoo/` |
| OpenPandora | a SuperZaxxon firmware zip (`SuperZaxxon176.zip`), plus `portux_rootfs-eabi.zip` | `system/portux/firmware/fw/pandora/` |
| webOS | the HP TouchPad's webOS Doctor 3.0.5 (`webosdoctorp305hstnhwifi.jar`), plus `portux_rootfs-eabi.zip` | `system/portux/firmware/fw/webos/` |
| Dingoo A320 | `Dingux Filesystem and GMENU2X setup pack.zip` | `system/portux/firmware/fw/dingux/` |
| GCW Zero | the OpenDingux rescue CD, `opendingux-rescue-cd-v0.3.iso`; or OpenDingux beta 2020 (`rg350-update-2020-05-04.opk`, uClibc, libstdc++ 6.0.20) | `system/portux/firmware/fw/gcw0/` |
| RS-90 | OpenDingux 2022's `rs90-update-2022-09-21.opk` (GitHub OpenDingux/buildroot release `od-2022.09.22`) | `system/portux/firmware/fw/rs90/` |
| RetroFW | the RetroFW 2.3 release's `rootfs.squashfs` | `system/portux/firmware/fw/retrofw/` |
| MiyooCFW | MiyooCFW's `rootfs.tar.xz` (GitHub MiyooCFW/sdcard, uClibc 1.0.28) | `system/portux/firmware/fw/miyoo/` |
| FunKey S | FunKey-OS 2.3.0's SDK, `FunKey-sdk-2.3.0.tar.gz` | `system/portux/firmware/fw/funkey/` |
| Maemo (N900) | the official N900 firmware `RX-51_2009SE_20.2010.36-2_PR_COMBINED_MR0_ARM.bin`, the free Fremantle packages (`.deb`, SDL, Qt and the rest a game needs) in `system/portux/firmware/maemo/`, plus `portux_rootfs-eabi.zip` | `system/portux/firmware/fw/maemo/` |
| MeeGo Harmattan (N9) | an official N9 firmware, `DFL61_*.bin` (`DFL61_HARMATTAN_40.2012.21-3_PR_LEGACY_001-OEM1-958_ARM.bin`), plus `portux_rootfs-eabi.zip` | `system/portux/firmware/fw/meego/` |
| Sharp Zaurus | Cacko 1.23's ROM zip (`cacko*.zip`); the packages games depend on (Jeode, libSDL, libstdc++ 2.95 `.ipk`) in `system/portux/firmware/zaurus/` | `system/portux/firmware/fw/zaurus/` |
| LeapFrog Didj | the Didj 1.32 system packages (`DIDJ-0x000E00*.lfp`), plus `portux_rootfs-eabi.zip` | `system/portux/firmware/fw/didj/` |
| Leapster Explorer | `Firmware Base.lfp`, `Language Pack.lf2` and `Language Pack EN.lf2`, plus `portux_rootfs-eabi.zip` | `system/portux/firmware/fw/lexplorer/` |
| LeapPad Explorer | `FW Base.lfp` with the same language packs (and `Keyboard Widget.lf2`, `Video Player (XMV).lf2`) in `system/portux/firmware/lpad/` | `system/portux/firmware/fw/lpad/` |
| Leapster GS | `Firmware Base.lfp` with the language packs in `system/portux/firmware/lgs/` | `system/portux/firmware/fw/lgs/` |
| LeapPad2 | its Firmware Base (`PAD2-*.lfp`) in `system/portux/firmware/lpad2/` | `system/portux/firmware/fw/lpad2/` |
| Samsung Orsay | none: `portux_rootfs-eabi.zip` from the release has the TV's runtime stand-in | `system/portux/rootfs-eabi/` |
- RetroArch shows only files whose extension a core's `.info` lists: without `portux_libretro.info` in its info folder, `.ipk` and `.deb` files are hidden in Load Content. Put the `.info` from the release there (Settings → Directory → Core Info shows the folder), or load the core first and then the content.
- Games write their files (high scores, options) to `saves/portux/saves/`, one folder per game.

## Controls

| RetroPad | GP2X, Wiz, Caanoo, Dingoo, GCW Zero, RS-90, RetroFW, MiyooCFW, FunKey S | OpenPandora |
|---|---|---|
| D-pad | joystick or d-pad, with its diagonals | d-pad (cursor keys) |
| B, A, Y, X | A, B, X, Y (the same positions) | A, B, X, Y (Home, End, PgDn, PgUp) |
| L, R | L, R | L, R |
| Start, Select | Start, Select | Start, Select |
| L3 | stick click | Return |

webOS games are played through the pointer (the touch screen), as on the device.

## Core options

| Option | Values | Notes |
|---|---|---|
| Timing model | Asynchronous / Synchronized | Asynchronous (default, 28.12.2026): the guest runs free, as in standalone magiceyes, with all of the host CPU (busy scenes slowed down synchronized, LBreakout on an aarch64 Chromebook); RetroArch's pause still holds it. Synchronized: one 60 Hz slice of the guest per frame (75 % of the frame's time), stopped between frames, so frame advance and run-ahead step it exactly. MIPS games always run asynchronously (synchronized, they corrupted their memory at random) |
| Pointer/touch input | Enabled / Disabled | the frontend's pointer as the F200, Wiz and Caanoo touch screen |
| webOS device | HP TouchPad / Palm Pre | the device a webOS app runs on (restart): TouchPad (1024x768, webOS 3.0.5) by default; Palm Pre (a Pre 2: 320x480, webOS 2.2.4) for the phone apps, which drew on a portrait screen and often rotate for themselves |
| webOS screen rotation | Automatic / Off / Turn left / Turn right / Upside down | turns the picture (and the touch input with it) of a webOS game that draws for a turned device. Automatic follows PDL_SetOrientation on a portrait picture, which is right for most phone games; TouchPad games say nothing reliable, so a game drawing sideways there needs its own setting |

## What this fork changed

- `aarch64_memhook.py`, a patch for magiceyes' Unicorn: Unicorn 2.0.1 forces its memory-hook slow path only in the x86-64 backend, so on an ARM64 host the hooks behind the blitter, the timers and the display registers never ran, and games stopped on their loading screen.
- `stat64` reports files as root's, as `getuid()` does. With the host's owner passed through, libmikmod judged the game's folder read-only, SDL_mixer's `Mix_OpenAudio` failed, and games ran silent or stopped on an error screen (Knight Lore's red one) whenever the host user was not root.
- The handhelds above other than GPH's: a MIPS (o32) CPU and syscall layer for the Dingux, GCW Zero, RS-90 and RetroFW games, and NPTL TLS (`set_thread_area`) for the newer uClibc; musl (RS-90, FunKey S); KMS/DRM with dumb buffers and atomic commits (`host/engine/drm.c`) for OpenDingux 2022's SDL; the `.pnd` and `.opk` launchers, which pass the launcher script's HOME and XDG dirs to the game; the firmware installers, which read squashfs, UBIFS, ISO 9660, xz, cpio, cramfs and FAT32 (xz-embedded is vendored in `host/engine/extract/`); the ALSA card alsa-lib plays through (`host/engine/alsa.c`).
- OpenPandora and webOS: stand-ins built on stock headers (`guest/src/`, `.ci/build-pandora-gl.sh`), shipped in `portux_rootfs-eabi.zip`: the Pandora's SDL 1.2 with Palm's `SDL_WebOsHook*` and multi-touch, `libpdl.so`, OpenGL ES passed to the host's GPU (`libglpass.so`), and an Xlib (`libX11.so.6`, with `libXext`, `libXxf86vm` and `libXcursor` linking it) that draws into the core's picture: windows and their events, images and pixmaps, GCs with clipping, fills, polygons, lines and arcs, and every extension reported absent so the firmware's libraries fall back.
- GP2X: the cramfs images a launcher script loop-mounts are unpacked (Cave Story); an `if [ -e /sys ]` branch runs the GP2X build, not the Wiz one.
- The firmware staging at load, the CI below, and `ME_LIBRETRO_PRESS` / `ME_LIBRETRO_DUMP` in the smoke host (`tools/test/libretro_smoke.c`), to press buttons and write frames in a test without a frontend.

## Building

The core is built against magiceyes' patched Unicorn: `.ci/libretro-build.sh` clones Unicorn 2.0.1, applies `host/engine/fork-patches/patches.list` in order, builds it with CMake and Ninja, and then the core with `Makefile.libretro`.

```
bash .ci/libretro-build.sh unix    # portux_libretro.so (x86_64 or aarch64, native)
bash .ci/libretro-build.sh win     # portux_libretro.dll (cross-compiled with MinGW-w64)
bash .ci/libretro-build.sh android arm64-v8a   # portux_libretro_android.so (the NDK in ANDROID_NDK_HOME; or x86_64)
```

The workflow in `.github/workflows/libretro.yml` builds the two Linux cores on every push and runs Mad Bomber in the smoke host on both Linux architectures; run by hand with `-f platforms=all` it builds every platform (Linux, Windows, Android; no macOS) and publishes the release; `.gitlab-ci.yml` is the recipe for the libretro buildbot. The libretro frontend is in `host/libretro/`, its notes in [docs/LIBRETRO.md](docs/LIBRETRO.md).

## License

GPL-2.0, as magiceyes. The games and the firmware are not part of it and are not distributed here.
