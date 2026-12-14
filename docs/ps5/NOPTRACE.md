# The ptrace-free loader (v14 / v15)

`ScriptHookVI.elf` no longer attaches to GTA VI with ptrace. Calls into the game go through **kcall**
(`platforms/ps5/payload/kcall.c`):

1. The loader finds the game's `scePadReadState` GOT slot (the same validated `pad_got_slot` target the
   hooks use).
2. It finds a 0xA0-byte cave in the game's text (zero padding near the end of text, else int3 padding)
   and an 0x80-byte zero run in the game's first writable region for a mailbox.
3. It writes a 0x8A-byte stub into the cave and points the pad slot at it. The game's input thread calls
   the stub every frame; when the mailbox state is 1 the stub runs the requested function (up to six
   arguments, optionally on a loader-provided stack), stores rax and sets the state to 3, then jumps on
   to the real `scePadReadState`.
4. `remote_begin` / `remote_call` / `remote_end` (inject.c) use the stub whenever it is planted, so
   everything that already used them (image mapping, CRT bootstrap, the runtime start, the hooks) works
   without ptrace. `sys_ptrace` refuses `PT_ATTACH` while the stub is planted.
5. After the install, `shvi_kcall_shutdown` takes the stub out of the chain: the slot goes back to libScePad,
   or, when the pad hook has replaced the stub, the hook's saved `pad_original` (control page +0x150) is
   pointed at the real function.

Memory comes from **system flexible memory** first (`sceKernelMapNamedSystemFlexibleMemory`, named
"shvi") because GTA VI leaves only ~2 MiB of its own flexible budget free: the image, the start-call
stack, the control page, the near pages, the GPU overlay block and the runtime thread's 256 KiB stack.
Each falls back to the game's budget when the system refuses. Every `klog_printf` in the loader also
goes to `/data/shvi/loader.log`.

## v15 changes over v14

v14 was rebuilt into source from its binary for this branch; the stub bytes and mailbox layout are
identical. v15 adds:

- **Re-send detection.** A successful install writes `/data/shvi/state.bin` (pid, game base, pad slot,
  pad thunk, control page, mod name). A later send into the same game process, which still has the pad
  thunk in the slot, shows "ScriptHook VI is already running ... L1+R3 opens the mod menu" and changes
  nothing. v14 failed that send with `ptrace-free loader could not start (-2)`, because the slot then
  holds the pad thunk, which lives outside game text, so the slot no longer validates.
  A restarted game has a new pid, and a rebooted console that reuses the pid has the slot back on
  libScePad. Neither matches, so both install normally.
- **Wait while loading.** "No cave / mailbox" (-4) and "regions not found" (-3) right after the game
  starts are retried every 5 s for up to a minute instead of failing the send ("waiting for GTA VI to
  finish loading").
- **`libSceUserService.sprx`** in the loader's module list, so mods can call the user-service functions
  (the 2-player co-op mod finds controller 2 with them).
- Clearer messages for the remaining failures.

Restarting GTA VI is still needed to load a *different* mod; a PS5 reboot never is.

## v15.1 and v15.2: other hooks on the pad slot

The PoorDS4 payload (PS4 DualShock 4 support) redirects the game's `scePad*` GOT slots to its own gateway.
With PoorDS4 loaded, the pad slot already points outside game text, so v15.0 failed with `-2`.

- **v15.1** treats any slot outside game text as "already hooked" and logs the slot details on `-2`.
  That wrongly reported "already running" for PoorDS4's gateway.
- **v15.2** tells the two apart. `shvi_kcall_fn_is_shvi_pad_thunk` follows the thunk's `lea` to its
  control-page global and checks the ScriptHook control-page magic. Only ScriptHook's own thunk counts
  as "already running" (`-10`, or install-record state 2 when the thunk was replaced after install).
  Any other hook is chained: the stub is planted with the foreign target as its "real" function, so the
  game's reads still reach PoorDS4. After the install, the pad hook's `pad_original` (control page
  +0x150) is the foreign gateway, so ScriptHook's pad thunk calls through PoorDS4 to libScePad.
- "Outside text" is judged against the game's real text region, not a fixed sweep window.
- Page protection is read with a helper that treats a failed query as "not executable".

`tests/noptrace/run.sh` covers the foreign-hook chain: the game's reads keep reaching the fake gateway,
and `pad_original` ends as the gateway.

## Tests

`platforms/ps5/tests/noptrace/run.sh` (Linux x86-64, gcc): runs the real `kcall.c` against a fake game
in the test process: an RWX text region, a data region and a pad slot called from a fake input thread.
It covers stub execution, 200 six-argument calls, calls on an own stack, both shutdown paths, the `-2`
re-send case, a missing mailbox, the int3-cave fallback, and the install-record checks (same game /
restarted / rebooted / moved base / corrupt file).
