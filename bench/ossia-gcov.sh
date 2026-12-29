#!/bin/bash
# Compare exact function, branch and line counts, not just covered percentages.
set -euo pipefail
launcher=$(realpath "${1:?pass the install prefix}/bin/cwk-coverage")
cxx=$(command -v "${CXX:-clang++-23}")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
cat > main.cpp <<'CC'
#include "prefix.hpp"
int main(int argc, char**) {
  if (expected(argc))
    return 0;
  return 1;
}
CC
flags=(-O0 -g0 --coverage -fprofile-arcs -ftest-coverage)
cat > prefix.hpp <<'CC'
#pragma once
inline bool expected(int n) { return n == 1; }
CC
"$cxx" "${flags[@]}" -c main.cpp -o ref.o
"$launcher" "$cxx" "${flags[@]}" -MD -MT cwk.o -MF cwk.d -c main.cpp -o cwk.o
"$launcher" "$cxx" "${flags[@]}" -Xclang -emit-pch -x c++-header -MD -MT prefix.pch -MF prefix.d -c prefix.hpp -o prefix.pch
"$launcher" "$cxx" "${flags[@]}" -Xclang -include-pch -Xclang "$PWD/prefix.pch" \
  -MD -MT pch.o -MF pch.d -c main.cpp -o pch.o
# Catch a silent fallback to the driver for PCH consumers.
test -s pch.cwk/cwk-main.cc
for dep in cwk.d pch.d; do
  grep -q 'main.cpp' "$dep"
  if grep -q 'cwk-main' "$dep"; then echo "synthetic dependency in $dep" >&2; exit 1; fi
done
for name in ref cwk pch; do
  "$cxx" --coverage "$name.o" -o "$name"
  "./$name"
  "${LLVM_COV:-llvm-cov-23}" gcov -b -c "$name.gcno"
  sed '/: *0:/d' main.cpp.gcov prefix.hpp.gcov > "$name.counts"
  rm main.cpp.gcov prefix.hpp.gcov
done
grep -q 'main called 1 ' ref.counts
diff -u ref.counts cwk.counts
diff -u ref.counts pch.counts
