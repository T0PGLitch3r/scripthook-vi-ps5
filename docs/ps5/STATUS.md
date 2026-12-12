# Status

## Done

- **Flip-buffer overlay on HDR output (2026-12-12, ps5-01.002.001).** On HDR output GTA VI scans out 10-bit
  `R10G10B10A2` (format code 24 at `flip_dims + 0x10`; 28 = `R8G8B8A8` on SDR output). The overlay wrote
  8-bit RGBA into it, so menus drawn on this path came out magenta and cyan, and translucent fills mangled the
  frame behind them.
  - The runtime now reads the code each frame and draws in that format. On HDR10 it converts each colour to
    BT.2020 and PQ at the 203-nit reference white (BT.2408), then blends the code values. An unknown code
    draws nothing.
  - Who uses this path: every mod whose image leaves no flexible memory for the GPU overlay's 2 MB block.
    Kerosene (3.3 MB image) is one: the loader logs "available flexible memory 0" and every block size fails.
    With the sample trainer (1.4 MB) the block fits, but then `scePthreadCreate` for the runtime thread fails
    with `0x80020023`, so the trainer has no fallback either.

- **GPU draw backend with our own texture (2026-12-02, proven on hardware).** The menu is now drawn by the game's own renderer, not by the CPU into the scan-out buffer (`runtime/gpu_overlay.h`).
  - **How a frame is drawn:**
    1. After each engine frame, on the tick, the frame's `UI_DRAW_*` list is rasterized into our own linear RGBA8 texture (straight alpha). Only the bounding box is drawn, laid out on a virtual 2560×1440 screen, and only when the content changes.
    2. One 80-byte sprite item goes into the game's script-graphics list (GTA V's `DRAW_SPRITE` queue) under the native lock.
    3. The game's render thread draws it after the HUD.
  - **Our texture:** a clone of a live texture object. Its view (+0x28 → +0x60), self pointer, pixels and GFX10 descriptor point at ours. The descriptor is built from a live one: format 56 = `8_8_8_8_UNORM`, linear, with the codes calibrated on 1,665 loaded textures.
  - **Memory:** GTA VI keeps all of its direct memory (largest free block 1 MB), so the loader maps **flexible memory with CPU RW + GPU read** (`sceKernelMapFlexibleMemory` prot 0x13). It got 2 MB, giving two 1024×256 textures. Proven step by step on the console with the `shvi_ps5_gpu_mode` knob, live through ps5debug: solid quad → game texture → our object/descriptor copy → our pixels.
  - **Result:** the position line and the whole VI TRAINER menu render through the game's renderer at a steady 30 fps. There is one re-raster per menu change and one push per frame, with no drops.
  - **New signature targets (ABI 11):** the native lock, acquire and release; the txd lookup; the list and its buffer index. All are anchored in the sprite native and match the ELF with hints off (26/26 targets).
  - **Fallback:** the flip-buffer overlay stays as the fallback and stands down while the GPU overlay is active.
  - **Known limits:**
    - The box covering the corner HUD and the right-hand menu is squeezed into 1024×256, so small text is soft. Per-cluster quads or more memory would fix this.
    - Only two textures (double-buffered).
    - The raster runs on the script tick.

- **SDK copy overrun fixed (2026-12-02):** 764 native offsets were silently corrupted.
  - **The bug:** the ps5-payload-sdk `kernel_proc_copyin`/`kernel_proc_copyout` fall back, when `mdbg_copy*` fails, to a per-page physical copy whose step is clamped to the total length instead of the remaining one. A call spanning pages therefore copies a whole page on its last step, past the destination (copyin) or past the caller's buffer (copyout).
  - **The damage:** the loader's 6,827-byte `shvi_ps5_native_state` write overran into the first 764 `shvi_ps5_native_off` entries with loader-heap bytes, so 11% of the natives (e.g. `GET_ENTITY_COORDS`) silently returned zeros.
  - **How it was found:** read the image with ps5debug-NG; a write watchpoint showed no game thread touches the region; disassembly of `crt1.o` showed the clamp.
  - **The fix:**
    - `shvi_copyin`/`shvi_copyout` in `payload/target.c` keep mdbg's one-call fast path and otherwise never hand the fallback a range that crosses a 4 KiB page (`shvi_page_piece`, host-tested).
    - Every payload call site uses them.
    - The loader reads the published bindings back and logs any mismatch.
  - **On hardware:** "published native bindings verified (6827 rows)", and the trainer has 177 of 182 features available (was 132).
  - **Rule:** do not call the SDK's `kernel_proc_copy*` directly.
