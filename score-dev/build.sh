#!/usr/bin/env bash
# Configure a separate, uninstrumented score developer build with ossia's compiler.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd -P)
if [[ $# -lt 1 || $# -gt 2 || ( $# == 2 && $2 != --symbols ) ]]; then
  echo 'Usage: ./build.sh /path/to/score [--symbols]' >&2
  exit 2
fi
src=$(cd "$1" && pwd -P)
[[ -f $src/cmake/ScoreConfiguration.cmake ]] || { echo "Not a score checkout: $src" >&2; exit 1; }
build=$src/build-clangwerk
flags='-O0 -g0'
if [[ ${2:-} == --symbols ]]; then
  flags='-O0 -g3 -gsplit-dwarf -ggnu-pubnames -fdebug-types-section'
fi
version=23.1.8-ossia.8
package=clangwerk-$version-linux-x86_64-v3
prefix=$build/$package
release=https://github.com/ossia/clangwerk/releases/download/v$version
mkdir -p "$build"
tmp=$(mktemp -d "$build/.install.XXXXXXXX")
trap 'rm -rf "$tmp"' EXIT
fetch() (
  cd "$tmp"
  curl -fL --retry 3 "$release/$1.tar.xz" -o "$1.tar.xz"
  echo "$2  $1.tar.xz" | sha256sum -c -
  tar -xJf "$1.tar.xz"
)

if [[ ! -x $prefix/bin/cwk ]]; then
  fetch "$package" ee99ff8916a87a40a895cd41f73f3563f2b92efb7c78cf9348155eed9af043dc
  mv "$tmp/$package" "$prefix"
fi

case ${CWK_LINKER:-auld} in
  auld)
    auld_sha=196ded86b6872ccb35e88ef5b73893cae5d5082ab4b2ec62bed3d0d772f415a4
    if [[ ! -x $prefix/bin/auld ]] || ! echo "$auld_sha  $prefix/bin/auld" | sha256sum --status -c -; then
      fetch auld-49b6d41-linux-x86_64 77c995a3e6bc77a826a3160c8c9956fa80fb0b06ffe774bc103ec083415d8567
      cp -R "$tmp/share" "$prefix/"
      mv "$tmp/bin/auld" "$prefix/bin/auld"
    fi
    # CMake recognizes ld.* when probing the system library search paths.
    linker=$prefix/bin/ld.auld
    ln -sfn auld "$linker"
    "$linker" --version >/dev/null || { echo 'Install LLD and retry with CWK_LINKER=lld.' >&2; exit 1; }
    ;;
  lld)
    linker=$(command -v ld.lld-23 || command -v ld.lld) || { echo 'Install LLD first.' >&2; exit 1; }
    ;;
  *) echo 'CWK_LINKER must be auld or lld.' >&2; exit 2 ;;
esac
echo "Linker: $linker"
ldflags="--ld-path=\"$linker\""

cmake -S "$src" -B "$build" -G Ninja \
  -DCMAKE_C_COMPILER="$prefix/lib/cwk/bin/clang" \
  -DCMAKE_CXX_COMPILER="$prefix/lib/cwk/bin/clang++" \
  -DCMAKE_CXX_COMPILER_LAUNCHER="$here/cwk-cxx" \
  -DCMAKE_BUILD_TYPE=Debug -DCMAKE_LINKER="$linker" \
  -DCMAKE_EXE_LINKER_FLAGS="$ldflags" \
  -DCMAKE_SHARED_LINKER_FLAGS="$ldflags" -DCMAKE_MODULE_LINKER_FLAGS="$ldflags" \
  -DCMAKE_C_FLAGS_DEBUG="$flags" -DCMAKE_CXX_FLAGS_DEBUG="$flags" \
  -DCMAKE_OPTIMIZE_DEPENDENCIES=ON -DCMAKE_LINK_DEPENDS_NO_SHARED=ON \
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DCMAKE_COLOR_DIAGNOSTICS=ON \
  -DCMAKE_UNITY_BUILD=OFF -DSCORE_PCH=ON \
  -DSCORE_DYNAMIC_PLUGINS=ON -DSCORE_TESTING=OFF -DBUILD_TESTING=OFF
cmake --build "$build" --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-4}"
