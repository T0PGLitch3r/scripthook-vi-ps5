# ScriptHook VI for PS5

The PS5 port of ScriptHook VI, the script hook and mod loader for GTA VI story mode. A loader payload
(`ScriptHookVI_v15.7.elf`) finds the game on a jailbroken console, maps one mod image into it and starts the
ScriptHook VI engine inside the game. The same C and C++ mods that run on the PC build for the PS5 from the same
source.

ScriptHook VI and this port were made by **modpapi**, whose repositories can no longer be reached. This repository
carries the PS5 port on. The loader since v15 (no ptrace, no reboot) is made by
**[T0PGLitch3r](https://github.com/T0PGLitch3r)** with help from Claude. It stays under the GPL-3.0, see
[LICENSE](LICENSE).

Story mode only. Stay offline. Keep the console off PSN. You need your own legal copy of the game.

| Repository | What |
|---|---|
| **T0PGLitch3r/scripthook-vi-ps5** (this one) | The PS5 runtime, the loader payload and their tests |
| [L7NEG/scripthook-vi](https://github.com/L7NEG/scripthook-vi) | A public copy of modpapi's engine, SDK and NativeDB (here as the `vendor/scripthook-vi` submodule, at modpapi's v0.6.0) |

## Contents

- [Install](#install) (players)
- [Write a PS5 mod](#write-a-ps5-mod) (mod authors)
- [Build from source](#build-from-source)
- [Repository layout](#repository-layout)
- [Releases and the engine version](#releases-and-the-engine-version)
- [Purpose and rules](#purpose-and-rules)

## Install

You need a jailbroken PS5 running an ELF loader on port 9021 (elfldr) and an FTP server on port 2121, and
GTA VI 01.002.001.

Download `ScriptHookVI_v15.7.elf` from [`releases/loader-v15.7/`](releases/loader-v15.7) or from the
[releases page](https://github.com/T0PGLitch3r/scripthook-vi-ps5/releases), then:

1. FTP one mod image to `/data/shvi/mods/`. Keep only one `.elf` there.
2. Start GTA VI in story mode, offline. (You can also send the loader first: it waits up to 5 minutes for the game.)
3. Send the loader: `nc -q0 <ps5-ip> 9021 < ScriptHookVI_v15.7.elf`. Send it once per game start.
4. L1+R3 opens the menu.

What changed in each version of the loader: [docs/ps5/NOPTRACE.md](docs/ps5/NOPTRACE.md).

To uninstall, delete `/data/shvi/` on the console and restart the game.

## Write a PS5 mod

A PS5 mod is a native C or C++ plugin written against the same SDK as a PC mod (`shvi/shvi.h`, `shvi/shvi.hpp`,
the typed NativeDB). For the PS5 it is linked with the PS5 runtime and the engine into one self-contained
image, `<mod>.elf`. Lua, JavaScript and C# scripts are PC-only.

The console build uses the open-source [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk) v0.50, a Linux
toolchain. On Windows it runs in WSL (`wsl --install -d Ubuntu-24.04`). No Sony SDK material is used.

Get this repository with its engine as in [Build from source](#build-from-source), then point `SHVI_SDK` at it:

```sh
export SHVI_SDK=/path/to/scripthook-vi-ps5 PS5_PAYLOAD_SDK=$HOME/.shvi/ps5-payload-sdk
```

```cmake
cmake_minimum_required(VERSION 3.24)
project(my_mod LANGUAGES C CXX)
include($ENV{SHVI_SDK}/sdk/cmake/ShviModPs5.cmake)
shvi_add_mod(my_mod SOURCES src/main.cpp)         # ps5: my_mod.elf (mod + PS5 runtime + engine)
shvi_add_ps5_loader()                             # ps5: ScriptHookVI.elf, shvi_loader.elf; elsewhere nothing
```

```sh
cmake -S . -B build/ps5 -DCMAKE_TOOLCHAIN_FILE=$SHVI_SDK/sdk/cmake/toolchains/ps5.cmake
cmake --build build/ps5
```

## Build from source

```sh
git clone --recursive https://github.com/T0PGLitch3r/scripthook-vi-ps5.git
cd scripthook-vi-ps5
git -C vendor/scripthook-vi apply ../../patches/vendor-scripthook-vi-native-task.patch   # see patches/README.md

# Console: ScriptHookVI.elf, shvi_loader.elf and the samples (hello_engine, menu_demo, trainer) as mod images
export PS5_PAYLOAD_SDK=$HOME/.shvi/ps5-payload-sdk
cmake -S . -B build/ps5 -DCMAKE_TOOLCHAIN_FILE=sdk/cmake/toolchains/ps5.cmake -DCMAKE_BUILD_TYPE=Release
cmake --build build/ps5 --parallel

# Host: every PS5 unit test and the runtime "dry run" (a mod + the PS5 runtime as a desktop program)
cmake -S . -B build/host -DCMAKE_BUILD_TYPE=Release   # clang/gcc on Linux and macOS, or -A x64 with MSVC
cmake --build build/host --parallel
ctest --test-dir build/host --output-on-failure
```

`make -C platforms/ps5 test` runs the C and Python host tests without CMake. How to run a build on the console,
what is proven on hardware and the notes from bring-up are in [`platforms/ps5/README.md`](platforms/ps5/README.md)
and [`docs/ps5/`](docs/ps5/) ([status](docs/ps5/STATUS.md), [console setup](docs/ps5/CONSOLE.md)).

## Repository layout

| Path | What |
|---|---|
| `platforms/ps5/payload/` | The loader payload: finds the game, maps the mod image, resolves natives and signatures, installs the hooks |
| `platforms/ps5/runtime/` | The PS5 runtime linked into every mod image: engine glue, native table, menu drawing (CPU, flip and GPU overlay), pad mapping |
| `platforms/ps5/tools/self2elf.py` | Converts your own decrypted SELF dump into a plain ELF for offline analysis |
| `sdk/cmake/ShviModPs5.cmake` | The ps5 platform for the SDK: `shvi_add_mod()` and `shvi_add_ps5_loader()` |
| `sdk/cmake/toolchains/ps5.cmake` | The CMake toolchain over ps5-payload-sdk |
| `cmake/host_tests.cmake`, `tests/ps5/` | Host tests and the desktop dry run |
| `tools/ps5_natives/` | Generates the PS5 native table (`runtime/natives_ps5.inc`) from NativeDB |
| `tools/release/` | The release packages, their `INSTALL.txt` and the SDK add-on test |
| `vendor/scripthook-vi/` | The engine repository (submodule) |

## Releases and the engine version

The loader's versions (v15.7) are released by hand: a `release/v...` branch, the built loader under `releases/`, and a
GitHub release. The automatic releases described in [docs/VERSIONING.md](docs/VERSIONING.md) were modpapi's and are
switched off here.

The engine is pinned by the `vendor/scripthook-vi` submodule to modpapi's v0.6.0 (`013488c`). Changes to it are kept in
[`patches/`](patches/README.md).

## Purpose and rules

ScriptHook VI is a research and education project. It studies GTA VI with reverse engineering.

- **Research and education only.** The project is non-commercial.
- **No proprietary files.** The repository holds no game files and no game-derived content, and never shares
  them. Game-derived files you make for analysis stay in git-ignored `work/` folders. You use your own legal copy
  of the game.
- **Story mode and offline only.** The hook runs only in single-player story mode. The project adds no evasion code.
- **Open-source tooling only.** The PS5 build uses the homebrew ps5-payload-sdk; no Sony SDK material.
- **No affiliation.** Rockstar Games, Take-Two Interactive and Sony Interactive Entertainment do not endorse this
  project. GTA VI and PS5 are their trademarks.

GPL-3.0-or-later, see [LICENSE](LICENSE).