- **GPU drawing through the game's script-graphics list (2026-12-02, probe):** a magenta sprite from the sprite native `_0x9F47B86CD5A28148` and a green solid rect pushed directly into the list (texture 0) both render through the game's renderer. The probe is in `runtime.cpp` behind `-DSHVI_GFX_PROBE`.

- **Game addresses resolved from the game's bytes, not RVAs** (2026-12-02): the loader no longer adds
  `SHVI_PS5_RVA_*` macros to `game_base`. `payload/resolve.c` binds the native table by each handler's
  embedded id (RVA = hint; a miss sweeps text for the id) and resolves every profile field the runtime uses
  with the signature set `payload/targets_ps5.c` on the C port of the Windows scanner (`payload/scan.c`):
  native-id anchors (`native:PLAYER_PED_ID` → tick call-site, `native:GET_FRAME_COUNT` → frame counter,
  `native:DISABLE_CONTROL_ACTION`), unique patterns with the old RVAs as hints (script VM + Task<T> engine
  functions, GFx, the ScriptStore static init, the video-out code for the flip globals), op chains (the
  `scePadReadState` GOT slot from a caller: call → PLT stub `jmp [slot]` → slot, value-checked against
  libScePad), and `ReadI32` for the TLS current-thread offset (new profile field `tls_cur_thread`, ABI 10).
  At most one pass over text, shared by the native sweep and all patterns. Proven against
  `game_prospero_master.elf` by `tests/ps5/resolve_tests.cpp` (`SHVI_PS5_GAME_ELF=...`): with every hint
  ignored, 6827/6827 natives and 20/20 targets resolve to the analysed build's values (~0.2–0.4 s on a PC).
  Replaced: `shvi_profile_verify`/`shvi_profile_default_checks` (its GFx CreateObject prologue matched 77
  places) and `shvi_profile_resolve_tick`. Dropped: `hud_manager_ptr` — the candidate 0xA3E9FA8 was the
  `__stack_chk_guard` GOT slot; `hud_help/feed/big_message` and `native_play_sound` are unused and stay 0.
  Hardware: not yet run on the console (`-DSHVI_RESOLVE_FORCE_PASS` exercises the pass on this build).

- **Build-specific profile inputs resolved by static RE** (2026-11-30, session 3): a headless IDA 9.5 session
  against `analysis/gta6_ps5/game.i64` (per `IDAT_USAGE.md`) closed three of the four TODOs in
  `runtime/game_profile.h`. Host-tested (`make -C platforms/ps5 ctest`, all suites pass), payload +
  full CMake tree build `-Wall -Wextra` clean.
  1. **Tick call-site.** Anchor = `PLAYER_PED_ID` (RVA 0x6C7C1D0): tiny, runs every frame. Its first
     internal `call rel32` (RVA 0x6C7C1FB) targets the native-lock acquire `sub_800001050` (RVA 0x1050) —
     a distinctive, stable callee. The loader now resolves `tick_callsite`/`tick_return` from the anchor
     bytes at install (`shvi_profile_resolve_tick` → `shvi_profile_find_callsite`), instead of expecting a
     pre-filled RVA. Because the anchor fires many times per frame, the tick thunk was switched from the
     bare `runtime_frame` to `shvi_ps5_tick_enter`, which reads the game frame counter (int32 at RVA
     0xE799614, from `GET_FRAME_COUNT`) and drives `runtime_frame_at` — so the menu still ticks exactly
     once per frame. New profile field `frame_count` (ABI bumped to 2). Confirmed against the real ELF
     bytes in `tests/ps5/profile_tests.c` (`test_resolve_tick`).
  2. **GFx::Value ABI (corrected).** Resolved from the game's own value converter `sub_801D4CBA0` (which
     SetMember/GetMember feed): the type tag is at **+0x18** and the value union at **+0x20** (a 0x28-byte
     struct), **not** the compact `{+0x00,+0x08,+0x10}` layout the first cut assumed — the type and value
     were landing at the wrong offsets, so the marshalled draw would have written garbage. Tags:
     `VT_Number=5`, `VT_String=6`, `VT_DisplayObject=0xA` (was 8). The struct moved to the always-compiled
     part of `draw_scaleform.cpp` with `static_assert`s, so the host `test_scaleform` build now verifies the
     ABI.
  3. **DISABLE_CONTROL_ACTION id list.** `runtime_start` now installs a default control-block set via
     `shvi_ps5_runtime_set_block_controls` (frontend nav/accept/cancel + aim/attack/melee). The values are
     the long-stable GTA control enum (GTA V/online), flagged for console confirmation against VI; a mod can
     override them. Only issued while the menu owns input and the handler is resolved.
  - **Build-verification set.** Every hardcoded RVA now has expected prologue bytes in
    `shvi_profile_default_checks`, run by the loader at install (logs a mismatch = "the build moved").
  - **Still TODO (needs a console):** `hud_movie_root` + `txd_store` are runtime `.bss` pointers (the HUD
    Scaleform movie is built live around RVA 0x1C8EA40 / the GFx subsystem; the movie `GFx::Movie*` is 0 in
    the static image), so `FindHudMovie` stays returning false and the CPU rasterizer remains the draw
    fallback until the pointer is walked on hardware.
  - Fixed a pre-existing break: the CMake `shvi_loader` target was missing `profile.c`/`hooks.c` (the
    payload Makefile had them), so `cmake --build` failed at link; added them.

