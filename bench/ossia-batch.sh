#!/bin/bash
# Linux gcov batch, independent binaries, same basenames and initializer order.
set -euo pipefail
prefix=$(realpath "${1:?pass the install prefix}")
cxx=$(command -v "${CXX:-clang++-23}")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
mkdir a b
cat > common.hpp <<'CC'
#pragma once
inline int pick(int n) { return n ? 42 : 0; }
CC
for dir in a b; do
  cat > "$dir/file.cpp" <<'CC'
#include <cstddef>
#include "../common.hpp"
extern "C" long write(int, const void*, unsigned long);
__attribute__((constructor(202))) void second(){write(1,"b",1);}
__attribute__((constructor(101))) void first(){write(1,"a",1);}
__attribute__((constructor)) void last(){write(1,"c",1);}
__attribute__((destructor(101))) void finish(){write(1,"f",1);}
__attribute__((destructor(202))) void later(){write(1,"e",1);}
__attribute__((destructor)) void early(){write(1,"d",1);}
int main(int argc, char**) {
  if(pick(argc)==42) return 0;
  return 1;
}
CC
done
printf '%s\n' "$PWD/a/test" "$PWD/b/test" >outputs
CWK_DUPLICATES=1 "$prefix/bin/cwk" -once -objects -j 1 -gcov-outputs outputs \
  -objdir "$PWD/work" -o objects -- -O0 -g0 --coverage a/file.cpp b/file.cpp
[[ $(grep -c '^tpde ' work/backends) == 2 ]]
grep -Eq "^tpde [1-9]" work/backends
for dir in a b; do
  read -r obj
  "$cxx" --coverage "$obj" -o "$dir/test"
  [[ $("./$dir/test") == abcdef ]]
  "$cxx" -O0 -g0 --coverage -c "$dir/file.cpp" -o "$dir/ref.o"
  "$cxx" --coverage "$dir/ref.o" -o "$dir/ref"
  [[ $("./$dir/ref") == abcdef ]]
  for name in test ref; do
    test -s "$dir/$name.gcda"
    "${LLVM_COV:-llvm-cov-23}" gcov -bc "$dir/$name.gcno" >/dev/null
    sed '/: *0:/d' file.cpp.gcov common.hpp.gcov > "$dir/$name.counts"
    rm file.cpp.gcov common.hpp.gcov
  done
  grep -q 'main called 1 ' "$dir/test.counts"
  diff -u "$dir/ref.counts" "$dir/test.counts"
done <objects
echo 'TPDE, shared headers, separate counters and ELF initializer order passed.'
