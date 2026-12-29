#!/bin/bash
# Like score_plugin_fx, a defaulted constructor becoming user-defined needs
# a whole file. Don't retry it through a newly loaded speculative layer.
set -euo pipefail
cw=$(realpath "${1:?pass the install prefix}/bin/cwk")
work=$(mktemp -d)
cd "$work"
trap 'timeout 5 "$cw" -stop -objdir obj || :; rm -rf "$work"' EXIT
export CWK_CACHE='' CWK_SHARES=1
echo 'constexpr int n = 13;' > choice.hpp
cat > main.cpp <<'CC'
#include "choice.hpp"
#include <cstdio>
struct Example { Example(); int x = n; };
Example::Example() = default;
int main() { std::printf("%d", Example{}.x); }
CC
cmd=(timeout 15 "$cw" -j 1 -v -objdir obj -o app -- -std=c++20 -O0 -I. main.cpp)
"${cmd[@]}"
test "$(./app)" = 13
sleep 1 # allow the idle server to preload the headers
sed -i 's/Example() = default;/Example() { ++x; }/' main.cpp
"${cmd[@]}" 2>edit.log || { cat edit.log; exit 1; }
cat edit.log
test "$(./app)" = 14
grep -q 'again, the whole file' edit.log
test "$(grep -c '^cwk: round:' edit.log)" = 2
echo 'Constructor edit passed with a single full-file fallback.'
