#!/bin/bash
# Cross-compile the OpenPandora GL and X11 stand-ins into $1 (default .): libglpass.so (EGL,
# GLES 1.1 and GLES 2.0 passed through to the host GPU, guest/src/glpass.c), the sonames games
# link against (libEGL, libGLES_CM, libGLESv1_CM, libGLESv2: empty libraries that only need
# libglpass.so), and libX11.so.6 (guest/src/fakex11.c). Same Wheezy armel sysroot and flags as
# build-pandora-shim.sh; the engine loads them from rootfs-eabi/pandora in place of the firmware's.
set -eu
OUT="$(mkdir -p "${1:-.}" && cd "${1:-.}" && pwd)"
REPO="$(cd "$(dirname "$0")/.." && pwd)"
CC="${CC:-arm-linux-gnueabi-gcc}"
BASE="${DEBIAN_MIRROR:-http://archive.debian.org/debian}"
MA=arm-linux-gnueabi
W="$(mktemp -d)"; trap 'rm -rf "$W"' EXIT
command -v "$CC" >/dev/null || { echo "need $CC (apt install gcc-arm-linux-gnueabi)"; exit 1; }
curl -sfL "$BASE/dists/wheezy/main/binary-armel/Packages.gz" -o "$W/P.gz"
deb_path(){ zcat "$W/P.gz" | awk -v p="$1" '$1=="Package:"{w=($2==p)} w&&$1=="Filename:"{print $2;exit}'; }
SYS="$W/sys"; mkdir -p "$SYS"
for p in libc6 libc6-dev linux-libc-dev; do
  curl -sfL "$BASE/$(deb_path $p)" -o "$W/$p.deb"
  dpkg-deb -x "$W/$p.deb" "$SYS"
done
GCCINC="$($CC -print-file-name=include)"
cc(){ $CC -shared -fPIC -O2 -fno-strict-aliasing -std=gnu99 -D_GNU_SOURCE \
   -march=armv5te -marm -mfloat-abi=soft -fno-stack-protector -D_FORTIFY_SOURCE=0 \
   --sysroot="$SYS" -B "$SYS/usr/lib/$MA" -L "$SYS/usr/lib/$MA" -L "$SYS/lib/$MA" -L "$OUT" \
   -nostdinc -I "$REPO/guest/src" -isystem "$GCCINC" -isystem "$SYS/usr/include/$MA" \
   -isystem "$SYS/usr/include" "$@"; }
python3 "$REPO/tools/glpass/gen_glpass.py"
# -Bsymbolic-functions: eglGetProcAddress hands out our own functions, also when a game defines a variable of that name (N9 Protoxide keeps glBindFramebufferOES as a pointer: it got its own variable back and ran its .bss)
cc -Wl,-soname,libglpass.so -Wl,-Bsymbolic-functions -o "$OUT/libglpass.so" "$REPO/guest/src/glpass.c"
# LeapFrog Didj (uClibc): libopengles_lite.so, the firmware's GLES 1.1 + EGL library, as glpass.
# Not linked to any libc (no NEEDED, no glibc symbol versions): its few libc calls bind to the
# Didj's uClibc at load; DT_HASH (sysv), as its old ld.so knows no GNU hash. The engine serves it
# from rootfs-eabi/didj.
mkdir -p "$OUT/didj"
cc -nostdlib -Wl,--hash-style=sysv -Wl,-z,norelro -Wl,-soname,libopengles_lite.so -Wl,-Bsymbolic-functions -o "$OUT/didj/libopengles_lite.so" "$REPO/guest/src/glpass.c" -lgcc
readelf -d "$OUT/didj/libopengles_lite.so" | grep -q NEEDED && { echo "libopengles_lite.so has NEEDED"; exit 1; }
echo > "$W/empty.c"
for so in libEGL.so libEGL.so.1 libGLES_CM.so libGLES_CM.so.1 libGLESv1_CM.so libGLESv1_CM.so.1 \
          libGLESv2.so libGLESv2.so.2; do
  cc -Wl,-soname,$so -Wl,--no-as-needed -o "$OUT/$so" "$W/empty.c" -lglpass
