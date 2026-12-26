#!/bin/bash
# Builds the libretro core (Makefile.libretro) with the patched Unicorn it needs, from a clean
# checkout: the buildbot (.gitlab-ci.yml) and the GitHub workflow both run it.
#
#   .ci/libretro-build.sh unix   Linux, native (x86_64 or aarch64)
#   .ci/libretro-build.sh win    Windows x64, cross-compiled with MinGW-w64
#   .ci/libretro-build.sh osx [ARCH]   macOS (arm64 or x86_64, default: the host's)
#   .ci/libretro-build.sh android [ABI]   Android (arm64-v8a, the default, or x86_64), with
#                                the NDK in ANDROID_NDK_HOME (or NDK_ROOT)
#
# Unicorn 2.0.1 with host/engine/fork-patches applied (patches.list, in order), built as a
# static, position-independent library and linked into the core.
set -euo pipefail

platform=${1:-unix}
abi=${2:-arm64-v8a}
top=$PWD
NUMPROC=${NUMPROC:-$(nproc 2>/dev/null || sysctl -n hw.ncpu)}
[ "$NUMPROC" -ge 1 ] 2>/dev/null || NUMPROC=1
fork=$top/build-unicorn

# the buildbot's Android image has its tools (NDK, CMake, Ninja, Python)
if [ "$platform" != android ] && [ "$(id -u)" = 0 ] && command -v apt-get >/dev/null; then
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

if [ "$platform" = android ]; then
  ndk=${ANDROID_NDK_HOME:-${NDK_ROOT:-${ANDROID_NDK_LATEST_HOME:-}}}
  [ -d "$ndk" ] || { echo "no NDK: set ANDROID_NDK_HOME" >&2; exit 1; }
  api=24
  case "$abi" in
    arm64-v8a) triple=aarch64-linux-android ;;
    x86_64) triple=x86_64-linux-android ;;
    *) echo "unsupported ABI $abi" >&2; exit 1 ;;
  esac
  bin=$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin
  cmake -S "$fork" -B "$fork/build-android" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$ndk/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI="$abi" -DANDROID_PLATFORM=android-$api \
    -DCMAKE_BUILD_TYPE=Release -DUNICORN_ARCH="arm;mips" -DBUILD_SHARED_LIBS=OFF \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DUNICORN_BUILD_TESTS=OFF   # its unit tests do not build for arm64 Android
  ninja -C "$fork/build-android" -j "$NUMPROC"
  make -f Makefile.libretro platform=android CC="$bin/$triple$api-clang" ME_UNICORN_FORK="$fork"
  "$bin/llvm-strip" --strip-unneeded magiceyes_libretro_android.so
  ls -la magiceyes_libretro_android.so
  "$bin/llvm-readelf" -d magiceyes_libretro_android.so | grep NEEDED
  "$bin/llvm-nm" -D --defined-only magiceyes_libretro_android.so | grep -q ' retro_run$'
elif [ "$platform" = osx ]; then
  arch=${2:-$(uname -m)}
  gen=Ninja; command -v ninja >/dev/null || gen="Unix Makefiles"
  cmake -S "$fork" -B "$fork/build" -G "$gen" \
    -DCMAKE_BUILD_TYPE=Release -DUNICORN_ARCH="arm;mips" -DBUILD_SHARED_LIBS=OFF \
    -DCMAKE_OSX_ARCHITECTURES="$arch" -DCMAKE_OSX_DEPLOYMENT_TARGET=10.15 \
    -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DUNICORN_BUILD_TESTS=OFF
  cmake --build "$fork/build" -j "$NUMPROC"
  MACOSX_DEPLOYMENT_TARGET=10.15 make -f Makefile.libretro platform=osx ARCHFLAGS="-arch $arch" ME_UNICORN_FORK="$fork"
  strip -x magiceyes_libretro.dylib
  ls -la magiceyes_libretro.dylib
  lipo -info magiceyes_libretro.dylib
  otool -L magiceyes_libretro.dylib
  # grep -q would quit at the first match and nm die of the broken pipe (LLVM ERROR under pipefail)
  nm -gU magiceyes_libretro.dylib | grep ' _retro_run$' >/dev/null
elif [ "$platform" = win ]; then
  cmake -S "$fork" -B "$fork/build-win" -G Ninja \
    -DCMAKE_SYSTEM_NAME=Windows \
    -DCMAKE_C_COMPILER=x86_64-w64-mingw32-gcc-posix \
    -DCMAKE_CXX_COMPILER=x86_64-w64-mingw32-g++-posix \
    -DCMAKE_RC_COMPILER=x86_64-w64-mingw32-windres \
    -DCMAKE_BUILD_TYPE=Release -DUNICORN_ARCH="arm;mips" -DBUILD_SHARED_LIBS=OFF
  ninja -C "$fork/build-win" -j "$NUMPROC"
  make -f Makefile.libretro platform=win CC=x86_64-w64-mingw32-gcc-posix ME_UNICORN_FORK="$fork"
  x86_64-w64-mingw32-strip --strip-unneeded magiceyes_libretro.dll
  ls -la magiceyes_libretro.dll
else
  # The core is a shared library: Unicorn's objects must be position independent
  cmake -S "$fork" -B "$fork/build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DUNICORN_ARCH="arm;mips" -DBUILD_SHARED_LIBS=OFF \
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
