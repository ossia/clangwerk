#!/bin/bash
# Check exact gcov counts, not just the percentage of lines executed.
# Environment: CWK, CLANG (with the profile runtime), LLVM_COV, LEVELS
set -euo pipefail
cwk=$(realpath "$(command -v "${CWK:-cwk}")")
clang=${CLANG:-clang++}
d=$(mktemp -d)
trap 'rm -rf "$d"' EXIT
cd "$d"
export CWK_CACHE=
cat > main.cpp <<'CC'
int main(int argc, char **) {
  if (argc == 1)
    return 0;
  return 1;
}
CC
for level in ${LEVELS:--O0 -O3}; do
  echo "gcov $level"
  mkdir "test$level"
  cd "test$level"
  cp ../main.cpp .
  "$clang" "$level" -g --coverage -c main.cpp -o ref.o
  "$cwk" -once -objects -objdir obj -o objects -- "$level" -g --coverage \
    -Xclang "-coverage-notes-file=$PWD/cwk.gcno" \
    -Xclang "-coverage-data-file=$PWD/cwk.gcda" main.cpp
  "$clang" --coverage ref.o -o ref
  "$clang" --coverage @objects -o app
  ./ref
  ./app
  for name in ref cwk; do
    "${LLVM_COV:-llvm-cov}" gcov -b -c "$name.gcno" >/dev/null
    sed '/: *0:/d' main.cpp.gcov > "$name.counts"
    rm main.cpp.gcov
  done
  grep -q 'main called 1 ' ref.counts
  diff -u ref.counts cwk.counts
  cd ..
done
