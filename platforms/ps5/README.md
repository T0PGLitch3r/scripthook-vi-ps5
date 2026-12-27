# ScriptHook VI on PS5

This is the PS5 platform of the ScriptHook VI engine. Use story mode only. Stay offline. Keep the console off PSN.
This platform lives in [T0PGLitch3r/scripthook-vi-ps5](https://github.com/T0PGLitch3r/scripthook-vi-ps5) and builds on the engine in `vendor/scripthook-vi`. The design notes are in
[`docs/ps5/`](../../docs/ps5/). This platform uses only open-source homebrew tools. It uses no Sony SDK material. It shares no proprietary files.

> This is a research and education project. It uses reverse engineering. It shares no
> proprietary files. See [Purpose and rules](../../README.md#purpose-and-rules).

## Layout

| Path | What |
|---|---|
| `runtime/` | The PS5 runtime. It links the portable engine (`vendor/scripthook-vi/src/engine`), the log, the pad mapping, and the lifecycle. `shvi_add_mod` links it with one mod into `<mod>.elf` |
| `runtime/runtime_main.cpp` | The standalone entry of the image. It runs the **dry run**: a mod in its own process, with no game |
| `runtime/draw.cpp` | The menu renderer. It answers `UI_DRAW_RECT`, `UI_DRAW_TEXT`, and `UI_DISABLE_MENU_CONTROLS` (the names that `shvi/vi_ui.hpp` calls). It sends each frame to the flip thread. It draws the frame on the CPU (`shvi_ps5_runtime_draw`) |
| `runtime/menu_font.inc` | The generated glyph table (DroidSans and Roboto Medium, 32 px, 4-bit). `vendor/scripthook-vi/tools/fontbake` makes it |
| `runtime/pad_map.c` | DualSense buttons to SHVI key codes (L1+R3 = F4, d-pad = arrows, Cross = Return, Circle = Back) |
| `payload/` | `shvi_loader.elf`. You send it to the ELF loader. It finds the game, runs code inside the game, and lists mod images |
| `tools/self2elf.py` | It converts a decrypted fake-signed SELF (your own dump) into a plain ELF. You use the ELF for offline analysis |
| `tests/` | Host tests: `test_self2elf.py` and `test_proc.c` (`make test`); the rest are in `tests/ps5/` (`ctest`, see the top-level README) |
| `work/` | Game-derived files. Git ignores them. You never commit or share them |

## Build

```sh
# Use the shvi CLI (Linux, or WSL on Windows). This builds every mod image and the loader.
shvi build --target ps5
# Or use plain CMake in this repo. This builds the samples as PS5 images and shvi_loader.elf.
cmake -S . -B build/ps5 -DCMAKE_TOOLCHAIN_FILE=sdk/cmake/toolchains/ps5.cmake && cmake --build build/ps5
make -C platforms/ps5 test        # host tests (python + C); or: cmake -S . -B build/host && ctest --test-dir build/host
```

Toolchain: [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk) v0.50 (GPLv3, John Törnblom), clang-18,
lld-18. `shvi doctor --install-ps5-sdk` puts the SDK into `~/.shvi/ps5-payload-sdk`.

## Run (ask before every console action)

In-game run:

1. Set `PS5_PAYLOAD_SDK`. Build the payloads: `make -C platforms/ps5/payload`.
2. FTP `<mod>.elf` to `/data/shvi/mods/`. Keep only one `.elf` file in this folder.
3. Start GTA VI in story mode. Stay offline.
4. Send `ScriptHookVI.elf` (`build/ps5/` from CMake, `payload/build/` from make) to elfldr: `nc -q0 <ip> 9021 < ScriptHookVI.elf`.
5. Push L1+R3 to open the menu.

Do not send `ScriptHookVI.elf` again while the runtime is in the game. Restart the game first.
`shvi_loader.elf` does only the injection test. It does not start your mod.

Dry run: send `<mod>.elf` itself. The console shows this notification: `shvi: dry run done, 600 frames, 1 script(s) live, 0 crashed`.
The `menu` argument also opens the menu. The dry run draws the menu into a 1920x1080 frame with the PS5 renderer. It
saves `/data/shvi/menu_dryrun.bmp`. FTP the file back to see what the flip hook draws.

## Drawing

A PS4 GTA V menu draws through the game. It calls `DRAW_RECT`, `SET_TEXT_*`, and `END_TEXT_COMMAND_DISPLAY_TEXT` every
frame from a hooked native. GTA VI has no script draw natives (`src/games/gta6/vi_ui_adapters.h`). So on PS5 the
runtime draws itself:

1. Mods lay out the menu with `shvi::ui`. They submit it through `shvi::vi::EngineBackend`. This is the same code as on
   Windows. The runtime's native backend (`draw.cpp`, `DrawNatives`) catches the three `UI_*` names. It hands them to
   the shared draw layer (`vendor/scripthook-vi/src/engine/draw.h`, the same list that Windows uses). Other hashes go on to the native table.
   The PS5's `draw::Platform` is `PadClaim`. `UI_DISABLE_MENU_CONTROLS` reaches it.
2. `shvi_ps5_runtime_frame` publishes the frame's items. It clears them when the online guard latches.
   Use `shvi_ps5_runtime_frame_at(frame_id)` for a hook that fires more than once per frame. A PS4 menu does the same.
   It patches `IS_PLAYER_ONLINE` and gates on `GET_FRAME_COUNT`.
3. The flip hook calls `shvi_ps5_runtime_draw(&surface)` on the next frame to show. It sizes text like the Windows
   overlay (line height = scale x screen height x 0.06). So a menu looks the same on both platforms.
4. While a mod calls `UI_DISABLE_MENU_CONTROLS`, `shvi_ps5_runtime_pad` removes the d-pad and face buttons from the pad
   state (`SHVI_PAD_MENU_MASK`). The pad hook passes that state to the game.

We read the flip buffers on hardware. We use `payload/probe.c` (`shvi_probe.elf`, read-only) on GTA VI in 4K output:
- Two buffers, 3840x2160, 8-bit R8G8B8A8 unorm (CB_COLOR0_INFO format 8_8_8_8, standard swap; the game's own format
  id is 28). The map is CPU read/write (protection 0xF3).
- **Tiled**: AMD GFX10 `SW_64K_R_X`, 16 pipes, pipe/bank xor 0. This gives 128x128-pixel 64 KiB tiles in row-major
  order, 30 x 17 tiles. The renderer writes tiled pixels itself (`SHVI_PS5_TILE_GFX10_64K_R_X`). We found the equation.
  We scored every 64 KiB pattern in Mesa's addrlib against the frame data. We drew the menu into the frame data and
  detiled it. The result is a clean composite.
- Still open: is the mapping cacheable? Blending reads the buffer back. Reads from write-combined memory are slow. The
  menu covers only a small part of the frame. Measure the cost in the flip hook before you optimize it.

## Status

| Piece | State |
|---|---|
| Toolchain, CMake toolchain file, mod images + loader build | ✅ built in WSL and CI |
| Runtime: engine, ucontext scheduler, log, pad mapping | ✅ host-tested (Windows + Linux); 🧪 on console (dry run not yet run) |
| Loader milestone 1: find the game, remote-call `open`/`write`/`close` inside it | ✅ attach/call/detach run on hardware, game stays alive (`docs/ps5/STATUS.md`); the in-game file write lands outside the game's sandbox fs |
| W^X code-mapping primitive: map a page, make it R-X via the kernel, run a stub (`shvi_jit_selftest.elf`) | ✅ run on hardware, stub returned 0x5176, game alive |
| Map a mod image into the game and call `shvi_ps5_runtime_start` | ✅ run on hardware (`docs/ps5/STATUS.md`) |
| Game-profile resolver (signatures) + shared control page (`payload/resolve.c`) | ✅ host-tested; used by the in-game run |
| Script tick → runtime thread, pad GOT hook → `shvi_ps5_runtime_pad` (`hooks.cpp`/`hooks.c`, `ScriptHookVI.elf`) | ✅ run on hardware (01.002.001) |
| `DISABLE_CONTROL_ACTION` per-frame block (`native_call.c`) | ✅ host-tested; default id list wired (GTA control enum, 🧪 confirm numbering on VI) |
| PS5 signature profile + native table (natives bound by handler id) | ✅ run on hardware: 177 of 182 trainer features available |
| Menu through the game's script-graphics list (`gpu_overlay.*`) | ✅ run on hardware; small text is soft |
| Online guard (game mode read) → `shvi_ps5_runtime_block` | 📐 not connected: stay offline |
| Drawing: `UI_DRAW_*` captured, CPU renderer, `shvi_ps5_runtime_draw` | ✅ host-tested + dry-run screenshot; 🧪 on console |
| Drawing through the game: Scaleform/GFx backend `shvi_ps5_runtime_draw_scaleform` (`draw_scaleform.cpp`) | ✅ translation + `GFx::Value` ABI host-tested (type@+0x18, value@+0x20); 🧪 console (`hud_movie_root` is a runtime pointer, still TODO) |
| Flip-buffer layout (tiled GFX10 `SW_64K_R_X`, R8G8B8A8, 2 x 3840x2160) | ✅ read on hardware; renderer draws tiled, checked on a real frame read |
| Flip hook calling `shvi_ps5_runtime_draw` on the game's frame | 📐 not necessary while the GPU overlay operates |

## Licensing

We build the payload against the ps5-payload-sdk (GPLv3). The ptrace privilege swap in `payload/inject.c`
uses that SDK's documented privilege pattern. The process walk in `payload/proc.c` uses the SDK's documented
process-list layout. We vendor no third-party source.

The code in this directory has the same [GPL-3.0-or-later](../../LICENSE) license as the rest of the repository.

`tools/fontbake` makes the glyph bitmaps in `runtime/menu_font.inc`. It uses DroidSans and Roboto Medium (both Apache
License 2.0, as shipped in Dear ImGui's `misc/fonts`) and stb_truetype (public domain).
