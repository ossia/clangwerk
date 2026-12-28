#!/bin/bash
# build.sh LLVM_BUILD TPDE_BUILD OUT: builds cwk against static Clang, LLVM and TPDE.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); lb=$(realpath "$1") tb=$2 out=$3
src=${LLVM_SRC:-/root/src/llvm} tpde=${TPDE_SRC:-/root/src/tpde} cxx=${CXX:-/root/llvm-rel/bin/clang++} ld=${LINKER:-lld}
"$cxx" $(${LLVM_CONFIG:-"$lb/bin/llvm-config"} --cxxflags) -std=c++20 -O2 -march=${MARCH:-x86-64-v3} -fno-rtti -w \
  -DSPDLOG_COMPILED_LIB -DSPDLOG_NO_EXCEPTIONS -DSPDLOG_USE_STD_FORMAT \
  -DCWK_CLANG="\"${CWK_CLANG:-$lb/bin/clang++}\"" \
  -I"$src/clang/include" -I"$lb/tools/clang/include" -I"$tpde/tpde-llvm/include" -I"$tpde/deps/spdlog/include" -c "$here/cwk.cpp" -o "$out.o"
mapfile -t libs < <(find "$tb" -name '*.a')
"$cxx" -fuse-ld=$ld ${LDEXTRA:-} -o "$out" "$out.o" -Wl,--start-group "$lb"/lib/libclang*.a "${libs[@]}" "$lb"/lib/libLLVM*.a -Wl,--end-group -lpthread -ldl -lm -lrt