- **Hook wiring + Scaleform backend implemented and host-tested** (2026-11-30, session 2): the in-game
  feature wiring behind `runtime/game_profile.h`. All pure logic is host-tested (`make -C platforms/ps5
  test`, 6 C/C++ suites) and everything builds for the console (payload + `trainer.elf` link clean, new
  exports in `.dynsym`). Not yet run on hardware (needs a careful console bring-up).
  1. **Game-profile resolver** (`payload/profile.c/.h`, pure): IDA-style signature match
     (`shvi_sig_*`), `game_base + RVA` fill of the profile/control page from the `game_profile.h` macros
     (`game_base` from `kernel_dynlib_mapbase_addr(pid,0)`), a build-verification pass that confirms the
     expected bytes sit at each resolved address, and a tick call-site walk (`shvi_profile_find_callsite`
     recovers a `call rel32`'s callee). `tests/ps5/profile_tests.c`.
  2. **Hooks + entry thunks**: the call-site patch builders (`shvi_callsite_call/_target` in `detour.c`,
     tested); the runtime thunks (`runtime/hooks.cpp`) — a C++ `shvi_ps5_pad_thunk` (calls the saved
     `scePadReadState`, then `shvi_ps5_runtime_pad` masks the menu's buttons) and a naked-asm
     `shvi_ps5_tick_thunk` (ticks the runtime, tail-calls the saved callee); the per-frame
     `DISABLE_CONTROL_ACTION` block (`runtime/native_call.c` + the control block in `runtime_frame`,
     tested); and the console install/uninstall (`payload/hooks.c`: GOT swap + call-site detour + control
     page, driven by the new `--run` payload mode `shvi_run.elf`). The runtime↔loader seam is one global,
     `shvi_ps5_runtime_ctrl`, pointing at the control page.
  3. **Scaleform/GFx draw backend** (`runtime/draw_scaleform.cpp`): `shvi_ps5_runtime_draw_scaleform`
     translates a `draw::Frame` into AS3 display objects (rect → `Sprite` + `graphics.drawRect`, text →
     `TextField` with styled `htmlText`) through the HUD movie's GFx API. The translation is host-tested
     with a recording backend (`tests/ps5/scaleform_tests.cpp`); the game-facing `GameGfxBackend` (the
     `GFx::Value` ABI + the profile's CreateObject/SetMember/GetMember/Invoke) is PS5-only.
  - **Still build-specific TODO** (need an IDA 9.5 session, as the header notes): `tick_callsite` (so the
    tick hook actually installs — until then `--run` leaves the runtime resident but un-ticked and says
    so), `hud_movie_root` / `txd_store` (so the Scaleform path finds a movie — `FindHudMovie` returns
    false until then, and the CPU rasterizer stays the fallback), the `GFx::Value` ABI constants, and the
    `DISABLE_CONTROL_ACTION` id list (`shvi_ps5_runtime_set_block_controls`, empty by default).
    **Update (session 3):** all but `hud_movie_root`/`txd_store` are now resolved (see the session-3 entry
    above); those two are runtime pointers that need a console to walk.

- **Mod runtime RUNNING INSIDE GTA VI, end-to-end on hardware** (2026-11-30): `shvi_mapstart.elf`
  (`-DSHVI_FORCE_MAP_IMAGE`) maps `trainer.elf` into GTA VI, runs its constructors, bootstraps the SDK
  CRT's libc, runs `shvi_ps5_runtime_start`, and the mod's plugin loads — klog from the game process:
  `[pid:129] [shvi] ScriptHook VI PS5 runtime: ABI 1.7, platform ps5` / `[shvi] mod: shvi_plugin_load
  -> 0` / `init 0, runtime_start -> 0, RESIDENT`. Game alive. Three bugs fixed to get here:
  1. **Executable mapping** (`imgmap.c`): `kernel_mprotect` (SDK `kernel_set_vmem_protection`) only
     rewrites one protection byte per *whole vm_map entry* and never splits, so flipping each segment of
     the single-`mmap` image hit the same entry and the last data-RW poke clobbered text's R-X (first
     instruction fetch faulted). Fix, matching ps5-payload-dev elfldr: exec segment → `kernel_mprotect`
     (byte-poke; the real `mprotect` syscall rejects +EXEC on anon under W^X), non-exec segments → the
     real `mprotect` syscall (new `remote_mprotect`, which splits the entry + runs `pmap_protect`). Text
     is the first PT_LOAD, so it ends isolated at R-X and is never re-coalesced. `post-protect exec seg
     0 -> readback 5` persists.
  2. **CRT libc bootstrap** (`shvi_image_crt_init`): imgmap runs init_array + the entry only, never the
     ELF `_start`, so the SDK libc's runtime-resolved `.bss` dispatch pointers (`ptr_syscall`,
     `vsnprintf`, …) stayed null and `klog_printf` null-called. Fix seeds `ptr_syscall` = `getpid + 0xa`
     (the libkernel syscall gate `__crt_syscall_init` uses; sanity-checked `0f 05`) and writes the
     `.bss` dispatch pointers directly with the payload-side `shvi_dlsym_game` resolver (the in-game
     `sys_dynlib_dlsym` syscall that `__klog_init` uses fails for `vsnprintf` inside GTA VI). CRT symbol
     addresses come from `shvi_elf_find_any_symbol` (new `.symtab` section-header parser; they are not in
     `.dynsym`).
  3. **Call stack + cleanup** (`main.c`): the start call runs on a dedicated mmap'd 256 KiB stack (the
     borrowed game thread has no deep headroom); failure-path munmaps run on the thread's scratch stack
     (`stack_top = 0`), not the call stack they free, so a failed run no longer leaks the image (which
     had exhausted the game's ~3-4 MiB mmap budget after ~3 sends). A stack-dump in `remote_call`'s fault
     path (`[rsp]` = caller return address) pinpoints null-call sites.

  Next hardware step: the hooks (tick detour → `runtime_frame`, pad GOT hook, Scaleform draw). To
  re-test the mapping run, restart GTA VI first — re-sending while the image is RESIDENT hits the
  `g_host != 0` guard (`runtime_start` → `SHVI_E_INVALID_ARG`) and leaks a second image.

- **Image analyzer + import preflight + remote mapper** (2026-11-27): the loader can now parse a mod
  ELF and map it into the game.
  - `elfmap.c/.h` (pure, host-tested): parses an ET_DYN x86-64 image into load segments, relocations
    (incl. per-reloc weak flag), exports, undefined imports and the `DT_INIT_ARRAY` constructor list.
  - `dynsym.c/.h`: `shvi_dlsym_game` resolves a symbol across the game's loaded modules.
  - **Import preflight, on hardware**: `shvi_preflight.elf` (read-only) parsed `trainer.elf` and
    resolved every import against GTA VI — **110 imports, 0 blocking unresolved, 1 weak-optional**
    (`shvi_plugin_unload`, correctly classified). This answers the open question: the full
    C++/libc/pthread runtime resolves **dynamically** against the game's modules, so no static-linking
    of the mod image is needed. Game alive before and after.
  - `imgmap.c/.h` + `inject.c` refactor (remote-call engine exposed): `shvi_map_image` remote-`mmap`s
    the span, `kernel_proc_copyin`s the segments, applies relocations at the base, and flips each
    segment to its final protection with `kernel_mprotect`.
  - **Map-image, on hardware**: `shvi_mapstart.elf` mapped the whole trainer image into GTA VI at
    `0x20015c000` with **no crash and no unresolved symbols — game alive**. The mapper (the hard part)
    is proven. Entry point was NOT yet called: `shvi_ps5_runtime_start` was absent from the mod's
    `.dynsym`, so the export lookup returned 0. Fixed in source (not yet re-verified on console):
    `ShviMod.cmake` now links mod images with `-Wl,--export-dynamic`, and `shvi_elf_find_export` bounds
    its scan by `DT_STRSZ` (the GNU layout puts `.gnu.hash` between `.dynsym` and `.dynstr`). Next
    session: rebuild `trainer.elf`, re-send, confirm the `[shvi] ... ABI ...` banner.

- **Task 1** - ps5-payload-sdk v0.50 installed in WSL; hello_world builds; SDK
  header API recorded in `SDK_NOTES.md`.
- **Task 2** - project scaffold; `tools/self2elf.py` converts the eboot fake
  SELF to a plain ELF (`work/game_prospero_master.elf`). Host tests pass.
- **Task 4 (build)** - injector payload builds clean (`payload/build/shvi_inject.elf`,
  `-Wall -Wextra`, no warnings):
  - `proc.c` / `proc_select.c` - find the game process (sysctl KERN_PROC +
    pure selection policy; 6 host unit tests pass).
  - `inject.c` - borrowed-thread remote-call engine; realizes the hello
    milestone by remote-calling the game's `open`/`write`/`close`.
  - `main.c` - entry: find game, mkdir `/data/shvi`, inject, notify.

- **Flip-buffer probe** (2026-11-27, on hardware): `shvi_probe.elf` read GTA VI's two
  3840x2160 R8G8B8A8 flip buffers. They are tiled GFX10 `SW_64K_R_X` (16 pipes,
  pipe/bank xor 0), and the renderer now draws tiled pixels
  (`SHVI_PS5_TILE_GFX10_64K_R_X`, host-tested and checked on the real dump). See
  `platforms/ps5/README.md`, "Drawing".

- **Remote-call pipeline, on hardware** (2026-11-27, via Padpilot stream + klog): the loader
  finds GTA VI, attaches, and remote-calls functions inside it, then detaches with the game still
  running (verified live on the Remote Play stream across several runs). Two findings:
  - `find_game` was ambiguous on real hardware: `SceMediaCoreServer` borrows the game's `eboot.bin`
    main-thread name, so matching comm/tdname equally found two processes and returned "not found".
    Fixed: `shvi_select_game_pid` now tries fields strongest-first (app **title id** → **comm** →
    **tdname**); comm uniquely identifies the game. `proc.c` fills the title id from
    `sceKernelGetAppInfo`. New host tests cover the exact hardware lineup.
  - The hello milestone's in-game `open("/data/shvi/hello.log")` returns -1: the game's sandbox
    filesystem namespace differs from the payload's, so that path is not writable from inside the
    game. The attach/call/restore pipeline is nonetheless proven; code mapping copies bytes with
    `kernel_proc_copyin` and does not need the game's fs access.

- **W^X code-mapping primitive, on hardware** (2026-11-27): `shvi_jit_selftest.elf` mapped an
  anonymous page in GTA VI, wrote a `mov eax,0x5176; ret` stub with `kernel_proc_copyin`, flipped it
  to R-X with `kernel_mprotect` (a kernel page-table write the W^X *syscall* check cannot veto),
  remote-called it and got `0x5176` back, then unmapped and detached — game still running. This is
  the primitive the hooks rely on. Built from `main.c` with `-DSHVI_FORCE_JIT_SELFTEST` (the ELF
  loader passes no argv).

## Done (need console verification)

- **ABI 1.12 ped_create backend for PS5 (2026-12-11, host-tested).** The portable engine and PS5 runtime now implement the ped spawn ABI, matching the Windows profile. Host tests pass; needs console run to verify wrapper bytes match and task layout (+0x12 status, +0x28 reference) holds on PS5. Owner check is still unknown: a refused creation is FAILED, and the caller retries on later ticks. All features host-tested:
  - **Engine backend:** `ScriptBackend` extended with 5 virtuals (`SupportsPedCreate`, `PedCreateStart`, `ReadCreationTask`, `TaskIsCompleted`, `OwnerTick`). `HostAbi::PedCreate` builds an `Ops` struct from the backend and calls `pedcreate::Run`. PS5 no-game default returns UNSUPPORTED.
  - **PS5 GameScripts implementation:** `PedCreateStart` calls the native-module program 0x48391B87 at offset 0x18247 with 13 args (model, x/y bits, z, heading, and sentinel flags). `ReadCreationTask` does a volatile read of the task (status byte at q[2]>>16, refs at q[5]/q[6]). `TaskIsCompleted` unsupported (Run falls back to status==5). `OwnerTick` returns OK (PS5 owner check not yet known; cache pending console walk). `SupportsPedCreate` requires all profile fields (script_call, heap enter/leave, pin, unpin, tls_cur_thread), no TICK_DECOUPLED flag, and passes a wrapper byte check (caches after first attempt).
  - **Wrapper byte check:** reads 35 bytes at program+0xE8+0x18247 and verifies readability (exact bytes not finalized; needs console). Logs on cache miss: "ped_create: start task X, initial status Y" for hardware debugging.
  - **Host tests:** `FakePedScripts` simulates a backend that finishes after N frames with a reference; ped_create succeeds, pins once, calls SET_ENTITY_VISIBLE, and unpins. Zero-reference task returns FAILED as expected. Valid only in script fiber; blocked/unsupported states handled correctly.
  - **Windows:** core_main.cpp unchanged; keeps its own Ops built from GameProfile fields (this branch adds no new Windows dependency; ped_create still works as before).

## Blocked on a console run (ask the user first)

- **Task 3** - send `hello_world.elf` to elfldr (optional now; the loader path is proven).
- **Hook install** - the hook wiring is now implemented and host-tested (see Done, 2026-11-30 session 2):
  `shvi_run.elf` (`--run`) maps the runtime, installs the pad GOT hook + tick call-site detour + control
  page, and starts the runtime. The remaining step is a careful console run (it patches game code and runs
  our bytes on a game thread). As of session 3 the tick call-site, the `GFx::Value` ABI and the
  `DISABLE_CONTROL_ACTION` id list are resolved and host-tested; only `hud_movie_root` (the HUD
  `GFx::Movie*`, a runtime pointer) still needs the console, so the Scaleform path stays inert and the CPU
  rasterizer draws until it is walked on hardware. On-hardware confirmations still pending: that the tick
  anchor + frame-count dedup ticks once per frame, that the control-id numbering matches VI, and the
  `GFx::Value` layout under a live movie.

## Deviations from the plan

- The plan's inject path (remote `mmap` RW + copy a `stub.S` + `mprotect` RX +
  run) assumes RWX anonymous memory. PS5 enforces W^X, so executable allocation
  is a JIT dance deferred to the code-mapping task. Milestone 1 instead
  remote-calls the game's own already-executable `open`/`write`/`close`, which
  exercises the same attach/run/restore pipeline. No `stub.S`.

