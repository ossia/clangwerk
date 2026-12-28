# Clangwerk for ossia score

Experimental Linux x86-64-v3 build from bonninr/clangwerk `ab736a5` (before the
optimized-build changes). This branch avoids forcing PCH deserialization when
collecting dependencies and makes the installed compiler relocatable.

## Install the binary

Download the `.tar.xz` archive and `SHA256SUMS` from the same release of
[ossia/clangwerk](https://github.com/ossia/clangwerk/releases). From that directory:

```sh
sha256sum -c SHA256SUMS
tar -xf clangwerk-23.1.8-ossia.1-linux-x86_64-v3.tar.xz
prefix="$PWD/clangwerk-23.1.8-ossia.1-linux-x86_64-v3"
export PATH="$prefix/bin:$PATH"
"$prefix/bench/ossia-pch.sh" "$prefix"
```

Keep `bin` and `lib` together. The package includes `cwk`, patched Clang
23.1.8 and its resource headers. It needs an x86-64-v3 CPU, a host C++
toolchain and system headers (tested on Ubuntu 24.04, glibc 2.39). The binaries
reference symbols up to GLIBC_2.38 and GLIBCXX_3.4.31. Install `mold` for the
default ELF link step, including the smoke test. Neither mold nor LLD is bundled.

Use `"$prefix/lib/cwk/bin/clang++"` to produce matching PCH files. For score,
use `cwk -objects` per group of source files with the same flags, then link
shared plug-ins separately (tested with LLD 23). This is not a CMake compiler
replacement or a score build. Use `-O0`. Header-change invalidation through a
PCH has not been fully verified: regenerate affected PCHs and rebuild with
`-fresh` when in doubt. Stop a server with `cwk -stop -objdir DIR`.

## Build this branch from source

With the [build prerequisites](platforms.md), run from the release checkout:

```sh
MARCH=x86-64-v3 ./build.sh --prefix "$PWD/work/install"
./bench/ossia-pch.sh "$PWD/work/install"
./bench/ossia-package.sh "$PWD/work/install" "$PWD/work"
```

The binary build does not use PGO. See `build.sh` for the pinned LLVM and
TPDE versions, `patches/` for their changes and `licenses/` in the archive
for the bundled components' license texts.
