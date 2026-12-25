#!/bin/bash
# Builds the libretro core (Makefile.libretro) with the patched Unicorn it needs, from a clean
# checkout: the buildbot (.gitlab-ci.yml) and the GitHub workflow both run it.
#
#   .ci/libretro-build.sh unix   Linux, native (x86_64 or aarch64)
#   .ci/libretro-build.sh win    Windows x64, cross-compiled with MinGW-w64
#
# Unicorn 2.0.1 with host/engine/fork-patches applied (patches.list, in order), built as a
# static, position-independent library and linked into the core.
set -euo pipefail

platform=${1:-unix}
top=$PWD
NUMPROC=${NUMPROC:-$(nproc)}
[ "$NUMPROC" -ge 1 ] 2>/dev/null || NUMPROC=1
fork=$top/build-unicorn

if [ "$(id -u)" = 0 ] && command -v apt-get >/dev/null; then
  export DEBIAN_FRONTEND=noninteractive
  pkgs="build-essential ca-certificates cmake git ninja-build pkg-config python3"
  [ "$platform" = win ] && pkgs="$pkgs gcc-mingw-w64-x86-64-posix g++-mingw-w64-x86-64-posix"
  apt-get -qy -o Acquire::Retries=5 update
  # shellcheck disable=SC2086
  apt-get -qy -o Acquire::Retries=5 install --no-install-recommends $pkgs
fi

rm -rf "$fork"
git clone -q --depth 1 --branch 2.0.1 https://github.com/unicorn-engine/unicorn.git "$fork"
while read -r script _subject; do
  case "$script" in ""|\#*) continue;; esac
  python3 "$top/host/engine/fork-patches/$script" "$fork"
done < "$top/host/engine/fork-patches/patches.list"

if [ "$platform" = win ]; then
  cmake -S "$fork" -B "$fork/build-win" -G Ninja \
    -DCMAKE_SYSTEM_NAME=Windows \
    -DCMAKE_C_COMPILER=x86_64-w64-mingw32-gcc-posix \
    -DCMAKE_CXX_COMPILER=x86_64-w64-mingw32-g++-posix \
    -DCMAKE_RC_COMPILER=x86_64-w64-mingw32-windres \
    -DCMAKE_BUILD_TYPE=Release -DUNICORN_ARCH=arm -DBUILD_SHARED_LIBS=OFF
  ninja -C "$fork/build-win" -j "$NUMPROC"
  make -f Makefile.libretro platform=win CC=x86_64-w64-mingw32-gcc-posix ME_UNICORN_FORK="$fork"
  x86_64-w64-mingw32-strip --strip-unneeded magiceyes_libretro.dll
  ls -la magiceyes_libretro.dll
else
  # The core is a shared library: Unicorn's objects must be position independent
  cmake -S "$fork" -B "$fork/build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DUNICORN_ARCH=arm -DBUILD_SHARED_LIBS=OFF \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DCMAKE_C_FLAGS=-fPIC -DCMAKE_CXX_FLAGS=-fPIC
  ninja -C "$fork/build" -j "$NUMPROC"
  make -f Makefile.libretro ME_UNICORN_FORK="$fork"
  strip --strip-unneeded magiceyes_libretro.so
  ls -la magiceyes_libretro.so
  readelf -d magiceyes_libretro.so | grep NEEDED
  # only the C library: no SDL, X11 or GL from the core
  if readelf -d magiceyes_libretro.so | grep NEEDED | grep -vE 'lib(c|m|pthread|rt|dl)\.so|ld-linux'; then
    exit 1
  fi
  nm -D --defined-only magiceyes_libretro.so | grep -q ' retro_run$'
fi
