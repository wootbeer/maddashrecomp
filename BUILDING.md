# Building Guide

You need your own copy of **Mad Dash Racing (USA)**. Nothing from the
game is committed to this repository; the recompiled code is generated from
your `default.xbe` locally, into `gen/`, which git ignores.

## 1. Clone with submodules

```bash
git clone --recurse-submodules https://github.com/wootbeer/maddashrecomp.git
# if you forgot --recurse-submodules:
git submodule update --init --recursive
```

This pulls in `external/xboxrecomp` (the recompiler and kernel layer),
`external/SDL` (SDL 3), `external/SPIRV-Headers` (for Lossless Scaling
frame generation) and `external/glslang` (the game's vertex programs made
into GPU shaders of their own while it runs; without it they are
interpreted on the GPU, slower on phones and handhelds), and
`external/libchdr` (CHD disc images).

## 2. Install dependencies

All platforms need **CMake 3.20+**, **Ninja** (recommended) and
**Python 3.10+** with the `capstone` module:

```bash
python -m pip install capstone
```

The game can use Lossless Scaling's frame generation (LSFG 3.1) with your own
copy of Lossless Scaling's `Lossless.dll` (`lib/lsfg`). Building it needs
SPIR-V's headers, which come with the `external/SPIRV-Headers` submodule
(step 1). CMake prints `Lossless Scaling frame generation built` when it
found them; without them the game builds without it and the menu's
Lossless.dll line reads "Not built". `-DMDR_SPIRV_HEADERS=...` points
elsewhere if you need to.

### Windows

Visual Studio 2022 with the "Desktop development with C++" workload, which
includes CMake and Ninja. Build from the "x64 Native Tools Command Prompt".

### Linux (Ubuntu/Debian)

```bash
sudo apt-get install build-essential g++ cmake ninja-build python3-pip libssl-dev \
    libx11-dev libxext-dev libxcursor-dev libxi-dev libxrandr-dev libxss-dev \
    libxtst-dev libxfixes-dev libxkbcommon-dev libwayland-dev libdecor-0-dev \
    libdbus-1-dev libudev-dev libpulse-dev libpipewire-0.3-dev libasound2-dev
```

SDL loads X11, Wayland, the sound servers and Vulkan at run time, so the
executable needs only the C library; the packages above are what lets SDL
build that support in. For a release that runs on the Steam Deck and other
distributions, build on Ubuntu 22.04 (WSL2 on Windows works): the binary
then needs no newer glibc than 2.35 (SteamOS has newer).

## 3. Generate the recompiled code

Point the script at your `default.xbe`, or straight at your disc image:

```bash
python tools/recomp.py path/to/default.xbe
python tools/recomp.py path/to/MadDash.iso
```

It checks that this is the USA release, then writes about two million lines
of C into `gen/`. This takes about four minutes.

## 4. Build

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
```

The executable is `build/MadDashRecomp` (`MadDashRecomp.exe` on Windows).
Without step 3, this builds the launcher on its own, which is enough to test
the game-file setup.

If configure stops with "Could not apply ... to external/xboxrecomp" (a
patch changed since it was applied), reset the checkout and configure again;
every file the reset removes came from those patches:

```bash
git -C external/xboxrecomp checkout -- .
git -C external/xboxrecomp clean -fd
```

## 5. Run

```
MadDashRecomp                  first run asks for your disc image or game folder
MadDashRecomp --setup          choose the game files again
MadDashRecomp --import-iso F   import a disc image without the dialogs
MadDashRecomp --game-dir DIR   use an extracted game folder for this run
MadDashRecomp --check          check the game files, print the result, exit
MadDashRecomp --boot           start the game at once, without the launcher
MadDashRecomp --log FILE       write the log straight into FILE (on Windows,
                            use this instead of piping through PowerShell,
                            which can stall the game)
MadDashRecomp --data-dir DIR   settings, saves, caches and imported game files
                            in DIR for this run (--save-dir is the same)
MadDashRecomp --log-dir DIR    maddashrecomp.log and xbox_kernel.log in DIR
                            for this run
```

## 6. Package a release

```bash
python tools/package.py
```

This builds into `build-release/` with no console window on Windows and the
C runtime linked in (players need no Visual C++ redistributable), then writes
`dist/MadDashRecomp-v<version>-windows-x64.zip` with the executable, README,
CHANGELOG and licenses. On Linux it writes
`dist/MadDashRecomp-v<version>-linux-x86_64.tar.gz` (a tarball keeps the
executable bit) with the binary stripped; the unstripped one stays in
`build-release/` to read crash reports (`addr2line -f -e MadDashRecomp 0xOFFSET`). Release builds always write `maddashrecomp.log` in the
data folder; keep `build-release/MadDashRecomp.pdb` from the build you publish,
to read crash reports by their executable offsets.

The app icon is drawn by `tools/make_icon.py` (needs Pillow) into `icons/`.
