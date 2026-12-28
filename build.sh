#!/bin/bash
# Builds cwk from upstream LLVM and TPDE sources
#
# Usage: ./build.sh [--pgo] [--prefix DIR] [--work DIR] [-j N]
#
# --pgo     1.4 times faster profile-guided build
# --prefix  Install folder (~/.local)
# --work    Build folder (./work)
set -euo pipefail
llvm_tag=llvmorg-23.1.8
tpde_rev=0f48fc63dad71364ad91c10c6de69cd56e7fc6da
here=$(cd "$(dirname "$0")" && pwd); prefix=$HOME/.local work=$here/work jobs=$(nproc) pgo=
while [ $# -gt 0 ]; do
  case $1 in
    --pgo) pgo=1; shift ;;
    --prefix) prefix=$2; shift 2 ;;
    --work) work=$2; shift 2 ;;
    -j) jobs=$2; shift 2 ;;
    *) sed -n 2,8p "$0"; exit 2 ;;
  esac
done
say() { printf '\n== %s\n' "$*"; }
[ "$(uname -s) $(uname -m)" = "Linux x86_64" ] || { echo "cwk runs on x86-64 Linux. See docs/platforms.md for other systems."; exit 1; }
for t in git cmake ninja mold python3; do command -v $t > /dev/null || { echo "missing: $t (docs/platforms.md lists the packages)"; exit 1; }; done
CC=${CC:-cc} CXX=${CXX:-c++}
echo '#include <format>' | $CXX -std=c++20 -x c++ -fsyntax-only - 2> /dev/null || { echo "$CXX has no <format>: GCC 13 or newer is needed (set CC and CXX)"; exit 1; }
arch=${MARCH:-$(grep -qw avx2 /proc/cpuinfo && echo x86-64-v3 || echo x86-64)}
mkdir -p "$work" "$prefix/bin"; work=$(cd "$work" && pwd) prefix=$(cd "$prefix" && pwd); llvm=$work/llvm-project tpde=$work/tpde

say "Sources"
if [ ! -d "$llvm/.git" ]; then
  git clone -q --depth 1 --branch $llvm_tag --filter=blob:none --sparse https://github.com/llvm/llvm-project "$llvm"
  git -C "$llvm" sparse-checkout set llvm clang lld cmake third-party libc compiler-rt runtimes libunwind
fi
if [ ! -d "$tpde/.git" ]; then
  git clone -q https://github.com/tpde2/tpde "$tpde"
  git -C "$tpde" checkout -q $tpde_rev
  git -C "$tpde" submodule update -q --init --depth 1 deps/spdlog deps/fadec deps/disarm deps/args
fi
sum=$(cat "$here"/patches/*.patch | sha256sum | cut -d' ' -f1)
if [ "$(cat "$work/patched" 2> /dev/null)" != "$sum" ]; then
  git -C "$llvm" checkout -q -- .
  for p in "$here"/patches/*.patch; do git -C "$llvm" apply "$p"; echo "applied ${p##*/}"; done
  echo "$sum" > "$work/patched"
fi

tpde_sum=$(cat "$here"/patches/tpde/*.patch | sha256sum | cut -d' ' -f1)
if [ "$(cat "$work/patched-tpde" 2> /dev/null)" != "$tpde_sum" ]; then
  git -C "$tpde" checkout -q -- .
  for p in "$here"/patches/tpde/*.patch; do git -C "$tpde" apply "$p"; echo "applied ${p##*/}"; done
  echo "$tpde_sum" > "$work/patched-tpde"
fi

configure() { # build directory, options
  local b=$work/$1; shift
  cmake -S "$llvm/llvm" -B "$b" -G Ninja -DCMAKE_BUILD_TYPE=Release -DLLVM_TARGETS_TO_BUILD="X86;AArch64" -DLLVM_ENABLE_ASSERTIONS=OFF \
    -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF -DLLVM_INCLUDE_DOCS=OFF -DCLANG_INCLUDE_DOCS=OFF \
    -DCLANG_INCLUDE_TESTS=OFF -DCLANG_ENABLE_STATIC_ANALYZER=OFF -DLLVM_ENABLE_LIBXML2=OFF -DLLVM_ENABLE_ZLIB=OFF -DLLVM_ENABLE_ZSTD=OFF \
    -DLLVM_ENABLE_LIBEDIT=OFF -DLLVM_ENABLE_Z3_SOLVER=OFF -DLLVM_PARALLEL_LINK_JOBS=4 "$@" > "$b.log" 2>&1 || { tail -20 "$b.log"; exit 1; }
}
build() { # build directory, targets
  local b=$work/$1; shift
  ninja -C "$b" -j "$jobs" "$@" >> "$b.log" 2>&1 || { grep -A5 -m3 -E 'error|FAILED' "$b.log" || tail -20 "$b.log"; exit 1; }
}
flags=(-DCMAKE_C_FLAGS=-march=$arch -DCMAKE_CXX_FLAGS=-march=$arch)
host=(-DCMAKE_C_COMPILER="$CC" -DCMAKE_CXX_COMPILER="$CXX" -DLLVM_USE_LINKER=mold)
parts=(clang clang-resource-headers llvm-config LLVMIRReader LLVMOrcJIT LLVMJITLink LLVMPasses LLVMMIRParser LLVMIRPrinter)
link=mold extra= b=

