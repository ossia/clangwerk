<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/img/logo-dark.svg">
    <img src="docs/img/logo-light.svg" alt="Clangwerk" width="560">
  </picture>
</p>

# Clangwerk: ultrafast compiling for Clang

**Building ossia score?** [Start here for a local Linux build](score-dev/README.md).

[![Clang 23.1.8](https://img.shields.io/badge/Clang-23.1.8-262D3A?logo=llvm&logoColor=white)](https://github.com/llvm/llvm-project)
[![C++](https://img.shields.io/badge/C%2B%2B-98%20to%2026-00599C?logo=cplusplus&logoColor=white)](https://clang.llvm.org/cxx_status.html)
[![platform](https://img.shields.io/badge/Linux-x86--64-555?logo=linux&logoColor=white)](docs/platforms.md)

> **For optimized GCC, go to [gccwerk](https://github.com/bonninr/gccwerk).** This repository is the version for Clang.

Clangwerk is an optimized fork of Clang. It adds techniques seen in [FTLC](https://github.com/rysana-os/ftlc) and several improvements of its own, and builds RocksDB, a project of 351 files, **10 times faster** than standard Clang in debug mode and **4 times faster** with `-O3`. After you edit a function the new debug program is ready in **0.14 to 0.34 s**, and the optimised one in **0.13 to 0.48 s**.

It consists of five patches to Clang 23, a server that keeps parsed headers in memory between builds, the [TPDE](https://github.com/tpde2/tpde) code generator and the [mold](https://github.com/rui314/mold) linker. You call it like a compiler, with your flags and all your source files.

Clangwerk keeps the Clang front end, which thousands of contributors have worked on since 2007, and the standard library already on your system. Code that compiles with Clang needs no changes. The patches add about 260 lines.

Clangwerk is self-hosted. It compiles its own source code into a compiler that builds RocksDB correctly. We develop it this way. An edited function gives a new compiler in **0.3 s**.

## Performance

The times run from the command to the linked program.

### Debug builds

We timed RocksDB 10.10.1 with `-O0`.

| | Clang 23 | FTLC 0.4.28\* | Clangwerk |
|---|---:|---:|---:|
| Function edit | 0.67 to 3.85 s | 2.09 s | **0.14 to 0.34 s** |
| Large-file edit | 3.83 s | 2.09 s | **0.39 to 0.58 s** |
| Header edit | 4.2 to 31.8 s | 2.09 s | 0.02 to 4.5 s |
| After `make clean` | 31.8 s | 2.05 s | **0.24 s** |
| Full build | 31.8 s | 2.05 s | 3.07 s |

\* For 350 of the 351 files. FTLC 0.4.28 stops with an error in `backup_engine.cc`.

Smaller projects show the same pattern. The function edit is in the largest file. A dash means that the program did not build.

| | Files | Full build: Clang 23 | FTLC 0.4.28 | Clangwerk | Function edit: Clang 23 | FTLC 0.4.28 | Clangwerk |
|---|---:|---:|---:|---:|---:|---:|---:|
| ninja | 33 | 0.69 s | **0.10 s** | 0.45 s | 0.51 s | 0.10 s | **0.04 s** |
| flatbuffers | 37 | 1.98 s | – | **0.97 s** | 0.99 s | – | **0.06 s** |
| leveldb | 42 | 0.39 s | **0.06 s** | 0.27 s | 0.29 s | 0.06 s | **0.03 s** |
| cppcheck | 87 | 2.93 s | – | **2.80 s** | 1.92 s | – | **0.12 s** |

### Optimised builds

With `-O3`, Clangwerk uses the LLVM optimiser and code generator, as Clang does. We timed RocksDB (351 files), Jolt Physics (244 files) and Bullet (174 files) on one machine.

![Build times with -O3 for RocksDB, Jolt Physics and Bullet with Clangwerk, FTLC 0.5.3 and Clang](docs/img/comparison-O3.png)

The table adds the smallest and the largest edits.

| | Clang 23 | FTLC 0.5.3 | Clangwerk |
|---|---:|---:|---:|
| RocksDB, function edit | 0.65 to 9.68 s | 4.38 s | **0.13 to 0.48 s** |
| RocksDB, header edit | 12.52 to 24.67 s | 4.38 s | **0.22 to 1.63 s** |
| RocksDB, full build | 30.48 s | **4.38 s** | 6.57 s |
| Jolt Physics, function edit | 1.99 s | 4.67 s | **0.13 s** |
| Jolt Physics, header edit | 4.05 to 10.51 s | 4.78 to 5.38 s | **0.18 to 1.15 s** |
| Jolt Physics, full build | 10.49 s | 4.60 s | **3.53 s** |
| Bullet, function edit | 0.72 s | 0.73 s | **0.08 s** |
| Bullet, header edit | 1.12 to 4.16 s | 0.72 to 0.75 s | **0.17 to 0.37 s** |
| Bullet, full build | 4.20 s | **0.70 s** | 1.85 s |

Header edits take longer when more files use what changed. [RESULTS.md](RESULTS.md) lists every measurement.

### The Android runtime

`dex2oat` is the compiler of the Android runtime. It has 613 C and C++ files, and Android builds it with `-O3`. We compiled the version of Android 17 with the options of Android and with `-O0`.

![Build times and memory for dex2oat with Clangwerk and Clang](docs/img/android-runtime.png)

The compilers share the parsed headers, so a full build needs less memory than with Clang. Between builds, the server keeps 1.8 GB for the next edit.

The debug and the optimised builds ran on two machines:

| | Debug builds | Optimised builds |
|---|---|---|
| Processor | AMD Ryzen 9 5950X, 16 cores, 32 threads | 2 Intel Xeon Gold 6152, 42 threads available |
| Memory | 128 GB | 125 GB |
| System | Ubuntu 24.04.5 in a container, Linux 7.0 | The same |
| Libraries | libstdc++ 14.2, glibc 2.39 | The same |
| Compilers | Clang 23.1.8 (official release), FTLC 0.4.28, Clangwerk built with `--pgo` | The same with FTLC 0.5.3 |
| Linker | mold 2.30 | The same |

## Quick start

The [release](https://github.com/bonninr/clangwerk/releases) has packages for Linux on x86-64 and arm64. They contain the compiler, its headers and the linker. The C++ standard library comes from your system, on Ubuntu with the package `g++`.

```sh
name=clangwerk-0.1.1-$(uname -m)-linux
curl -L https://github.com/bonninr/clangwerk/releases/download/v0.1.1/$name.tar.xz | tar -xJ
export PATH=$PWD/$name/bin:$PATH
```

Go to your project and give `cwk` your compiler flags and all the source files. Repeat the same command after each edit.

```sh
cwk -o app -- -std=c++20 -Iinclude src/*.cpp -lpthread && ./app
```

The first call leaves a server running, which makes the next builds fast. `cwk -stop` ends it. It also ends after an hour without work, or after two minutes if the machine runs low on memory.

This x86-64 package needs a processor with AVX2. For an older one, put `x86_64-v2` in place of `$(uname -m)`.

To change the code, build Clangwerk yourself. The build script downloads LLVM and TPDE, applies the patches and installs `cwk` in `~/.local`. These commands are for Ubuntu 24.04, and the [platform guide](docs/platforms.md) covers other systems.

```sh
sudo apt install git cmake ninja-build mold python3 g++
git clone https://github.com/bonninr/clangwerk && cd clangwerk
./build.sh --pgo --prefix ~/.local
```

## Options

Options for `cwk` come before the `--`. Everything after it goes to Clang and the linker.

| Option | |
|---|---|
| `-o` | Output file |
| `-objdir` | Object directory, `cwk.o` by default |
| `-j` | Number of jobs |
| `-backend` | Code generator of builds with `-O0`: `tpde` by default, or `llvm` |
| `-keep-all` | With `-O1` and above, also compile functions that the program cannot reach |
| `-exact` | Recompile all dependent files before linking |
| `-fresh` | Ignore earlier builds |
| `-once` | Exit after one build |
| `-v` | Print timings |
| `-version` | Print the version |

## Compatibility

Clangwerk compiles any C++ version that Clang 23 does, because Clang still reads every line. The patches change when Clang does its work and leave the language rules alone.

| | Clang 23 | Clangwerk | FTLC 0.5.3 |
|---|---|---|---|
| C++ versions | C++98 to C++26 | C++98 to C++26 | C++23, parts of C++26 |
| C | Yes | Yes | Yes |
| Standard library | System | System | Own |
| Prebuilt libraries | Yes | Yes | No |
| Optimised builds | Yes | Yes | Yes |
| Builds shared libraries | Yes | Yes | No |
| Runs on x86-64 Linux | Yes | Yes | Yes |
| Runs on arm64 Linux | Yes | Experimental | Experimental |
| Runs on Windows | Yes | In WSL2 | Experimental |
| Runs on macOS | Yes | No | Experimental |
| Builds Windows programs | Yes | Experimental | Experimental |
| Builds WebAssembly | Yes | No | Yes |
| Popular projects that compile completely\* | 20 of 20 | **20 of 20** | 10 of 20 |

C files can be in the same command as C++ files, with one `-std=` for each language. SQLite builds and passes the same tests as with Clang. DuckDB, with 2,186 files, builds and runs SQL queries.

Older code builds as it is, including code with features that later versions removed, such as `std::auto_ptr`.

\* llama.cpp, protobuf, nlohmann/json, DuckDB, googletest, leveldb, RocksDB, spdlog, flatbuffers, fmt, simdjson, Catch2, Abseil, ninja, jsoncpp, cppcheck, snappy, yaml-cpp, tinyxml2 and pugixml, with 1,741 files in total. [RESULTS.md](RESULTS.md#popular-projects) lists the files compiled in each project.

## How it works

Clang parses the same headers and compiles the same inline functions again for every file. Clangwerk does that work once for the whole program. After an edit, it compiles what the edit affects and reuses the rest. [How Clangwerk works](docs/how-it-works.md) has the details.

### Techniques seen in FTLC

These ideas come from a compiler built for speed, and they work in Clang too:

- The whole program is one job, so files can share results.
- Each header needs parsing only once.
- Library functions compile only when the program uses them.
- Several threads can work on one large file.
- Memory comes from huge pages.
- The code generator writes object files directly, without an assembler.

### Improvements to Clang

Profiling Clang on RocksDB showed where the rest of the time went, which led to these changes:

- Compiler processes fork from a running Clang that has already parsed the headers. This replaces precompiled headers.
- One file compiles each inline or template function for all the others.
- Clang parses function bodies in headers when it first needs them.
- After an edit inside a function, only that function compiles. The old code jumps to the new code.
- A background recompile then replaces the patched object files.
- In an optimised build, each file keeps its code from before the optimiser, so an edit replaces one function in it.
- Several processes optimise one large file. Parts without changes keep their machine code.
- After a header edit, the files that mention the changed names compile first.
- The memory allocator avoids page copies after a fork.
- `cwk` compares files by content, so a new time stamp alone triggers no work.

## Tests

The scripts in `bench/` make random edits to RocksDB and compare the result with a full build. Another set edits code with statics, lambdas, exceptions, threads and virtual functions. Random edits of a generated program and of Bullet run with `-O0` and `-O3`, and each program must print what the one from Clang prints. C programs and SQLite have tests of their own.

## Limits

Clangwerk is for the edit and test cycle. Use Clang for release builds.

- It builds programs and shared libraries. A static library needs a call of `ar` on the object files.
- An edited C file compiles as a whole, on one thread.
- It runs on Linux. For Windows, `--target=x86_64-w64-mingw32` builds the program there or in WSL2.
- An edited file of a Windows program compiles as a whole.
- All files share one set of flags.
- An error in an unused header function goes to `layers.log` and does not stop the build.

## Licence

Clangwerk uses the licence of LLVM, [Apache 2.0 with LLVM exceptions](LICENSE).
