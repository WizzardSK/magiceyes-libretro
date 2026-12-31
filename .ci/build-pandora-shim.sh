#!/bin/bash
# Cross-compile the OpenPandora SDL shim: guest/src/fakesdl.c with -DME_STOCK_SDL against stock
# SDL 1.2 headers (Debian Wheezy armel libsdl1.2-dev) and a Wheezy glibc sysroot, so its symbol
# refs stay <= glibc 2.13 like rootfs-eabi's. Same flags as host/win/stage_rootfs_eabi.sh, which
# builds the Wiz/Caanoo shim with the GPH SDK headers. Output: $1 (default libSDL-1.2.so.0).
set -eu
OUT="${1:-libSDL-1.2.so.0}"
REPO="$(cd "$(dirname "$0")/.." && pwd)"
# HF=1: the hard-float build for MeeGo Harmattan (the Nokia N9: armv7, glibc 2.10)
if [ "${HF:-0}" = 1 ]; then
  CC="${CC:-arm-linux-gnueabihf-gcc}"; MA=arm-linux-gnueabihf; DARCH=armhf
  ARCHF="-march=armv7-a -marm -mfloat-abi=hard -mfpu=vfpv3-d16"; NEWEST='1[1-9]|[2-9][0-9]'
  EXTRA="$REPO/.ci/hf/libc_do_syscall.S"
else
  CC="${CC:-arm-linux-gnueabi-gcc}"; MA=arm-linux-gnueabi; DARCH=armel
  ARCHF="-march=armv5te -marm -mfloat-abi=soft"; NEWEST='1[4-9]|[2-9][0-9]'
fi
BASE="${DEBIAN_MIRROR:-http://archive.debian.org/debian}"
W="$(mktemp -d)"; trap 'rm -rf "$W"' EXIT
command -v "$CC" >/dev/null || { echo "need $CC (apt install gcc-arm-linux-gnueabi)"; exit 1; }
curl -sfL "$BASE/dists/wheezy/main/binary-$DARCH/Packages.gz" -o "$W/P.gz"
deb_path(){ zcat "$W/P.gz" | awk -v p="$1" '$1=="Package:"{w=($2==p)} w&&$1=="Filename:"{print $2;exit}'; }
SYS="$W/sys"; mkdir -p "$SYS"
for p in libc6 libc6-dev linux-libc-dev libsdl1.2-dev; do
  curl -sfL "$BASE/$(deb_path $p)" -o "$W/$p.deb"
  dpkg-deb -x "$W/$p.deb" "$SYS"
done
# stb_image (public domain), pinned: IMG_Load's JPEG decoder
STB=1da9ade1e66195252114f5da497f244704a6c58d
curl -sfL "https://raw.githubusercontent.com/nothings/stb/$STB/stb_image.h" -o "$W/stb_image.h"
echo "dfc2aadda6295f67f677587773f25e5bf8c8ad427ed0db7c518525c91e72e020  $W/stb_image.h" | sha256sum -c - >/dev/null
GCCINC="$($CC -print-file-name=include)"
$CC -shared -fPIC -O2 -fno-strict-aliasing -std=gnu99 -D_GNU_SOURCE -DME_STOCK_SDL \
   $ARCHF -fno-stack-protector -D_FORTIFY_SOURCE=0 \
   --sysroot="$SYS" -B "$SYS/usr/lib/$MA" -L "$SYS/usr/lib/$MA" -L "$SYS/lib/$MA" \
   -nostdinc -I "$SYS/usr/include/SDL" -I "$REPO/.ci/eabi-inc" -I "$REPO/guest/src" -DME_STB_JPEG -I "$W" \
   -isystem "$GCCINC" -isystem "$SYS/usr/include/$MA" -isystem "$SYS/usr/include" \
   -Wl,-soname,libSDL-1.2.so.0 -o "$OUT" \
   "$REPO/guest/src/fakesdl.c" "$REPO/guest/src/inifile.c" ${EXTRA:-} -lpthread -l:librt.so.1 -l:libdl.so.2 -Wl,--exclude-libs,ALL
bad=$(readelf -W --dyn-syms "$OUT" | awk '$7=="UND"{print $8}' \
      | grep -E "__gettimeofday64|__nanosleep64|__dlopen|__libc_do_syscall|GLIBC_PRIVATE|GLIBC_2\.($NEWEST)" || true)
[ -z "$bad" ] || { echo "shim has too-new refs: $bad"; exit 1; }
readelf -d "$OUT" | grep -E "NEEDED|SONAME"
ls -la "$OUT"
