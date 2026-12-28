#!/bin/bash
# Exercise a relocated install, including a persistent build against its own Clang PCH.
set -euo pipefail
prefix=$(realpath "${1:?pass the directory containing bin/cwk}")
work=$(mktemp -d)
cd "$work"
export CWK_CACHE=''
ln -s "$prefix/bin/cwk" cwk
trap './cwk -stop -objdir obj || :; rm -rf "$work"' EXIT
printf '#include <iostream>\n#include <vector>\n' > common.hpp
"$prefix/lib/cwk/bin/clang++" -std=c++20 -O0 -x c++-header common.hpp -o common.pch
for value in 42 43; do
  echo "int main() { std::cout << std::vector<int>{$value}.front(); }" > main.cpp
  timeout 30 ./cwk -v -objdir obj -o app -- -std=c++20 -O0 -include-pch "$work/common.pch" main.cpp
  test "$(./app)" = "$value"
done
echo 'PCH build and incremental edit passed.'
