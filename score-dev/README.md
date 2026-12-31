# Build ossia score with Clangwerk

Use the prebuilt compiler and auld linker on **Linux x86-64-v3** (Ubuntu 24.04 or similar).
Each `.cpp` compiles separately, with precompiled headers and dynamic plug-ins.
Unity and tests are off. The default favors fast rebuilds over debug symbols.

<details>
<summary>First time building score? Install the Ubuntu dependencies.</summary>

```sh
sudo apt update
sudo apt install git curl xz-utils python3 build-essential pkg-config cmake ninja-build libzstd1 zlib1g \
  qt6-base-dev qt6-base-private-dev qt6-declarative-dev qt6-declarative-private-dev \
  qt6-scxml-dev qt6-svg-dev qt6-connectivity-dev qt6-websockets-dev qt6-serialport-dev \
  qt6-shadertools-dev libqt6opengl6-dev libasound2-dev libfftw3-dev libdbus-1-dev \
  libsuil-dev liblilv-dev lv2-dev libx11-dev libxext-dev libxcomposite-dev libxrandr-dev \
  libbluetooth-dev libsdl2-dev libglu1-mesa-dev libgles2-mesa-dev libvulkan-dev \
  libavahi-compat-libdnssd-dev libsamplerate0-dev portaudio19-dev libpipewire-0.3-dev \
  libavcodec-dev libavdevice-dev libavutil-dev libavfilter-dev libavformat-dev libswresample-dev
```

For other distributions, see [score's build guide](https://ossia.io/score-docs/development/build/hacking.html).
Use CMake 3.25+ and glibc 2.38+ for the bundled linker.

</details>

## Build and run

From this directory, next to `build.sh` and `cwk-cxx`:

```sh
git clone --recursive -j8 https://github.com/ossia/score.git ~/score
./build.sh ~/score
~/score/build-clangwerk/ossia-score
```

Already have score? Skip the clone and replace `~/score` with your checkout.
Keep this directory in place: Ninja calls `cwk-cxx` on rebuilds.

The script downloads and verifies [Clangwerk .8](https://github.com/ossia/clangwerk/releases/tag/v23.1.8-ossia.8)
and [auld](https://github.com/MaskRay/auld/commit/49b6d418eb7c0ab54016420e386beb2bc8b428e0)
inside `build-clangwerk`. It does not replace system tools. Run it again to
upgrade an existing Clangwerk build. To use system LLD instead, install `lld`
and run `CWK_LINKER=lld ./build.sh ~/score`.

To step through C++ in a debugger, run `./build.sh ~/score --symbols` instead.
It enables split DWARF and uses LLVM rather than TPDE. Switching modes rebuilds
objects. Both modes generate `build-clangwerk/compile_commands.json` for editors.

## After an edit

```sh
cmake --build ~/score/build-clangwerk -j4
~/score/build-clangwerk/ossia-score
```

For an FX-only change, add `--target score_plugin_fx` to the build command.
Restart score to load the rebuilt plug-in.

**Parallelism:** The first build defaults to four jobs. On a larger machine,
use `CMAKE_BUILD_PARALLEL_LEVEL=16 ./build.sh ~/score`. Reduce the job count
if you run out of memory.
