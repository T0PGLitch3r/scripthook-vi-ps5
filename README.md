# ScriptHook VI for PS5

> **This fork:** fixes on top of v0.4.0 (engine v0.6.0 native names, GTA VI control hashes, flip-overlay redraw rate, hook-thunk registers) and a known streaming issue are described in [FIXES.md](FIXES.md).

[![ci](https://github.com/modpapi/scripthook-vi-ps5/actions/workflows/ci.yml/badge.svg)](https://github.com/modpapi/scripthook-vi-ps5/actions/workflows/ci.yml)
[![release](https://img.shields.io/github/v/release/modpapi/scripthook-vi-ps5)](https://github.com/modpapi/scripthook-vi-ps5/releases/latest)

The PS5 port of [ScriptHook VI](https://github.com/modpapi/scripthook-vi), the script hook and mod loader for
GTA VI story mode. A loader payload (`ScriptHookVI.elf`) finds the game on a jailbroken console, maps one mod
image into it and starts the ScriptHook VI engine inside the game. The same C and C++ mods that run on the PC
build for the PS5 from the same source.

Story mode only. Stay offline. Keep the console off PSN. You need your own legal copy of the game.

| Repository | What |
|---|---|
| [modpapi/scripthook-vi](https://github.com/modpapi/scripthook-vi) | The engine, the SDK, NativeDB and the PC/Xbox hosts (here as the `vendor/scripthook-vi` submodule) |
| **modpapi/scripthook-vi-ps5** (this one) | The PS5 runtime, the loader payload, their tests, and the PS5 releases |
| [modpapi/shvi](https://github.com/modpapi/shvi) | `shvi`, the command line that installs, builds and deploys for PC and PS5 ([shvi.lol](https://shvi.lol)) |

## Contents

- [Install](#install) (players)
- [Write a PS5 mod](#write-a-ps5-mod) (mod authors, with the `shvi` CLI or plain CMake)
- [Build from source](#build-from-source)
- [Repository layout](#repository-layout)
- [Releases and the engine version](#releases-and-the-engine-version)
- [Purpose and rules](#purpose-and-rules)

## Install

You need a jailbroken PS5 running an ELF loader on port 9021 (elfldr) and an FTP server on port 2121, and
GTA VI 01.002.001.

### With the shvi CLI

```sh
irm shvi.lol/install.ps1 | iex                  # Windows (PowerShell)
curl -fsSL https://shvi.lol/install.sh | bash   # Linux, macOS

shvi install --layer ps5 --host 192.168.1.50 --mod trainer
```

`shvi install` downloads `scripthook-vi-<version>-ps5.zip` from this repository's releases, checks it against
`SHA256SUMS.txt`, uploads the mod image over FTP and sends `ScriptHookVI.elf` to the ELF loader. It asks before
it touches the console. See the [CLI reference](https://github.com/modpapi/shvi/blob/main/docs/CLI.md).

### By hand

Download `scripthook-vi-<version>-ps5.zip` from the [latest release](https://github.com/modpapi/scripthook-vi-ps5/releases/latest), then:

1. FTP one mod image (for example `mods/trainer.elf`) to `/data/shvi/mods/`. Keep only one `.elf` there.
2. Start GTA VI in story mode, offline.
3. Send the loader: `nc -q0 <ps5-ip> 9021 < ScriptHookVI.elf`. Send it once per game start.
4. L1+R3 opens the menu.

To uninstall, delete `/data/shvi/` on the console and restart the game.

## Write a PS5 mod

A PS5 mod is a native C or C++ plugin written against the same SDK as a PC mod (`shvi/shvi.h`, `shvi/shvi.hpp`,
the typed NativeDB). For the PS5 it is linked with the PS5 runtime and the engine into one self-contained
image, `<mod>.elf`. Lua, JavaScript and C# scripts are PC-only.

The console build uses the open-source [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk) v0.50, a Linux
toolchain. On Windows it runs in WSL (`wsl --install -d Ubuntu-24.04`). No Sony SDK material is used.

### With the shvi CLI

```sh
shvi doctor --install-ps5-sdk                  # ps5-payload-sdk into ~/.shvi/ps5-payload-sdk (Linux or WSL)
shvi new "My Mod" --lang cpp --targets pc,ps5 --template menu
cd my-mod
shvi build --target ps5                        # build/ps5/my_mod.elf + ScriptHookVI.elf
shvi package --target ps5                      # dist/my_mod-0.1.0-ps5.zip for players
shvi deploy ps5 --host 192.168.1.50            # FTP the image, send ScriptHookVI.elf (asks first)
```

`shvi platform add ps5` adds the PS5 to an existing native project, including its CI workflow.

### With plain CMake

A PS5 build needs two archives unpacked into the **same** folder:

1. `shvi-sdk-<engine>.tar.gz` from [modpapi/scripthook-vi releases](https://github.com/modpapi/scripthook-vi/releases): headers, CMake, the engine.
2. `shvi-sdk-ps5-<version>.tar.gz` from [this repository's releases](https://github.com/modpapi/scripthook-vi-ps5/releases), unpacked over it: `sdk/cmake/ShviModPs5.cmake`, the PS5 toolchain file, the PS5 runtime and the prebuilt `ScriptHookVI.elf`. Its `PS5_ENGINE_VERSION` file names the engine release it was built with.

```sh
mkdir sdk
tar -xzf shvi-sdk-0.3.0.tar.gz     --strip-components=1 -C sdk
tar -xzf shvi-sdk-ps5-0.1.0.tar.gz --strip-components=1 -C sdk
export SHVI_SDK=$PWD/sdk PS5_PAYLOAD_SDK=$HOME/.shvi/ps5-payload-sdk
```

```cmake
cmake_minimum_required(VERSION 3.24)
project(my_mod LANGUAGES C CXX)
include($ENV{SHVI_SDK}/sdk/cmake/ShviMod.cmake)   # with the ps5 toolchain, this hands over to ShviModPs5.cmake
shvi_add_mod(my_mod SOURCES src/main.cpp)         # ps5: my_mod.elf (mod + PS5 runtime + engine)
shvi_add_ps5_loader()                             # ps5: ScriptHookVI.elf, shvi_loader.elf; elsewhere nothing
```

```sh
cmake -S . -B build/ps5 -DCMAKE_TOOLCHAIN_FILE=$SHVI_SDK/sdk/cmake/toolchains/ps5.cmake
cmake --build build/ps5
```

The same `CMakeLists.txt` builds the PC `.asi` (win64) and the simulator `.so` (sim) without the toolchain file.

## Build from source

```sh
git clone --recursive https://github.com/modpapi/scripthook-vi-ps5.git
cd scripthook-vi-ps5

# Console: ScriptHookVI.elf, shvi_loader.elf and the samples (hello_engine, menu_demo, trainer) as mod images
export PS5_PAYLOAD_SDK=$HOME/.shvi/ps5-payload-sdk
cmake -S . -B build/ps5 -DCMAKE_TOOLCHAIN_FILE=sdk/cmake/toolchains/ps5.cmake -DCMAKE_BUILD_TYPE=Release
cmake --build build/ps5 --parallel

# Host: every PS5 unit test and the runtime "dry run" (a mod + the PS5 runtime as a desktop program)
cmake -S . -B build/host -DCMAKE_BUILD_TYPE=Release   # clang/gcc on Linux and macOS, or -A x64 with MSVC
cmake --build build/host --parallel
ctest --test-dir build/host --output-on-failure

# Release packages from the console build (what CI publishes)
bash tools/release/package.sh --version "$(cat version.txt)" --elfs build/ps5 --out dist
bash tools/release/test-sdk-addon.sh dist/shvi-sdk-ps5-*.tar.gz   # a `shvi new` project against them (needs bun)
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

Releases are automatic. PR titles are [Conventional Commits](https://www.conventionalcommits.org/)
(`feat(runtime): ...`, `fix(loader): ...`). release-please keeps a `chore: release vX.Y.Z` PR open, and merging
it publishes the release: `scripthook-vi-<v>-ps5.zip`, `shvi-sdk-ps5-<v>.tar.gz`/`.zip`, the loader ELFs and
`SHA256SUMS.txt`. See [docs/VERSIONING.md](docs/VERSIONING.md).

The engine is pinned by the `vendor/scripthook-vi` submodule, and the pin is always an engine release tag: CI
refuses a commit between releases. When the engine publishes a release, `engine-bump.yml` opens a
`fix(engine): build on engine vX.Y.Z` PR (`feat(engine)` for an engine minor release), so CI checks the PS5 build
against it and merging it leads to a PS5 release on the new engine. A change that affects both repositories goes
into the engine first and is released there; the PS5 side follows in the bump PR. See
[CONTRIBUTING.md](CONTRIBUTING.md).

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
