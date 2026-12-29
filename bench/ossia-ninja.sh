#!/bin/bash
# A header used only by the last output must invalidate a multi-output edge.
set -euo pipefail
prefix=$(realpath "${1:?pass the install prefix}")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
export CC=$prefix/lib/cwk/bin/clang CXX=$prefix/lib/cwk/bin/clang++
export CMAKE_C_COMPILER_LAUNCHER=$prefix/bin/cwk-coverage
export CMAKE_CXX_COMPILER_LAUNCHER=$prefix/bin/cwk-coverage
cat > CMakeLists.txt <<'CMAKE'
cmake_minimum_required(VERSION 3.20)
project(batch C CXX)
add_compile_options(-g0 -O0 --coverage)
add_link_options(--coverage)
foreach(dir IN ITEMS a b)
  add_executable(${dir} ${dir}/main.cpp ${dir}/get.c)
endforeach()
CMAKE
for dir in a b; do
  mkdir "$dir"
  echo 'extern "C" int get(); int main(){return get() != 42;}' >"$dir/main.cpp"
  printf '#include "config.h"\nint get(void){return VALUE;}\n' >"$dir/get.c"
  echo '#define VALUE 42' >"$dir/config.h"
done
cmake -S . -B out -G Ninja -DCMAKE_BUILD_TYPE=Debug
cd out
"$prefix/bin/cwk-ninja"
build() { ninja -f cwk.ninja -j2; }
build
./a && ./b || exit 1
[[ $(find . -name '*.gcno' | wc -l) == 4 ]]
[[ $(find . -name '*.gcda' | wc -l) == 4 ]]
[[ $(find . -name backends | wc -l) == 2 ]]
build | grep 'no work to do'
echo '#define VALUE 0' >../b/config.h
build | tee rebuild.log
grep 'get.c.o' rebuild.log
if grep -q 'main.cpp.o' rebuild.log; then exit 1; fi
[[ $(find . -name '*.gcda' | wc -l) == 2 ]]
./a
if ./b; then exit 1; fi
build | grep 'no work to do'
"$prefix/bin/cwk-ninja" --report
echo 'Ninja batch dependencies and stale counter cleanup passed.'