done
cc -Wl,-soname,libX11.so.6 -o "$OUT/libX11.so.6" "$REPO/guest/src/fakex11.c" -l:librt.so.1 -lpthread -Wl,--exclude-libs,ALL
# libvorbisfile.so.3: Ogg Vorbis decoded on the host (guest/src/fakevorbisfile.c), against
# Wheezy's vorbisfile.h so OggVorbis_File keeps the layout callers allocate
for p in libogg-dev libvorbis-dev; do
  curl -sfL "$BASE/$(deb_path $p)" -o "$W/$p.deb"
  dpkg-deb -x "$W/$p.deb" "$SYS"
done
cc -Wl,-soname,libvorbisfile.so.3 -o "$OUT/libvorbisfile.so.3" "$REPO/guest/src/fakevorbisfile.c"
# webOS PDK games: the Palm Development Library (guest/src/fakepdl.c)
cc -Wl,-soname,libpdl.so -o "$OUT/libpdl.so" "$REPO/guest/src/fakepdl.c"
# Samsung Smart TV (Orsay) apps: liborsay.so (the TV's GPlayer input singletons), orsayrun (the
# TV's libmain: dlopens game.so, calls Game_Main; guest/src/fakeorsay.c), and the unversioned SDL
# sonames Samsung's libmain.so needs, as libraries that only need rootfs-eabi's and our SDL
# Samsung's libc has vd_vprintf (GLIBC_2.4), which the Unity player libraries take from it: given here under that version
printf 'GLIBC_2.4 { vd_vprintf; vd_printf; };\n' > "$W/orsay.ver"
cc -Wl,-soname,liborsay.so -Wl,--version-script="$W/orsay.ver" -o "$OUT/liborsay.so" "$REPO/guest/src/fakeorsay.c"
readelf -Ws "$OUT/liborsay.so" | grep -q "vd_vprintf@@GLIBC_2.4" || { echo "liborsay: vd_vprintf not versioned"; exit 1; }
readelf -Ws "$OUT/liborsay.so" | grep -q " _ZN14GPlayerOpenAPI10IGPOpenAPI11GetInstanceEv" || { echo "liborsay: GPlayer symbols lost"; exit 1; }
$CC -O2 -std=gnu99 -D_GNU_SOURCE -DORSAY_MAIN -march=armv5te -marm -mfloat-abi=soft -fno-stack-protector \
   --sysroot="$SYS" -B "$SYS/usr/lib/$MA" -L "$SYS/usr/lib/$MA" -L "$SYS/lib/$MA" -L "$OUT" \
   -nostdinc -isystem "$GCCINC" -isystem "$SYS/usr/include/$MA" -isystem "$SYS/usr/include" \
   -Wl,--no-as-needed -o "$OUT/orsayrun" "$REPO/guest/src/fakeorsay.c" -lorsay -l:libdl.so.2
readelf -l "$OUT/orsayrun" | grep -q "ld-linux.so.3" || { echo "orsayrun: wrong interpreter"; exit 1; }
# Samsung Smart TV browser: the TV firmware's WidgetEngine (user-provided) needs libwebenginesef.so, which the firmware update lacks (guest/src/fakewebenginesef.c)
cc -Wl,-soname,libwebenginesef.so -o "$OUT/libwebenginesef.so" "$REPO/guest/src/fakewebenginesef.c"
# and libsefemp.so, preloaded: the EMPs WidgetEngine asks exeDSP for, answered in the browser itself (guest/src/fakesefemp.c)
cc -Wl,-soname,libsefemp.so -o "$OUT/libsefemp.so" "$REPO/guest/src/fakesefemp.c"
# libpng 1.4 (game.so was built against 1.4.1, and libpng refuses another minor version; Wheezy has 1.2)
for p in zlib1g zlib1g-dev; do
  curl -sfL "$BASE/$(deb_path $p)" -o "$W/$p.deb"
  dpkg-deb -x "$W/$p.deb" "$SYS"
done
curl -sfL https://github.com/pnggroup/libpng/archive/refs/tags/v1.4.22.tar.gz -o "$W/png14.tgz"
echo "d79fa7d8e8623f219d2b13a057653ec4186ba8019cd58eea4dd8b16b345a281e  $W/png14.tgz" | sha256sum -c - >/dev/null
tar xzf "$W/png14.tgz" -C "$W"
P14="$W/libpng-1.4.22"
cc -Wl,-soname,libpng14.so.14 -I "$P14" -o "$OUT/libpng14.so.14" \
   $(for f in png pngerror pngget pngmem pngpread pngread pngrio pngrtran pngrutil pngset pngtrans pngwio pngwrite pngwtran pngwutil; do echo "$P14/$f.c"; done) \
   -l:libz.so.1 -lm
