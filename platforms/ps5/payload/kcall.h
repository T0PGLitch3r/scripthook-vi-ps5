/* kcall: the ptrace-free transport for calling functions inside the game.
 *
 * PT_ATTACH stops the whole game and is refused or unreliable on some firmware/HEN setups, so the loader
 * does not attach at all. Instead it plants a small stub in a code cave of the game's own text and points
 * the game's scePadReadState GOT slot at it. The game's input thread calls the stub every frame; the stub
 * checks a mailbox in the game's data, runs one requested call when there is one, then jumps on to the
 * real scePadReadState. All memory access goes through the kernel (shvi_target_read / write), never ptrace.
 *
 * Mailbox (0x60 bytes, in a zero run of the game's first writable region):
 *   +0x00 state   0 idle, 1 requested (loader), 2 running (stub), 3 done (stub)
 *   +0x08 fn      function to call
 *   +0x10 a0..a5  six integer arguments (+0x10 .. +0x38)
 *   +0x40 ret     rax after the call
 *   +0x48 stack   if non-zero, the call runs on this stack instead of the input thread's
 *
 * Reconstructed from the v14 loader binary (2026-12-13 v14-noptrace); the stub bytes and the mailbox layout
 * are identical, so a v15 loader drives a game exactly as v14 did. */
#ifndef SHVI_PS5_KCALL_H
#define SHVI_PS5_KCALL_H

#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Return codes of shvi_kcall_init (v14's values). */
#define SHVI_KCALL_E_NOBASE    (-1) /* the game's main module base is unknown */
#define SHVI_KCALL_E_PADSLOT   (-2) /* the scePadReadState GOT slot did not resolve (or reads 0) */
#define SHVI_KCALL_E_REGIONS   (-3) /* no executable / writable region found in the game image */
#define SHVI_KCALL_E_NOCAVE    (-4) /* no code cave or no mailbox room (the game is often still loading) */
#define SHVI_KCALL_E_WRITE     (-5) /* writing the stub or the mailbox failed */
#define SHVI_KCALL_E_READBACK  (-6) /* the stub read back different from what was written */
#define SHVI_KCALL_E_SLOT      (-7) /* pointing the pad slot at the stub failed */
#define SHVI_KCALL_E_SELFTEST  (-8) /* getpid through the stub did not return the game's pid */
#define SHVI_KCALL_E_SCRATCH   (-9) /* mapping the scratch page through the stub failed */
#define SHVI_KCALL_E_HOOKED   (-10) /* the pad slot is already redirected outside the game's code: a ScriptHook
                                     * VI from an earlier send (any loader version) still runs in this game */

/* The pad GOT slot address in the game, resolved and value-checked (0 if it does not resolve). */
uint64_t shvi_kcall_pad_slot(pid_t pid);

/* The same slot without the value check (what it holds is not compared with scePadReadState); 0 if even
 * the address does not resolve. For telling "already hooked" from "not found". */
uint64_t shvi_kcall_pad_slot_unchecked(pid_t pid);

/* Plant the stub and self-test it. 0 on success; a SHVI_KCALL_E_* code otherwise (nothing left changed). */
int shvi_kcall_init(pid_t pid);

/* Run fn(a0..a5) on the game's input thread (optionally on `stack`). Sets *ok; returns rax (-1 on failure). */
int64_t shvi_kcall(uint64_t fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                   uint64_t a5, uint64_t stack, int *ok);

/* Take the stub out again. If the pad hook has replaced the stub in the slot, pass the control page and the
 * offset of its pad_original field: that field is pointed back at the real scePadReadState instead. */
void shvi_kcall_shutdown(pid_t pid, uint64_t ctrl_addr, uint64_t pad_original_off);

int shvi_kcall_active(void);       /* 1 while the stub is planted */
int shvi_kcall_chained(void);      /* 1 when the stub chains through another payload's pad hook */

/* 1 when `fn` is a ScriptHook VI pad thunk (its control page carries SHVI_PS5_CTRL_MAGIC). */
int shvi_kcall_fn_is_shvi_pad_thunk(pid_t pid, uint64_t fn);
uint64_t shvi_kcall_scratch(void); /* a 16 KiB RW page in the game for staging (0 if none) */
uint64_t shvi_kcall_real_pad(void); /* the real scePadReadState the slot held before the stub */

#ifdef __cplusplus
}
#endif
#endif /* SHVI_PS5_KCALL_H */
