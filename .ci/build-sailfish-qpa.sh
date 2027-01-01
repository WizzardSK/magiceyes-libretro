#!/bin/bash
# The Qt platform plugin for Sailfish OS programs (guest/src/qportux.cpp) into $1: built against
# the public Sailfish SDK target (Qt 5.6.3 with its private QPA headers, glibc 2.41, libstdc++ of
# GCC 13, as Ubuntu 24.04's cross compiler). The engine serves $1 as /usr/lib/portux-qpa.
set -eu
OUT="$(mkdir -p "${1:-.}" && cd "${1:-.}" && pwd)"
REPO="$(cd "$(dirname "$0")/.." && pwd)"
CXX="${SXX:-arm-linux-gnueabihf-g++}"
URL="${SAILFISH_TARGET_URL:-https://releases.sailfishos.org/sdk/targets/Sailfish_OS-5.2.0.23-Sailfish_SDK_Target-armv7hl.tar.7z}"
MOC="$(command -v /usr/lib/qt5/bin/moc || command -v moc)"
W="$(mktemp -d)"; trap 'rm -rf "$W"' EXIT
command -v "$CXX" >/dev/null || { echo "need $CXX"; exit 1; }
T="$W/target"; mkdir -p "$T"
curl -sfL "$URL" -o "$W/t.tar.7z"
7z x -so "$W/t.tar.7z" | tar x -C "$T" --wildcards './usr/include/*' './usr/lib/*' './lib/*' --exclude='./usr/lib/qt5/qml/*' --exclude='./usr/lib/locale/*'
rm -f "$W/t.tar.7z"
# the plugin's metadata from moc (see guest/src/qportux_meta.moc.h)
cp "$REPO/guest/src/qportux.json" "$W/"
"$MOC" -o "$W/meta.moc.cpp" -I "$W" "$REPO/guest/src/qportux_meta.moc.h"
python3 "$REPO/.ci/qpa_meta.py" "$W/meta.moc.cpp" "$W/qportux_meta.h"
Q="$T/usr/include/qt5"; V=5.6.3
GXX=/usr/arm-linux-gnueabihf/include/c++/$($CXX -dumpversion | cut -d. -f1)
$CXX -shared -fPIC -O2 -std=c++11 -march=armv7-a -marm -mfloat-abi=hard -mfpu=vfpv3-d16 \
  --sysroot="$T" -isystem "$GXX" -isystem "$GXX/arm-linux-gnueabihf" \
  -I "$REPO/guest/src" -I "$W" -I "$Q" -I "$Q/QtCore" -I "$Q/QtGui" \
  -I "$Q/QtCore/$V" -I "$Q/QtCore/$V/QtCore" -I "$Q/QtGui/$V" -I "$Q/QtGui/$V/QtGui" \
  -I "$Q/QtPlatformSupport/$V" -I "$Q/QtPlatformSupport/$V/QtPlatformSupport" \
  -DQT_NO_DEBUG -DQT_CORE_LIB -DQT_GUI_LIB \
  -Wl,-soname,libqportux.so -o "$OUT/libqportux.so" "$REPO/guest/src/qportux.cpp" \
  -L "$T/usr/lib" -L "$T/lib" "$T/usr/lib/libQt5PlatformSupport.a" \
  -l:libQt5Gui.so.5 -l:libQt5Core.so.5 -l:libEGL.so.1 -l:libfontconfig.so.1 -l:libfreetype.so.6 \
  -L "/usr/arm-linux-gnueabihf/lib"
readelf -d "$OUT/libqportux.so" | grep -E "NEEDED|SONAME"
# what the phone's libstdc++ (6.0.32) and glibc (2.41) do not have
bad=$(readelf -W --dyn-syms "$OUT/libqportux.so" | awk '$7=="UND"{print $8}' \
      | grep -E 'GLIBCXX_3\.4\.(3[3-9])|CXXABI_1\.3\.(1[6-9])|GLIBC_2\.(4[2-9]|[5-9][0-9])' || true)
[ -z "$bad" ] || { echo "libqportux.so has too-new refs: $bad"; exit 1; }
readelf -A "$OUT/libqportux.so" | grep -q "Tag_ABI_VFP_args: VFP registers" || { echo "libqportux.so is not hard-float"; exit 1; }
ls -la "$OUT"
