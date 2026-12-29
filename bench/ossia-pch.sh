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

# Layer zero must restart for a rebuilt PCH, not for a no-op. Exercise both
# direct arguments and CMake's -Xclang forwarding, reusing the same objdir.
echo '#include "nested.hpp"' > prefix.hpp
printf '#include <cstdio>\nint main() { std::puts(VAL); }\n' > main.cpp
for style in direct cmake; do
  args=(-include-pch prefix.pch)
  if [[ $style = cmake ]]; then args=(-Xclang -include-pch -Xclang "$work/prefix.pch"); fi
  build=(timeout 30 ./cwk -objdir obj -o app -- -std=c++20 -O0 "${args[@]}" main.cpp)
  for value in first other third; do
    echo "#define VAL \"$value\"" > nested.hpp
    "$prefix/lib/cwk/bin/clang++" -std=c++20 -O0 -x c++-header prefix.hpp -o new.pch
    if [[ $value = other ]]; then touch -r prefix.pch new.pch; fi
    if [[ $value = third ]]; then cat new.pch > prefix.pch; else mv new.pch prefix.pch; fi
    "${build[@]}"
    test "$(./app)" = "$value"
    before=$(stat -c '%i %y' obj/0.o obj/cwk.sock)
    "${build[@]}"
    test "$(stat -c '%i %y' obj/0.o obj/cwk.sock)" = "$before"
  done
  rm prefix.pch
  if "${build[@]}" 2>missing.log; then echo 'accepted a missing PCH' >&2; exit 1; fi
  grep -q 'prefix.pch' missing.log
done
echo 'Nested PCH replacement, no-op reuse and missing-file checks passed.'
