#!/bin/bash
# Replace an include with a definition in the source. The idle server has
# preloaded the old definition, so the two cannot coexist in a full compile.
set -euo pipefail
cw=$(realpath "${1:?pass the install prefix}/bin/cwk")
work=$(mktemp -d)
cd "$work"
trap 'timeout 5 "$cw" -stop -objdir obj || :; rm -rf "$work"' EXIT
export CWK_CACHE='' CWK_SHARES=1
printf '#pragma once\nconstexpr int n = 13;\n' > choice.hpp
cat > main.cpp <<'CC'
#include "choice.hpp"
#include <cstdio>
int main() { std::printf("%d", n); }
CC
cmd=(timeout 15 "$cw" -j 1 -v -objdir obj -o app -- -std=c++20 -O0 -I. main.cpp)
"${cmd[@]}"
test "$(./app)" = 13
sleep 1 # allow the idle server to preload the headers
sed -i 's/#include "choice.hpp"/constexpr int n = 14;/' main.cpp
"${cmd[@]}" 2>edit.log || { cat edit.log; exit 1; }
cat edit.log
test "$(./app)" = 14
grep -q 'again, the whole file' edit.log
test "$(grep -c '^cwk: round:' edit.log)" = 2
echo 'Include edit passed with a single full-file fallback.'
