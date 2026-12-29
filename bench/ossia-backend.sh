#!/bin/bash
# Exercise both x86 lowerings and make sure real fallbacks remain visible.
set -euo pipefail
prefix=$(realpath "${1:?pass the install prefix}")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
export CWK_GCOV_PROFILE=1
cc=$prefix/lib/cwk/bin/clang
cat > probe.c <<'C'
#include <emmintrin.h>
int mask(const unsigned char *bytes) {
  return _mm_movemask_epi8(_mm_loadu_si128((const __m128i *)bytes));
}
int overflow(int x, int y) { return x * y; }
C
cat > main.c <<'C'
int mask(const unsigned char *);
int overflow(int, int);
int main(int argc, char **argv) {
  if (argc > 1) return overflow(2147483647, 2);
  for (unsigned n = 0; n < 65536; n++) {
    unsigned char x[16];
    for (int i = 0; i < 16; i++) x[i] = ((n >> i) & 1) * 128 + (i * 7);
    if (mask(x) != n) return 1;
  }
  return overflow(6, 7) != 42;
}
C
flags=(-O0 -g0 --coverage -ftrapv)
build() {
  "$prefix/bin/cwk-coverage" "$cc" "${flags[@]}" -MD -MT "$1.o" -MF "$1.d" -o "$1.o" -c "$1.c"
}
build probe
grep -q '^tpde ' probe.cwk/backends
"$cc" "${flags[@]}" -c probe.c -o ref.o
for obj in ref probe; do
  "$cc" --coverage main.c "$obj.o" -o "$obj"
  objdump -d "$obj.o" | sed -n 's/.*:\s*\(.*\)\s*ud1.*/\1/p' > "$obj.traps"
  test -s "$obj.traps"
done
diff -u ref.traps probe.traps
# An intentionally unsupported input must still work via the LLVM backend.
# shellcheck disable=SC2016  # Literal x86 immediate, not a shell expansion
echo 'int fallback(void){ int x; __asm__("movl $42,%0" : "=r"(x)); return x; }' > fallback.c
build fallback
grep -q '^llvm ' fallback.cwk/backends
python3 - <<'PY'
import resource, signal, subprocess
from pathlib import Path
resource.setrlimit(resource.RLIMIT_CORE, (0,0))
for obj in ('ref','probe'):
    subprocess.run(['./'+obj], check=True)
    assert subprocess.run(['./'+obj, 'overflow']).returncode == -signal.SIGILL
for obj in ('probe','fallback'):
    metrics = Path(obj+'.cwk/worker-times').read_text().rstrip('\n').split('\t')
    assert len(metrics) == 10 and float(metrics[6]) > 0
    if obj == 'fallback':
        assert float(metrics[7]) > 0 and metrics[9] not in ('', 'no diagnostic'), metrics
        print('Fallback:', metrics[9])
PY
echo '65536 SSE masks, multiplication, trap signal/encoding and diagnostics passed.'