if [ -z "$pgo" ]; then
  say "Clang"
  configure clang -DLLVM_ENABLE_PROJECTS=clang "${host[@]}" "${flags[@]}"
  build clang "${parts[@]}"
  final=$work/clang
else
  say "Clang 1 of 3: the one that builds the others"
  configure first -DLLVM_ENABLE_PROJECTS="clang;lld" -DLLVM_ENABLE_RUNTIMES=compiler-rt -DCOMPILER_RT_BUILD_SANITIZERS=OFF -DCOMPILER_RT_BUILD_XRAY=OFF \
    -DCOMPILER_RT_BUILD_LIBFUZZER=OFF -DCOMPILER_RT_BUILD_MEMPROF=OFF -DCOMPILER_RT_BUILD_ORC=OFF -DCOMPILER_RT_BUILD_CTX_PROFILE=OFF "${host[@]}"
  build first clang lld llvm-ar llvm-ranlib llvm-profdata runtimes
  b=$work/first/bin; own=(-DCMAKE_C_COMPILER="$b/clang" -DCMAKE_CXX_COMPILER="$b/clang++" -DLLVM_USE_LINKER=lld)
  if [ "$(cat "$work/profiled" 2> /dev/null)" != "$sum" ]; then
    say "Clang 2 of 3: records a profile"
    configure recording -DLLVM_ENABLE_PROJECTS=clang "${own[@]}" "${flags[@]}" -DLLVM_BUILD_INSTRUMENTED=IR -DLLVM_BUILD_RUNTIME=OFF
    build recording clang
    "$here/bench/train.sh" "$work/recording/bin/clang++" "$b/llvm-profdata" "$work/training" "$jobs"
    rm -rf "$work/clang" # objects of two profiles do not link
    echo "$sum" > "$work/profiled"
  fi
  say "Clang 3 of 3: with the profile and ThinLTO"
  configure clang -DLLVM_ENABLE_PROJECTS=clang "${own[@]}" "${flags[@]}" -DLLVM_PROFDATA_FILE="$work/training/all.profdata" -DLLVM_ENABLE_LTO=Thin \
    -DLLVM_PARALLEL_LINK_JOBS=2 -DCMAKE_AR="$b/llvm-ar" -DCMAKE_RANLIB="$b/llvm-ranlib"
  build clang "${parts[@]}"
  final=$work/clang CC=$b/clang CXX=$b/clang++ link=lld extra=-flto=thin
fi

say "TPDE"
cmake -S "$tpde" -B "$work/tpde-build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER="$CC" -DCMAKE_CXX_COMPILER="$CXX" "${flags[@]}" \
  -DCMAKE_EXE_LINKER_FLAGS="-fuse-ld=$link" -DLLVM_DIR="$final/lib/cmake/llvm" -DTPDE_CLANG="$final/bin/clang" -DTPDE_ENABLE_ASSERTIONS=OFF \
  -DTPDE_ENABLE_LLVM_PLUGIN=OFF -DTPDE_INCLUDE_TESTS=OFF -DTPDE_LINK_LLVM_STATIC=ON > "$work/tpde-build.log" 2>&1 || { tail -20 "$work/tpde-build.log"; exit 1; }
build tpde-build spdlog tpde tpde_llvm

say "cwk"
own=$prefix/lib/cwk
mkdir -p "$own/bin" "$own/lib"
cp -L "$final/bin/clang" "$own/bin/clang.new" && mv "$own/bin/clang.new" "$own/bin/clang" && ln -sf clang "$own/bin/clang++"
rm -rf "$own/lib/clang" && cp -r "$final/lib/clang" "$own/lib/"
LLVM_SRC=$llvm TPDE_SRC=$tpde CXX=${b:-$final/bin}/clang++ LINKER=$link LDEXTRA=$extra MARCH=$arch CWK_CLANG=../lib/cwk/bin/clang++ \
  bash "$here/src/build.sh" "$final" "$work/tpde-build" "$work/cwk"
install -m 755 "$work/cwk" "$prefix/bin/cwk"
say "Test"
cd "$(mktemp -d)"
printf '#include <iostream>\nint hello();\nint main() { return hello(); }\n' > a.cc
printf '#include <iostream>\nint hello() { std::cout << "cwk works\\n"; return 0; }\n' > b.cc
"$prefix/bin/cwk" -once -o hello -- a.cc b.cc && ./hello && echo "installed: $prefix/bin/cwk"
