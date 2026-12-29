#!/bin/bash
# Compare exact function, branch and line counts, not just covered percentages.
set -euo pipefail
launcher=$(realpath "${1:?pass the install prefix}/bin/cwk-coverage")
cxx=$(command -v "${CXX:-clang++-23}")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
cat > main.cpp <<'CC'
int main(int argc, char**) {
  if (argc == 1)
    return 0;
  return 1;
}
CC
flags=(-O0 -g --coverage -fprofile-arcs -ftest-coverage)
"$cxx" "${flags[@]}" -c main.cpp -o ref.o
"$launcher" "$cxx" "${flags[@]}" -MD -MT cwk.o -MF cwk.d -c main.cpp -o cwk.o
grep -q 'main.cpp' cwk.d
if grep -q 'cwk-main' cwk.d; then echo 'synthetic dependency in cwk.d' >&2; exit 1; fi
for name in ref cwk; do
  "$cxx" --coverage "$name.o" -o "$name"
  "./$name"
  "${LLVM_COV:-llvm-cov-23}" gcov -b -c "$name.gcno"
  sed '/: *0:/d' main.cpp.gcov > "$name.counts"
done
grep -q 'main called 1 ' ref.counts
diff -u ref.counts cwk.counts
