#!/bin/bash
# Verify real grouping decisions, not just candidate includes. Each test
# keeps separate symbols and its original path in the gcov files.
set -euo pipefail
prefix=$(realpath "${1:?pass the install prefix}")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
export CC=$prefix/lib/cwk/bin/clang CMAKE_C_COMPILER_LAUNCHER=$prefix/bin/cwk-coverage CWK_GCOV_PROFILE=1
cat > CMakeLists.txt <<'CMAKE'
cmake_minimum_required(VERSION 3.20)
project(repack C)
add_compile_options(-g0 --coverage)
foreach(i RANGE 23)
  add_executable(t${i} ${i}.c)
  target_compile_options(t${i} PRIVATE -O2 -O0)
  target_link_options(t${i} PRIVATE --coverage)
endforeach()
add_library(optimized OBJECT 0.c 1.c)
target_compile_options(optimized PRIVATE -O0 -O2)
CMAKE
for n in 0 1; do
  printf '#pragma once\nstatic int x = %d;\n' "$n" >"h$n.h"
done
for i in {0..23}; do
  printf '#include "h%d.h"\nint main(void) {return x != %d;}\n' "$((i%2))" "$((i%2))" >"$i.c"
done
cmake -S . -B out -G Ninja -DCMAKE_BUILD_TYPE=Debug
cd out
"$prefix/bin/cwk-ninja"
if [[ $# == 2 ]]; then
  python3 "$2" --jobs 4 ../report
else
  ninja -f cwk.ninja -j4
fi
for i in {0..23}; do ./t"$i"; done
python3 - <<'PY'
import csv, json
from pathlib import Path
manifests=list(Path('.').rglob('*.cwk/inputs.json'))
assert len(manifests)==2
assert len(list(Path('.').rglob('*.driver-times')))==2
for path in manifests:
    batch=json.loads(path.read_text())
    assert len(batch['objects'])==12 and not batch['shared']
    assert len({int(Path(src).stem)%2 for src in batch['sources']})==1
    assert len((path.parent/'worker-times').read_text().splitlines())==12
    assert any(int(row.split()[1]) for row in (path.parent/'backends').read_text().splitlines())
if Path('../report').exists():
    def rows(table):
        return list(csv.DictReader(Path('../report',table+'.csv').open()))
    objects = rows('compile-profile')
    assert len(objects)==26 and len(rows('edges'))==28
    assert len(rows('critical-path'))==2
    assert max(int(x['jobs']) for x in rows('concurrency')) <= 4
    assert all(float(x['cpu_ms'])>0 for x in objects)
    assert len({x['object'] for x in objects})==26
PY
ninja -f cwk.ninja | grep 'no work to do'
echo 'Last flag, header grouping, counters and worker profiles passed.'
