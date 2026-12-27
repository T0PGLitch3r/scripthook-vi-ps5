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

## v15.7 changes over v15.5

There is no separate v15.6 release; its changes are in here.

- **Only GTA VI is taken.** v15.5 looked for a process called `eboot.bin`, and with the game not running it could
  attach to a system app of that name (seen with NPXS40039). The loader now looks for the title id PPSA38500, and
  otherwise only for a game with that process name, never a system app (`proc_select.c`).
- **It waits for the game.** Sent before GTA VI runs, it waits up to 5 minutes and then loads by itself.
- **It keeps trying longer** when the game is still starting and its pad slot is not ready (12 tries, was 3).
- **It says which mod it loads**, warns when `/data/shvi/mods/` holds more than one .elf, and stops with a message
  when it holds none. The same goes to `/data/shvi/loader.log`.
- **A mod can ask the loader for two things** (`runtime/mod_request.h`): up to 8 MiB of memory that the GPU can read, and
  write access to one small piece (up to 32 bytes) of the game's read-only data. The piece is opened only if it holds
  the bytes the mod expects, and never if it is code. The console sets access per 16 KiB page, so the rest of that page
  becomes writable too. A mod that does not ask gets neither, and older mods run as before.
- **A mod can hold back the pad** (`runtime/pad_filter.h`): how far the left stick leans, and buttons while it leans. The
  hold runs out by itself after a number of pad reads. This part is compiled into the mod, not into the loader.

## Tests

`platforms/ps5/tests/noptrace/run.sh` (Linux x86-64, gcc): runs the real `kcall.c` against a fake game
in the test process: an RWX text region, a data region and a pad slot called from a fake input thread.
It covers stub execution, 200 six-argument calls, calls on an own stack, both shutdown paths, the `-2`
re-send case, a missing mailbox, the int3-cave fallback, and the install-record checks (same game /
restarted / rebooted / moved base / corrupt file).
