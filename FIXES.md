# Fixes in this fork

Fixes to ScriptHook VI for PS5 found while testing on a jailbroken PS5 with GTA VI 01.002.001 (PPSA38500), on top of upstream **v0.4.0** (engine v0.6.0). Host tests pass (16/16) and the console build links.

## 1. Native table regenerated on engine v0.6.0 names

**Files:** `platforms/ps5/runtime/natives_ps5.inc`, `platforms/ps5/payload/targets_ps5.c`

- **What was wrong:** v0.4.0 moved to engine v0.6.0, which names 192 natives that used to be `_0x<id>` (Bink movie, sprite and map-entity natives), but `natives_ps5.inc` was still generated from the old names. Mods built against the v0.6.0 SDK that call those natives by their new names found nothing on PS5.
- **Fix:** regenerated `natives_ps5.inc` with `tools/ps5_natives/gen_natives_ps5.js` from the v0.6.0 NativeDB. Handler ids and PS5 RVA hints are unchanged; only the names, and so the name hashes, change.
- **Knock-on fix:** native `0x9F47B86CD5A28148` is now `VI_DRAW_SPRITE_BY_KEY`. The six GPU-overlay targets in `targets_ps5.c` were anchored on `native:_0x9F47B86CD5A28148` (`native_lock`, `native_lock_acquire`, `native_lock_release`, `txd_lookup`, `gfx_list`, `gfx_list_index`), so with the regenerated table they would stop resolving and the menu would silently fall back to the slower flip overlay. They're now anchored on the new name. Verified on hardware: all six resolve.

## 2. Control blocking uses GTA VI's control hashes

**Files:** `platforms/ps5/runtime/runtime.cpp`, `platforms/ps5/runtime/native_call.c`, `platforms/ps5/runtime/native_call.h`, `tests/ps5/native_call_tests.c`

- **What was wrong:** while the trainer menu is open, the runtime tells the game to ignore the buttons the menu uses. `kDefaultBlockControls` passed GTA V's integer control ids (24, 25, 140, 188…) to `DISABLE_CONTROL_ACTION`, but GTA VI takes `atStringHash("INPUT_...")`. The game looked them up as hashes, so it blocked the wrong controls (or none), and with `disableRelated = 1` it could also affect related actions such as aiming, weapon switching and vehicle entry.
- **Fix:** uses the same set as the Windows build (`src/games/gta6/vi_ui_adapters.h`, `kMenuControls`), hashed with `Joaat`, and `disableRelated = false` like the Windows adapter.

## 3. Flip overlay drawn once per frame, not 500 times a second

**File:** `platforms/ps5/runtime/runtime.cpp`

- **What was wrong:** when the menu is drawn through the flip overlay (the CPU path, used when the GPU overlay isn't available), the runtime thread wakes every ~2 ms and re-rasterized the menu and status line into the scan-out buffer on every wake-up: about 500 read-modify-write passes a second over GPU memory, even when nothing had changed.
- **Fix:** draws once per presented buffer (when the game's current flip index or buffer changes) and skips frames with nothing to draw.
- **Also:**
  - `SHVI_GPU_MODE=0` now skips GPU-overlay setup completely, so the flip path can be tested on its own.
  - The runtime logs its per-frame cost every 600 frames (`perf: … avg … us, max … us`). Measured on hardware: about 94 µs per frame on average.

## 4. Hook thunks keep every register they should

**File:** `platforms/ps5/runtime/hooks.cpp`

- **script_call thunk:** only `rax` of script_call's result was kept across the C++ tick, which is free to clobber `rdx`, `xmm0` and `xmm1`. All four are now saved and restored.
- **link (program patcher) thunk:** only `rdi` was saved around `shvi_ps5_record_program`. The C++ recorder clobbers `rsi`…`r9` before the original patcher runs, so the patcher could get the wrong arguments. All six integer argument registers are now saved.

## Known issue, not fixed here: loading the mod breaks GTA VI's streaming

After `ScriptHookVI.elf` runs, the game streams low-detail peds, buildings and ground for the rest of the session. Scripts that wait on assets stall: the phone opens blank, peds can't be talked to, and weapon-wheel icons are missing. Testing traced this to the loader's `ptrace` attach. A payload that only does `PT_ATTACH` → `PT_DETACH` reproduces it, while reading the game's memory through the kernel without stopping it does not, and neither memory use nor the hooks cause it. The full test table is in the issue filed with upstream. A loader that never stops the game is needed to fix it; this fork does not include one.
