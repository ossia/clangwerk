# Clangwerk for ossia score

The Linux x86-64-v3 package `v23.1.8-ossia.8` includes upstream Clangwerk
`ae3e6e5`, the persistent PCH and single-file retry fixes, and a gcov fix
that preserves upstream's deferred instrumentation for optimized builds.
Use the bundled Clang and headers with this version, not those from `.5`.

## Install the binary

Download the `.tar.xz` archive and `SHA256SUMS` from the same release of
[ossia/clangwerk](https://github.com/ossia/clangwerk/releases). From that directory:

```sh
sha256sum -c SHA256SUMS
tar -xf clangwerk-23.1.8-ossia.8-linux-x86_64-v3.tar.xz
prefix="$PWD/clangwerk-23.1.8-ossia.8-linux-x86_64-v3"
export PATH="$prefix/bin:$PATH"
"$prefix/bench/ossia-pch.sh" "$prefix"
"$prefix/bench/ossia-retry.sh" "$prefix"
```

Keep `bin` and `lib` together. The package includes `cwk`, patched Clang
23.1.8 and its resource headers. It needs an x86-64-v3 CPU, a host C++
toolchain and system headers (tested on Ubuntu 24.04, glibc 2.39). The binaries
reference symbols up to GLIBC_2.38 and GLIBCXX_3.4.31. Install `mold` for the
default ELF link step, including the smoke test. Neither mold nor LLD is bundled.

Use `"$prefix/lib/cwk/bin/clang++"` to produce matching PCH files. For score,
use `cwk -objects` per group of source files with the same flags, then link
shared plug-ins separately (tested with LLD 23). This is not a CMake compiler
replacement or a score build. For the coverage launcher, use `-O0`.

## CMake/Ninja gcov builds on Linux

Set `CC` and `CXX` to the bundled `lib/cwk/bin/clang` and `clang++`, then set
`CMAKE_C_COMPILER_LAUNCHER` and `CMAKE_CXX_COMPILER_LAUNCHER` to the absolute
path of `bin/cwk-coverage` before configuring a fresh Ninja build. The launcher
handles `-O0 --coverage` objects, including explicit PCH consumers. PCH
creation, optimized and other rules use the driver. Use `-g0` for TPDE;
this build supports priority-zero gcov registration and nondefault ELF
constructor/destructor priorities. Unsupported modules fall back to LLVM.

By default each compile edge is independent. For the score CI build, after
**each** configure, run in the fresh single-config Ninja build directory:

```sh
"$prefix/bin/cwk-ninja"
ninja -f cwk.ninja -j8
"$prefix/bin/cwk-ninja" --report
```

This experimental generator recognizes the standard CMake 4.4/4.5 Linux
compile commands. It leaves build.ninja unchanged. It combines up to twelve
inputs with identical language, flags, include paths, definitions, implicit
inputs and pool. It preserves order dependencies, leaves unity and heavy
objects separate, and uses one worker per edge. A change rebuilds that
batch. Shared symbol emission is restricted to eligible shared libraries;
static archive members and separate executables retain independent symbols.
The compiler can preload headers common to the batch. Layer numbers show
where workers ran, not the amount of work saved. Run the generator again
when CMake inputs change. Not intended for arbitrary generated Ninja rules.

Version .8 honors the last optimization option and regroups batches lacking a
common include by direct include hints. Hints never bypass the compiler's own
header eligibility checks. X86-64 can now emit `llvm.x86.sse2.pmovmskb.128`
and `llvm.ubsantrap` (including the sanitizer code). Run `bench/ossia-backend.sh PREFIX`
and `bench/ossia-profile.sh PREFIX` to exercise those changes.

### Optional profile-guided batches (experimental, after .8)

Set `CWK_BATCH_PROFILE=/absolute/path/to/compile-profile.csv` when running
`cwk-ninja` to split expensive independent batches. `CWK_BATCH_TARGET_MS`
(default 30000) is a soft target for the sum of the previous per-object CPU
milliseconds, not a wall-time limit. Splits preserve header groups, retain
at least two inputs and never change shared-symbol batches. Groups with any
unmatched object paths stay unchanged. Use a profile from a similar machine
and configuration, and a clean build tree when changing the profile so no
obsolete `.gcno` files or profiling sidecars remain. Extra layer preparation
can cost more than the time saved; measure before enabling in CI.

### Measuring a clean Ninja coverage build

Use `CWK_GCOV_PROFILE=1 ninja -f cwk.ninja -j8` with the launcher. This is
independent of `CWK_PROFILE` (stack sampling). Per `<first-object>.cwk/`:

- `inputs.json` and `backends` identify source, object and backend in manifest order.
- `worker-times` is TSV in the same order: user, system, elapsed, frontend,
  template instantiation, IR callbacks, TPDE attempt, LLVM fallback, TPDE
  object write (seconds), then first rejection diagnostic if available.
  Durations other than elapsed are process CPU time for the final attempt.
  Frontend includes parsing, IR generation, instrumentation and template work;
  callback spans can overlap. LLVM fallback includes LLVM's object writer.
- `N.headers` and `header-times` measure exclusive include wall times in workers
  and shared layers respectively. `layer-times` records preparation wall time.
- `*.driver-times` next to driver-built objects (including PCH) records CPU and
  wall time for rules which bypass Clangwerk. Preserve `.ninja_log` too.

Run score's `ci/coverage.profile.py --report-only OUTPUT_DIR` in the build
folder to summarize. Use a fresh tree: Ninja appends records across builds.

Native interface: `cwk -once -objects -j 2 -objdir DIR -o LIST
-gcov-outputs STEMS -- -O0 -g0 --coverage a.cpp b.cpp`. Supply one distinct
absolute output stem per source, in order, one per line, with parent
directories already created. Each worker gets its own `.gcno` and `.gcda`
path; the object list and `DIR/N.inputs` (zero-based dependencies, one per
line) are for the launcher. Use `CWK_DUPLICATES=1` across link boundaries.
Use a fresh private object directory per batch; do not pass `-M` options
or global coverage paths. The launcher removes old counters before building.
Check with `bench/ossia-batch.sh PREFIX` and `bench/ossia-ninja.sh PREFIX`.

Requires Python 3, LLVM 23's compiler-rt profile runtime (make its `lib` tree
available under the bundled `clang -print-resource-dir`), and `llvm-cov-23`.
Run `CXX="$prefix/lib/cwk/bin/clang++" "$prefix/bench/ossia-gcov.sh" "$prefix"`
to compare execution counts with the plain driver. For a direct comparison
at `-O0` and `-O3` independent of the launcher, use:

```sh
CWK="$prefix/bin/cwk" CLANG="$prefix/lib/cwk/bin/clang++" LLVM_COV=llvm-cov-23 \
  "$prefix/bench/48-gcov.sh"
```

## Rebuilding PCHs

After editing an input to a precompiled header, your build system must still
regenerate the PCH **before** running its consumers. Prefer writing a temporary
file and renaming it into place. Don't overwrite a PCH during compilation.
With explicit `-include-pch` (also CMake's `-Xclang -include-pch -Xclang PATH`),
the next call automatically restarts the affected server and invalidates
its object state. Keep the same object directory. An unchanged PCH reuses
the server. This does not track implicit PCHs or regenerate PCHs itself.
Stop a server with `cwk -stop -objdir DIR`.

For a single-source batch that needs whole-file recompilation after a rejected
function patch, cwk now prefers a previously successful layer to speculative
headers parsed while idle. This avoids an extra compile on score's FX plug-in.

## Optimized binary

The ossia.8 archive uses the ossia.4 score-trained profile with ThinLTO for
Clang/LLVM, TPDE and cwk (host Clang and LLD 23.1.6). The profile was collected
before the upstream optimized-build changes and the three ossia fixes. No instrumentation or profile file is needed at runtime.
Profile SHA-256: `1bab3e899f241755db00ed1ae2801de47428d3ccfb0b513cb6f64ef04f28f4de`.

## Build this branch from source (without the score profile)

With the [build prerequisites](platforms.md), run from the source checkout:

```sh
MARCH=x86-64-v3 ./build.sh --prefix "$PWD/work/install"
./bench/ossia-pch.sh "$PWD/work/install"
./bench/ossia-package.sh "$PWD/work/install" "$PWD/work"
```

These commands build the checked-out version without PGO, not the release binary. See `build.sh` for the pinned LLVM and
TPDE versions, `patches/` for their changes and `licenses/` in the archive
for the bundled components' license texts.
