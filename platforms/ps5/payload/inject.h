/* scripthook-vi-ps5 injector: borrowed-thread remote execution.
 *
 * The first milestone proves that we can make the GAME execute code for us. PS5
 * enforces W^X. So mapping our OWN executable bytes into the target is a JIT
 * problem, deferred to the code-mapping task. Here we instead CALL the game's
 * own already-executable functions (open/write/close) on a borrowed game
 * thread. This exercises the whole attach / save-regs / run / restore / detach
 * pipeline that the later hooks reuse.
 *
 * All functions return 0 on success and negative on failure. They never leave
 * the target stopped on the success path. They need the payload to run with
 * elevated ucred. The code handles this with the authid/caps swap, per the
 * SDK's documented privilege-swap pattern.
 */
#ifndef SHVI_PS5_INJECT_H
#define SHVI_PS5_INJECT_H

#include <sys/types.h>
#include <stdint.h>
#include <stddef.h>

#include <machine/reg.h>

/* ---- the borrowed-thread remote-call engine (reused by imgmap) ----------- *
 *
 * Attach to a game thread. Overwrite one byte at the ELF entry with int3, as a return trampoline. Then
 * drive arbitrary already-executable calls on the thread. Set rip and the args, and continue until the
 * call returns into the trampoline. Strings and structs are staged in the target's own stack scratch
 * (`scratch`, well below the saved rsp, which is writable). Every remote_begin pairs with a remote_end.
 * remote_end restores the saved registers and the trampoline byte, and it detaches. So it never leaves
 * the target stopped on the success path. */
typedef struct {
    pid_t      pid;
    struct reg saved;      /* GPRs to restore when done */
    intptr_t   bp_addr;    /* breakpoint / return trampoline (ELF entry) */
    uint8_t    bp_orig;    /* original byte at bp_addr */
    intptr_t   scratch;    /* writable staging area in the target stack */
    intptr_t   stack_top;  /* if set, remote calls run on this stack (a remote mmap) instead of the
                            * borrowed thread's, which has only a few KiB left below `scratch` */
    int        attached;
    int        bp_set;
} remote_ctx;

/* Attach and set the trampoline. Returns 0, or negative. On failure, call remote_end to clean up. */
int remote_begin(remote_ctx *c, pid_t pid);

/* Restore the registers and the trampoline byte, and detach. Safe after a partial or failed begin. */
void remote_end(remote_ctx *c);

/* Call `fn` with up to 6 integer args on the borrowed thread. Returns rax. Sets *ok (0 on failure). */
int64_t remote_call(remote_ctx *c, intptr_t fn,
                    uint64_t a0, uint64_t a1, uint64_t a2,
                    uint64_t a3, uint64_t a4, uint64_t a5, int *ok);

/* Resolve a libkernel symbol in the target (scePthreadCreate, sceKernelUsleep, ...). 0 if not found. */
intptr_t remote_resolve(pid_t pid, const char *sym);

/* Convenience: a remote mmap(NULL, len, prot, MAP_ANONYMOUS|MAP_PRIVATE, -1, 0) in the target. Returns
 * the mapping address. On failure it sets *ok = 0 and returns -1. `prot` should be RW. The code makes
 * executable pages afterwards with kernel_mprotect (W^X). */
int64_t remote_mmap(remote_ctx *c, size_t len, int prot, int *ok);

/* Map `len` bytes of SYSTEM flexible memory (sceKernelMapNamedSystemFlexibleMemory) in the target, outside the
 * game's own small budget. Sets *ok; returns the address (-1 on failure). remote_mmap / remote_mmap_hint try
 * this first and fall back to the game's mmap. */
int64_t remote_mmap_sysflex(remote_ctx *c, size_t len, int prot, int *ok);

/* Like remote_mmap, but it passes `addr` as an advisory hint (no MAP_FIXED). The kernel returns a free
 * region at or above it. It never overwrites an existing mapping. The returned address may differ from
 * `addr`, and may be far away if nothing is free near the hint. So the caller checks it and gives it back
 * if it is out of range. Use it to ask for a page near a game call-site. Returns the address, or -1 with
 * *ok = 0. */
int64_t remote_mmap_hint(remote_ctx *c, int64_t addr, size_t len, int prot, int *ok);

/* Like remote_mmap, but it places the mapping at exactly `addr` with MAP_FIXED. MAP_FIXED replaces
 * whatever occupies the range. So the caller MUST first confirm the range is unmapped. Returns `addr`, or
 * -1 with *ok = 0. */
int64_t remote_mmap_fixed(remote_ctx *c, int64_t addr, size_t len, int prot, int *ok);

/* Convenience: a remote munmap(addr, len) in the target. Use it to roll back a failed mapping. */
void remote_munmap(remote_ctx *c, int64_t addr, size_t len);

/* Find a free RW region the kernel places within `reach` bytes of `near`. It asks for a page at each of
 * several ascending address hints (plus one `near`-relative hint) with no MAP_FIXED, so it never
 * overwrites anything, and takes the first that lands in range, giving any that land too far back. This
 * lands a reach-extending trampoline within a rel32's span of a low game call-site. It does its own
 * attach/detach per hint. Returns the region address (RW, `len` bytes; the caller sets the final
 * protection), or -1 with *ok = 0 if the kernel placed none in range. Logs each attempt to klog. */
int64_t shvi_remote_mmap_near(pid_t pid, uint64_t near, uint64_t reach, size_t len, int *ok);

/* Convenience: the target calls the REAL mprotect(addr, len, prot) syscall on its own address space.
 * kernel_mprotect only rewrites a vm_map_entry's protection byte, and it never splits an entry. The real
 * syscall is different. It clips or splits the entry at [addr, addr+len) and runs pmap_protect. So a
 * per-segment protection sticks, instead of overwriting the whole mapping. The syscall rejects +EXEC on
 * anonymous memory (W^X). So this is only for the non-executable segments. Executable ones still use
 * kernel_mprotect. Returns 0 on success, or -1 on failure (a resolve/call error, or a non-zero syscall
 * return). */
int remote_mprotect(remote_ctx *c, int64_t addr, size_t len, int prot);

/* Attach to `pid`. Append `line` to `path` from inside the target, and create
 * `path` if it does not exist. Do this by remote-calling the target's libkernel
 * open/write/close. Then detach. On success, *out_fd receives the fd that the
 * target's open() returned (for the log and the notification, so repeated
 * injections are visible). */
int inject_write_line(pid_t pid, const char *path, const char *line,
                      int64_t *out_fd);

/* W^X JIT self-test. In the target, map an anonymous page. Write a tiny `return 0x5176` stub into it.
 * Change it to R-X with kernel_mprotect (a kernel page-table write, which the W^X syscall check cannot
 * veto). Remote-call it. Return its result in *out_val (expect 0x5176). This proves the code-mapping
 * primitive that the hooks rely on, and it touches no game code. Returns 0 on success, or negative on
 * error. Never leaves the target stopped on the success path. */
int inject_jit_selftest(pid_t pid, int64_t *out_val);

#endif /* SHVI_PS5_INJECT_H */
