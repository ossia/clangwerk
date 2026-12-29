#!/bin/bash
# Assemble the Linux archive from a completed install prefix.
set -euo pipefail
prefix=$(realpath "${1:?expected the install prefix}")
work=$(realpath "${2:?expected the build work directory}")
repo=$(cd "$(dirname "$0")/.." && pwd)
name=clangwerk-23.1.8-ossia.8-linux-x86_64-v3
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
pkg=$stage/$name
mkdir -p "$pkg"/{bin,bench,lib/cwk/bin,lib/cwk/lib,licenses}
install -m755 "$prefix/bin/cwk" "$pkg/bin/"
install -m755 "$repo/bench/cwk-coverage" "$repo/bench/cwk-ninja" "$pkg/bin/"
install -m755 "$prefix/lib/cwk/bin/clang" "$pkg/lib/cwk/bin/"
ln -s clang "$pkg/lib/cwk/bin/clang++"
cp -a "$prefix/lib/cwk/lib/clang" "$pkg/lib/cwk/lib/"
# Do not package a symlink to the build host's local compiler-rt runtime.
if [[ -L $pkg/lib/cwk/lib/clang/23/lib ]]; then rm "$pkg/lib/cwk/lib/clang/23/lib"; fi
install -m755 "$repo/bench/ossia-pch.sh" "$repo/bench/ossia-retry.sh" "$repo/bench/ossia-gcov.sh" "$repo/bench/ossia-batch.sh" "$repo/bench/ossia-ninja.sh" "$repo/bench/ossia-backend.sh" "$repo/bench/ossia-profile.sh" "$repo/bench/48-gcov.sh" "$pkg/bench/"
cp "$repo/LICENSE" "$pkg/"
cp "$repo/docs/ossia.md" "$pkg/README.md"
llvm=$work/llvm-project
tpde=$work/tpde
cp "$llvm/LICENSE.TXT" "$pkg/licenses/LLVM-project.txt"
for lib in llvm clang; do cp "$llvm/$lib/LICENSE.TXT" "$pkg/licenses/$lib.txt"; done
cp "$llvm/llvm/lib/Support/BLAKE3/LICENSE" "$pkg/licenses/BLAKE3.txt"
cp -r "$tpde/LICENSES" "$pkg/licenses/TPDE"
cp "$tpde/CREDITS" "$pkg/licenses/TPDE/"
for dep in fadec disarm spdlog; do cp "$tpde/deps/$dep/LICENSE" "$pkg/licenses/$dep.txt"; done
{
  echo "$(git -C "$repo" rev-parse HEAD)  ossia/clangwerk"
  echo "$(git -C "$llvm" rev-parse HEAD)  llvm/llvm-project"
  echo "$(git -C "$tpde" rev-parse HEAD)  tpde2/tpde"
} > "$pkg/REVISIONS"
tar --sort=name --mtime="@$(git -C "$repo" log -1 --format=%ct)" --owner=0 --group=0 --numeric-owner --mode='go-w' -C "$stage" -cf - "$name" | xz -T6 -4 > "$name.tar.xz"
sha256sum "$name.tar.xz" > SHA256SUMS