## Direction (2026-11-29): the in-game model

The PS5 platform now targets running the menu **inside the game**: one self-contained ELF, kernel-direct
memory, three hooks (pad GOT, once-per-frame native call-site, HUD callback), and **drawing through the
game's own Scaleform HUD movie**.

The one build-specific input is the address table `platforms/ps5/runtime/game_profile.h`
(`shvi_ps5_game_profile`), passed to the runtime through a shared control page.

**Profile partly resolved (2026-11-29)** against `analysis/gta6_ps5` (the IDA 9.5 db + ELF): GFx
CreateObject/SetMember/GetMember/Invoke, DISABLE_CONTROL_ACTION, PLAYER_PED_ID (tick anchor), the pad GOT
slot, and the HUD notification methods. SetMember and Invoke are confirmed by an offline RIP-xref sweep of the
member-name strings; entries tagged [derived] in the header still need confirming at runtime. Still TODO
(data globals): `flip_hook_slot` (the draw-hook site), `hud_movie_root` and `txd_store`; these want an
IDA 9.5 session (local IDA is 9.0 and refuses the db). The CPU rasterizer (`runtime/draw.cpp`) stays as the
fallback until the Scaleform backend lands.

## Next (later plans)

- **Step 1 — single ELF**: embed the mod image into the loader so one file does everything; map the
  embedded bytes instead of `/data/shvi/mods/*.elf`. Build-only, testable now.
- **Step 2 — profile seam**: loader allocates + fills the control page; runtime reads it.
- **Steps 3–5 — hooks + Scaleform draw** (need a PS5 dump for the profile): tick-callsite detour →
  `runtime_frame`; pad GOT hook → `runtime_pad` + `DisableControls`; `runtime/draw_scaleform.cpp` + HUD tick.
- Port the signature targets and the native table against `work/game_prospero_master.elf`.
