#!/usr/bin/env bash
# Configure a separate, uninstrumented score developer build with ossia's compiler.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd -P)
src=$(cd "${1:?Usage: ./build.sh /path/to/score}" && pwd -P)
[[ -f $src/cmake/ScoreConfiguration.cmake ]] || { echo "Not a score checkout: $src" >&2; exit 1; }
build=$src/build-clangwerk
version=23.1.8-ossia.8
package=clangwerk-$version-linux-x86_64-v3
sha=ee99ff8916a87a40a895cd41f73f3563f2b92efb7c78cf9348155eed9af043dc
prefix=$build/$package
if [[ ! -x $prefix/bin/cwk ]]; then
  mkdir -p "$build"
  tmp=$(mktemp -d "$build/.install.XXXXXXXX")
  trap 'rm -rf "$tmp"' EXIT
  curl -fL --retry 3 "https://github.com/ossia/clangwerk/releases/download/v$version/$package.tar.xz" -o "$tmp/compiler.tar.xz"
  (cd "$tmp" && echo "$sha  compiler.tar.xz" | sha256sum -c - && tar -xJf compiler.tar.xz)
  mv "$tmp/$package" "$prefix"
fi

cmake -S "$src" -B "$build" -G Ninja \
  -DCMAKE_C_COMPILER="$prefix/lib/cwk/bin/clang" \
  -DCMAKE_CXX_COMPILER="$prefix/lib/cwk/bin/clang++" \
  -DCMAKE_CXX_COMPILER_LAUNCHER="$here/cwk-cxx" \
  -DCMAKE_BUILD_TYPE=Debug -DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=lld \
  -DCMAKE_SHARED_LINKER_FLAGS=-fuse-ld=lld -DCMAKE_MODULE_LINKER_FLAGS=-fuse-ld=lld \
  -DCMAKE_C_FLAGS_DEBUG='-O0 -g0' -DCMAKE_CXX_FLAGS_DEBUG='-O0 -g0' \
  -DCMAKE_OPTIMIZE_DEPENDENCIES=ON -DCMAKE_UNITY_BUILD=ON \
  -DSCORE_DYNAMIC_PLUGINS=ON -DSCORE_TESTING=OFF -DBUILD_TESTING=OFF
cmake --build "$build" --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-4}"