mkdir -p "$W/stub"
for so in libSDL-1.2.so.0 libSDL_mixer-1.2.so.0 libSDL_net-1.2.so.0 libSDL_ttf-2.0.so.0; do
  cc -Wl,-soname,$so -o "$W/stub/$so" "$W/empty.c"
done
orsay_so(){ local so=$1; shift; cc -Wl,-soname,$so -Wl,--no-as-needed -o "$OUT/$so" "$W/empty.c" -L "$W/stub" "$@"; }
orsay_so libSDL.so -l:libSDL-1.2.so.0 -lglpass   # Samsung's SDL brought the GLES library: game.so needs it through this one
orsay_so libSDL_image.so -l:libSDL-1.2.so.0 -L "$OUT" -l:libpng14.so.14   # IMG_* are in our SDL; game.so takes png_* from here
orsay_so libSDL_mixer.so -l:libSDL_mixer-1.2.so.0
orsay_so libSDL_net.so -l:libSDL_net-1.2.so.0
orsay_so libSDL_ttf.so -l:libSDL_ttf-2.0.so.0
# libXext (MIT-SHM) and libXxf86vm: what games want of them is in our libX11; the firmware's would
# need the real one's internals
for so in libXext.so.6 libXxf86vm.so.1 libXcursor.so.1; do
  cc -Wl,-soname,$so -Wl,--no-as-needed -o "$OUT/$so" "$W/empty.c" -L "$OUT" -l:libX11.so.6
done
for f in "$OUT"/libglpass.so "$OUT"/libX11.so.6 "$OUT"/libpdl.so "$OUT"/libvorbisfile.so.3 "$OUT"/liborsay.so "$OUT"/orsayrun "$OUT"/libpng14.so.14; do
  bad=$(readelf -W --dyn-syms "$f" | awk '$7=="UND"{print $8}' \
        | grep -E '__gettimeofday64|__nanosleep64|__clock_gettime64|GLIBC_2\.(1[4-9]|[2-9][0-9])' || true)
  [ -z "$bad" ] || { echo "$f has too-new refs: $bad"; exit 1; }
done
readelf -d "$OUT/libGLESv2.so.2" | grep -E "NEEDED|SONAME"
# MeeGo Harmattan (Nokia N9): the same X11 stand-in and EGL/GLES passthrough for the phone's own
# hard-float system (glibc 2.10, so no symbol newer than GLIBC_2.10), built against Wheezy armhf.
# The engine serves them from rootfs-eabi/meego.
HCC="${HCC:-arm-linux-gnueabihf-gcc}"
if command -v "$HCC" >/dev/null; then
  HMA=arm-linux-gnueabihf; HSYS="$W/hsys"; mkdir -p "$HSYS" "$OUT/meego"
  curl -sfL "$BASE/dists/wheezy/main/binary-armhf/Packages.gz" -o "$W/HP.gz"
  hdeb_path(){ zcat "$W/HP.gz" | awk -v p="$1" '$1=="Package:"{w=($2==p)} w&&$1=="Filename:"{print $2;exit}'; }
  for p in libc6 libc6-dev linux-libc-dev; do
    curl -sfL "$BASE/$(hdeb_path $p)" -o "$W/h$p.deb"
    dpkg-deb -x "$W/h$p.deb" "$HSYS"
  done
  HGCCINC="$($HCC -print-file-name=include)"
  hcc(){ $HCC -shared -fPIC -O2 -fno-strict-aliasing -std=gnu99 -D_GNU_SOURCE \
     -march=armv7-a -marm -mfloat-abi=hard -mfpu=vfpv3-d16 -fno-stack-protector -D_FORTIFY_SOURCE=0 \
     --sysroot="$HSYS" -B "$HSYS/usr/lib/$HMA" -L "$HSYS/usr/lib/$HMA" -L "$HSYS/lib/$HMA" -L "$OUT/meego" \
     -nostdinc -I "$REPO/guest/src" -isystem "$HGCCINC" -isystem "$HSYS/usr/include/$HMA" \
     -isystem "$HSYS/usr/include" "$@" "$REPO/.ci/hf/libc_do_syscall.S"; }   # glibc 2.10 has no __libc_do_syscall
  hcc -Wl,-soname,libglpass.so -Wl,-Bsymbolic-functions -o "$OUT/meego/libglpass.so" "$REPO/guest/src/glpass.c"
  for p in libogg-dev libvorbis-dev; do
    curl -sfL "$BASE/$(hdeb_path $p)" -o "$W/h$p.deb"
    dpkg-deb -x "$W/h$p.deb" "$HSYS"
  done
  hcc -Wl,-soname,libvorbisfile.so.3 -o "$OUT/meego/libvorbisfile.so.3" "$REPO/guest/src/fakevorbisfile.c"
  for so in libEGL.so libEGL.so.1 libGLESv1_CM.so libGLESv1_CM.so.1 libGLESv2.so libGLESv2.so.2; do
    hcc -Wl,-soname,$so -Wl,--no-as-needed -o "$OUT/meego/$so" "$W/empty.c" -lglpass
  done
  # FAKEX11_XI2: the touchscreen as an XInput 2 multitouch device, which is all the N9's Qt makes
  # touch events from; libXi.so.6 is then an empty library and these XI* functions are the ones Qt gets
  hcc -DFAKEX11_XI2 -Wl,-soname,libX11.so.6 -o "$OUT/meego/libX11.so.6" "$REPO/guest/src/fakex11.c" -l:librt.so.1 -lpthread -Wl,--exclude-libs,ALL
  for so in libXext.so.6 libXxf86vm.so.1 libXcursor.so.1 libXi.so.6; do
    hcc -Wl,-soname,$so -Wl,--no-as-needed -o "$OUT/meego/$so" "$W/empty.c" -L "$OUT/meego" -l:libX11.so.6
  done
  HF=1 CC="$HCC" bash "$REPO/.ci/build-pandora-shim.sh" "$OUT/meego/libSDL-1.2.so.0"
  # SDL_image: the SDL stand-in has IMG_Load itself (over the phone's libpng12), so an empty
  # library of that name that needs it is enough (Numpty Physics)
  hcc -Wl,-soname,libSDL_image-1.2.so.0 -Wl,--no-as-needed -o "$OUT/meego/libSDL_image-1.2.so.0" "$W/empty.c" \
     -L "$OUT/meego" -l:libSDL-1.2.so.0
  # SDL_ttf 2.0.11 from source over the phone's own libfreetype.so.6 (Wheezy's headers to build)
  for p in libfreetype6 libfreetype6-dev libsdl1.2-dev; do
    curl -sfL "$BASE/$(hdeb_path $p)" -o "$W/h$p.deb"
    dpkg-deb -x "$W/h$p.deb" "$HSYS"
  done
  curl -sfL https://www.libsdl.org/projects/SDL_ttf/release/SDL_ttf-2.0.11.tar.gz | tar xz -C "$W"
  hcc -Wl,-soname,libSDL_ttf-2.0.so.0 -o "$OUT/meego/libSDL_ttf-2.0.so.0" \
     -I "$HSYS/usr/include/SDL" -I "$HSYS/usr/include/freetype2" \
     "$W/SDL_ttf-2.0.11/SDL_ttf.c" \
     -L "$OUT/meego" -l:libSDL-1.2.so.0 -L "$HSYS/usr/lib/$HMA" -l:libfreetype.so.6
  # SDL_net 1.2.8 from source (Doom's prboom links it)
  curl -sfL https://www.libsdl.org/projects/SDL_net/release/SDL_net-1.2.8.tar.gz | tar xz -C "$W"
  hcc -Wl,-soname,libSDL_net-1.2.so.0 -o "$OUT/meego/libSDL_net-1.2.so.0" -I "$HSYS/usr/include/SDL" \
     "$W/SDL_net-1.2.8/SDLnet.c" "$W/SDL_net-1.2.8/SDLnetTCP.c" "$W/SDL_net-1.2.8/SDLnetUDP.c" \
     "$W/SDL_net-1.2.8/SDLnetselect.c" -L "$OUT/meego" -l:libSDL-1.2.so.0
  # SDL_mixer 1.2.12 from source, WAV only (Doom's prboom links it; its music it synthesizes itself)
  curl -sfL https://www.libsdl.org/projects/SDL_mixer/release/SDL_mixer-1.2.12.tar.gz | tar xz -C "$W"
  M="$W/SDL_mixer-1.2.12"
  hcc -Wl,-soname,libSDL_mixer-1.2.so.0 -o "$OUT/meego/libSDL_mixer-1.2.so.0" -DWAV_MUSIC -I "$HSYS/usr/include/SDL" -I "$M" \
     "$M/mixer.c" "$M/music.c" "$M/effects_internal.c" "$M/effect_position.c" "$M/effect_stereoreverse.c" \
     "$M/load_aiff.c" "$M/load_voc.c" "$M/wavestream.c" -L "$OUT/meego" -l:libSDL-1.2.so.0
  # libpulse.so.0: the PulseAudio client API played through /dev/dsp (no daemon here); the
  # headers are Wheezy's libpulse-dev 2.0, whose structs extend 0.9.19's (the phone's) at the end
  curl -sfL "$BASE/$(hdeb_path libpulse-dev)" -o "$W/hlibpulse-dev.deb"
  dpkg-deb -x "$W/hlibpulse-dev.deb" "$W/pulsedev"
  printf 'PULSE_0 { global: pa_*; local: *; };\n' > "$W/pulse.map"
  hcc -Wl,-soname,libpulse.so.0 -Wl,--version-script="$W/pulse.map" -fvisibility=hidden -I "$W/pulsedev/usr/include" \
     -o "$OUT/meego/libpulse.so.0" "$REPO/guest/src/fakepulse.c" -lpthread -l:librt.so.1 -l:libm.so.6 -Wl,--exclude-libs,ALL
  # Miyoo Mini: the same SDL stand-in and SDL_* libraries (before the N9's loader rename below)
  # in a Debian Buster armhf root filesystem: glibc 2.28 and libstdc++ 8, what the Miyoo Mini's
  # toolchain builds for. The engine serves rootfs-armhf/miyoomini/libSDL-1.2.so.0 in place of
  # the stock one (SigmaStar MI_GFX) that ports ship in their lib/.
  MM="$OUT/rootfs-armhf"; mkdir -p "$MM/usr/lib" "$MM/lib" "$MM/miyoomini"
  for so in libSDL-1.2.so.0 libSDL_image-1.2.so.0 libSDL_ttf-2.0.so.0 libSDL_net-1.2.so.0 libvorbisfile.so.3; do
    cp "$OUT/meego/$so" "$MM/usr/lib/"
  done
  cp "$OUT/meego/libSDL-1.2.so.0" "$MM/miyoomini/"
  # SDL_mixer with Ogg Vorbis music too, over the vorbisfile stand-in (decoded by the host)
  hcc -Wl,-soname,libSDL_mixer-1.2.so.0 -o "$MM/usr/lib/libSDL_mixer-1.2.so.0" -DWAV_MUSIC -DOGG_MUSIC -I "$HSYS/usr/include/SDL" -I "$M" \
     "$M/mixer.c" "$M/music.c" "$M/effects_internal.c" "$M/effect_position.c" "$M/effect_stereoreverse.c" \
     "$M/load_aiff.c" "$M/load_voc.c" "$M/wavestream.c" "$M/music_ogg.c" "$M/dynamic_ogg.c" "$M/load_ogg.c" \
     -L "$MM/usr/lib" -l:libSDL-1.2.so.0 -l:libvorbisfile.so.3
  curl -sfL "$BASE/dists/buster/main/binary-armhf/Packages.gz" -o "$W/BP.gz"
  bdeb_path(){ zcat "$W/BP.gz" | awk -v p="$1" '$1=="Package:"{w=($2==p)} w&&$1=="Filename:"{print $2;exit}'; }
  BR="$W/buster"; mkdir -p "$BR"
  for p in libc6 libgcc1 libstdc++6 zlib1g libfreetype6 libpng16-16 libjpeg62-turbo libmad0; do
    curl -sfL "$BASE/$(bdeb_path $p)" -o "$W/b$p.deb"
    dpkg-deb -x "$W/b$p.deb" "$BR"
  done
  # libpng12, which the SDL stand-in's IMG_Load opens: Wheezy's (Buster has only libpng16)
  curl -sfL "$BASE/$(hdeb_path libpng12-0)" -o "$W/hlibpng12.deb"
  dpkg-deb -x "$W/hlibpng12.deb" "$BR"
  cp -L "$BR/lib/ld-linux-armhf.so.3" "$MM/lib/"
  # flat lib and usr/lib (ld.so's default dirs), the links followed
  for d in lib usr/lib; do
    for f in "$BR/$d/arm-linux-gnueabihf"/*.so*; do [ -f "$f" ] && cp -L "$f" "$MM/$d/"; done
  done
  rm -f "$MM/lib/ld-linux.so.3"   # the N9's name: rootfs-armhf is not for so.3 programs
  [ -s "$MM/lib/libc.so.6" ] && [ -s "$MM/usr/lib/libstdc++.so.6" ] || { echo "rootfs-armhf is incomplete"; exit 1; }
  du -sh "$MM"
  # Sailfish OS: glpass and the EGL/GLES names as built for the N9, copied before the N9's loader
  # rename below (Sailfish's loader is ld-linux-armhf.so.3), and our Qt platform plugin
  # (engine: rootfs-eabi/sailfish, the plugin in rootfs-eabi/sailfish/qpa)
  mkdir -p "$OUT/sailfish/qpa"
  cp "$OUT"/meego/libglpass.so "$OUT"/meego/libEGL.so* "$OUT"/meego/libGLESv1_CM.so* "$OUT"/meego/libGLESv2.so* "$OUT/sailfish/"
  bash "$REPO/.ci/build-sailfish-qpa.sh" "$OUT/sailfish/qpa"
  # the device's dconf database (dconf compile of guest/data/sailfish-device.keyfile)
  cp "$REPO/guest/data/sailfish-vendor-variant.gvdb" "$OUT/sailfish/dconf-vendor-variant"
  for f in "$OUT"/meego/libglpass.so "$OUT"/meego/libX11.so.6 "$OUT"/meego/libSDL-1.2.so.0 \
           "$OUT"/meego/libSDL_image-1.2.so.0 "$OUT"/meego/libSDL_ttf-2.0.so.0 "$OUT"/meego/libSDL_net-1.2.so.0 \
           "$OUT"/meego/libSDL_mixer-1.2.so.0 "$OUT"/meego/libpulse.so.0; do
    # Wheezy armhf's libc.so names its dynamic linker ld-linux-armhf.so.3 (the SDL shim's
    # __tls_get_addr comes from it); the N9's is ld-linux.so.3, and ld.so loaded under the other
    # name is a second, uninitialised copy (Warmux jumped to 0). Renamed in place, NUL-padded.
    perl -pi -e 's/ld-linux-armhf\.so\.3/ld-linux.so.3\0\0\0\0\0\0/g' "$f"
    ! readelf -d "$f" | grep -q "ld-linux-armhf" || { echo "$f still needs ld-linux-armhf.so.3"; exit 1; }
    bad=$(readelf -W --dyn-syms "$f" | awk '$7=="UND"{print $8}' \
          | grep -E '__gettimeofday64|__nanosleep64|__clock_gettime64|__libc_do_syscall|GLIBC_PRIVATE|GLIBC_2\.(1[1-9]|[2-9][0-9])' || true)
    [ -z "$bad" ] || { echo "$f has too-new refs: $bad"; exit 1; }
    readelf -A "$f" | grep -q "Tag_ABI_VFP_args: VFP registers" || { echo "$f is not hard-float"; exit 1; }
    # a static libc/librt copy exported from a stand-in wins symbol lookup over the system's
    # (clock_gettime from librt.a, Thumb-2, crashed Qt in Jelly Wars and Gravity Guy)
    exp=$(readelf -W --dyn-syms "$f" | awk '$7!="UND" && $5=="GLOBAL" {print $8}' | grep -xE 'clock_gettime|clock_getres|clock_nanosleep|timer_create|shm_open|memcpy|memset' || true)
    [ -z "$exp" ] || { echo "$f exports libc/librt functions: $exp"; exit 1; }
  done
else
  echo "no $HCC: the MeeGo (hard-float) stand-ins are not built"
fi
ls -la "$OUT" "$OUT/meego" 2>/dev/null
