/* Install the in-game hooks. See hooks.h. This is console glue over the host-tested byte builders. */
#include "hooks.h"
#include "../runtime/mod_request.h"

#include <string.h>

#include <sys/mman.h>

#include <ps5/kernel.h>
#include <ps5/klog.h>

#include <stdlib.h>
#include <time.h>

#include "../runtime/native_call.h"
#include "detour.h"
#include "inject.h"
#include "profile.h"
#include "resolve.h"
#include "target.h"
#include "targets_ps5.h"

#define SHVI_HOOK_PAGE 0x4000ull /* one 16 KiB PS5 page holds the control page comfortably */

/* Writing into the target (shvi_target_write, target.h) adds PROT_WRITE for the poke if the page is
 * read-only — the GOT lives in RELRO data, the call-site in R-X text — and restores it after. */

/* shvi_reader over the game process: copy `n` bytes at absolute `addr` out of `pid`. ctx is &pid. */
static int
game_reader(void *ctx, uint64_t addr, void *buf, size_t n) {
    return shvi_target_read(*(pid_t *)ctx, addr, buf, n);
}

/* Give a failed allocation back (its own begin/end, used on an error path during tramp setup). */
static void
drop_page(pid_t pid, uint64_t addr, size_t len) {
    remote_ctx c;
    if (remote_begin(&c, pid) == 0) {
        remote_munmap(&c, (int64_t)addr, len);
    }
    remote_end(&c);
}

/* Place a 14-byte absolute-jump stub to `dst` on an R-X page within +/-2 GiB of `near`. Then a 5-byte
 * `call rel32` at `near` can reach the far-mapped thunk `dst` (the stub jumps the rest absolutely). The
 * mod image maps high (kernel-chosen, >2 GiB from the game's text). So the tick call-site (an E8 in the
 * game) cannot reach the thunk directly. This stub bridges the gap.
 *
 * A free page NEAR the low game text is the hard part: kernel_get_vmem_protection and a 1-byte kernel
 * read both report unmapped memory as present (proven on hardware), so they cannot locate a gap. Instead
 * shvi_remote_mmap_near (inject.h) ASKS the kernel for a page near the call-site. This then writes the
 * stub into it and flips it to R-X. Returns the stub's address (R-X), or 0 if no page landed in reach or
 * the stub write failed. */
static uint64_t
alloc_tick_tramp(pid_t pid, uint64_t near, uint64_t dst) {
    const uint64_t PAGE = SHVI_HOOK_PAGE;    /* 0x4000 */
    const uint64_t REACH = 0x78000000ull;    /* just under rel32's +/-2 GiB */
    int ok = 0;
    int64_t got = shvi_remote_mmap_near(pid, near, REACH, PAGE, &ok);
    if (!ok) {
        klog_printf("shvi: hooks: tick tramp: no page within +/-2GiB of %#llx\n", (unsigned long long)near);
        return 0;
    }
    uint8_t stub[14];
    shvi_emit_abs_jmp(stub, dst);
    if (shvi_copyin(pid, stub, (intptr_t)got, sizeof(stub)) ||
        kernel_set_vmem_protection(pid, (intptr_t)got, PAGE, PROT_READ | PROT_EXEC)) {
        klog_printf("shvi: hooks: tick tramp write/protect @%#llx failed\n", (unsigned long long)got);
        drop_page(pid, (uint64_t)got, PAGE);
        return 0;
    }
    klog_printf("shvi: hooks: tick tramp @%#llx reaches thunk %#llx (callsite %#llx)\n",
                (unsigned long long)got, (unsigned long long)dst, (unsigned long long)near);
    return (uint64_t)got;
}

uint64_t
shvi_game_base(pid_t pid) {
    intptr_t b = kernel_dynlib_mapbase_addr(pid, 0); /* handle 0 = the main executable */
    return b > 0 ? (uint64_t)b : 0;
}

/* Resolve a runtime export or log and fail. */
static uint64_t
need_export(const shvi_mapped_image *m, const shvi_elf_image *img, const uint8_t *elf, const char *name) {
    uint64_t a = shvi_image_export(m, img, elf, name);
    if (!a) {
        klog_printf("shvi: hooks: missing export %s\n", name);
    }
    return a;
}

/* ---- GPU-readable memory for the GPU overlay ------------------------------------------------------------ *
 * The GPU only sees memory mapped for it, so the overlay's textures (and their descriptors) need memory mapped
 * CPU read/write + GPU read, created inside the game on a borrowed thread. GTA VI claims all of its direct
 * memory at boot (sceKernelAllocateMainDirectMemory -> 0x80020023 EAGAIN for every type, 2026-12-02), so this
 * logs what is still available, then tries, largest block first: direct memory (sceKernelAllocateMainDirect-
 * Memory + sceKernelMapDirectMemory), then flexible memory mapped with GPU read (sceKernelMapFlexibleMemory).
 * The runtime sizes its textures to the block it gets. Sets *got_size; returns the mapping (0 on failure:
 * the runtime keeps the flip-buffer overlay). */
#define SHVI_GPU_MEM_SIZE  (0x10000ull + 2ull * 1024 * 1024 * 4) /* header page + two 1024x1024 RGBA8 */
#define SHVI_PROT_CPU_RW_GPU_R 0x13 /* SCE_KERNEL_PROT_CPU_READ | CPU_WRITE | GPU_READ */
static uint64_t
alloc_gpu_mem(pid_t pid, const uint64_t *sizes, size_t nsizes, uint64_t *got_size) {
    intptr_t alloc_fn = remote_resolve(pid, "sceKernelAllocateMainDirectMemory");
    intptr_t map_fn = remote_resolve(pid, "sceKernelMapDirectMemory");
    intptr_t release_fn = remote_resolve(pid, "sceKernelReleaseDirectMemory");
    intptr_t flex_fn = remote_resolve(pid, "sceKernelMapFlexibleMemory");
    intptr_t avail_dm_fn = remote_resolve(pid, "sceKernelAvailableDirectMemorySize");
    intptr_t dm_size_fn = remote_resolve(pid, "sceKernelGetDirectMemorySize");
    intptr_t avail_flex_fn = remote_resolve(pid, "sceKernelAvailableFlexibleMemorySize");
    *got_size = 0;
    remote_ctx c;
    memset(&c, 0, sizeof c);
    if (remote_begin(&c, pid) != 0) {
        remote_end(&c);
        klog_printf("shvi: gpu-mem: attach failed\n");
        return 0;
    }
    const intptr_t s0 = c.scratch, s1 = c.scratch + 8, s2 = c.scratch + 16;
    uint64_t zero[3] = {0, 0, 0}, v0 = 0, v1 = 0;
    int ok = 0;

    /* what is left of the game's own budget (-1: unknown) */
    uint64_t avail_flex = (uint64_t)-1;
    if (avail_flex_fn && shvi_copyin(pid, zero, s0, 8) == 0) {
        int64_t rc = remote_call(&c, avail_flex_fn, (uint64_t)s0, 0, 0, 0, 0, 0, &ok);
        shvi_copyout(pid, s0, &v0, 8);
        avail_flex = v0;
        mem_log("gpu-mem: available flexible memory %#llx (%llu KiB) before the overlay block (rc %#x)",
                (unsigned long long)v0, (unsigned long long)(v0 >> 10), (unsigned)rc);
    }
    if (avail_dm_fn && dm_size_fn && shvi_copyin(pid, zero, s0, 24) == 0) {
        uint64_t total = (uint64_t)remote_call(&c, dm_size_fn, 0, 0, 0, 0, 0, 0, &ok);
        int64_t rc = remote_call(&c, avail_dm_fn, 0, total, 0x10000, (uint64_t)s0, (uint64_t)s1, 0, &ok);
        shvi_copyout(pid, s0, &v0, 8);
        shvi_copyout(pid, s1, &v1, 8);
        klog_printf("shvi: gpu-mem: direct memory total %#llx, largest free block %#llx at %#llx (rc %#x)\n",
                    (unsigned long long)total, (unsigned long long)v1, (unsigned long long)v0, (unsigned)rc);
    }

    static const int mtypes[] = {0, 3, 10};
    uint64_t addr = 0;

    /* System flexible memory first: it does not come out of the game's ~2 MiB. */
    for (size_t si = 0; si < nsizes && !addr; ++si) {
        int sok = 0;
        int64_t a = remote_mmap_sysflex(&c, sizes[si], SHVI_PROT_CPU_RW_GPU_R, &sok);
        if (sok) {
            addr = (uint64_t)a, *got_size = sizes[si];
            mem_log("gpu-mem: took %#llx (%llu KiB) of SYSTEM flexible memory, CPU RW + GPU read, at %#llx",
                    (unsigned long long)sizes[si], (unsigned long long)(sizes[si] >> 10), (unsigned long long)a);
        }
    }

    /* Then the game's budget, never leaving it less than this free. */
    const uint64_t kReserve = 0x200000ull;
    for (size_t si = 0; si < nsizes && !addr; ++si) {
        const uint64_t size = sizes[si];
        if (avail_flex != (uint64_t)-1 && size + kReserve > avail_flex) {
            mem_log("gpu-mem: skip %#llx: would leave less than the reserve %#llx free", (unsigned long long)size,
                    (unsigned long long)kReserve);
            continue;
        }
        for (size_t i = 0; alloc_fn && map_fn && i < sizeof mtypes / sizeof mtypes[0] && !addr; ++i) {
            uint64_t phys = 0;
            if (shvi_copyin(pid, zero, s0, 16)) break;
            int64_t rc = remote_call(&c, alloc_fn, size, 0x10000, (uint64_t)mtypes[i], (uint64_t)s0, 0, 0, &ok);
            if (!ok || (int32_t)rc != 0 || shvi_copyout(pid, s0, &phys, 8)) {
                if (i == 0) klog_printf("shvi: gpu-mem: direct %#llx -> %#x\n", (unsigned long long)size, (unsigned)rc);
                continue;
            }
            rc = remote_call(&c, map_fn, (uint64_t)s1, size, SHVI_PROT_CPU_RW_GPU_R, 0, phys, 0x10000, &ok);
            uint64_t va = 0;
            if (ok && (int32_t)rc == 0 && shvi_copyout(pid, s1, &va, 8) == 0 && va) {
                addr = va, *got_size = size;
                klog_printf("shvi: gpu-mem: %#llx bytes of direct memory (type %d, phys %#llx) at %#llx\n",
                            (unsigned long long)size, mtypes[i], (unsigned long long)phys, (unsigned long long)va);
            } else {
                klog_printf("shvi: gpu-mem: map direct (type %d) -> %#x; releasing\n", mtypes[i], (unsigned)rc);
                if (release_fn) remote_call(&c, release_fn, phys, size, 0, 0, 0, 0, &ok);
            }
        }
        if (!addr && flex_fn && shvi_copyin(pid, zero, s1, 8) == 0) {
            int64_t rc = remote_call(&c, flex_fn, (uint64_t)s1, size, SHVI_PROT_CPU_RW_GPU_R, 0, 0, 0, &ok);
            uint64_t va = 0;
            if (ok && (int32_t)rc == 0 && shvi_copyout(pid, s1, &va, 8) == 0 && va) {
                addr = va, *got_size = size;
                mem_log("gpu-mem: took %#llx (%llu KiB) of flexible memory, CPU RW + GPU read, at %#llx",
                        (unsigned long long)size, (unsigned long long)(size >> 10), (unsigned long long)va);
            } else {
                klog_printf("shvi: gpu-mem: flexible %#llx (prot %#x) -> %#x\n", (unsigned long long)size,
                            SHVI_PROT_CPU_RW_GPU_R, (unsigned)rc);
            }
        }
    }
    (void)s2;
    if (avail_flex_fn && shvi_copyin(pid, zero, s0, 8) == 0) {
        remote_call(&c, avail_flex_fn, (uint64_t)s0, 0, 0, 0, 0, 0, &ok);
        shvi_copyout(pid, s0, &v0, 8);
        mem_log("gpu-mem: available flexible memory after: %#llx (%llu KiB)%s", (unsigned long long)v0,
                (unsigned long long)(v0 >> 10), addr ? "" : " (no overlay block taken)");
    }
    remote_end(&c);
    return addr;
}

/* ---- resolve the game build: natives by id and the profile targets (resolve.h) -------------------------- */

static void
resolve_log(void *ctx, const char *line) {
    (void)ctx;
    klog_printf("shvi: resolve: %s\n", line);
}

static uint64_t
mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* Bind the runtime's native table and resolve the PS5 targets into `prof`, all from the game's bytes
 * (shvi_resolve_game: hints first, then at most one pass over text). Publishes the native bindings into the
 * image: the runtime calls a native only when its row is SHVI_NATIVE_BOUND, at game_base +
 * shvi_ps5_native_off[row] (natives_ps5.h). Game code is execute-only for the in-game runtime, so this runs
 * here, over kernel reads, before any hook is active.
 * Define SHVI_RESOLVE_FORCE_PASS to run the pass even when every hint holds and cross-check the hints
 * against it: the way to exercise the build-independent path on the analysed build.
 * Non-fatal: whatever does not resolve stays off (natives return zeros, a 0 profile field skips its path). */
static void
resolve_game(pid_t pid, const shvi_mapped_image *m, const shvi_elf_image *img, const uint8_t *elf,
             uint64_t game_base, shvi_ps5_game_profile *prof) {
    uint64_t rows_a = shvi_image_export(m, img, elf, "shvi_ps5_native_rows");
    uint64_t count_a = shvi_image_export(m, img, elf, "shvi_ps5_native_count");
    uint64_t state_a = shvi_image_export(m, img, elf, "shvi_ps5_native_state");
    uint64_t off_a = shvi_image_export(m, img, elf, "shvi_ps5_native_off");
    uint32_t n = 0;
    shvi_ps5_native_row *rows = NULL;
    uint8_t *state = NULL;
    uint32_t *off = NULL;
    if (!rows_a || !count_a || !state_a || !off_a || shvi_target_read(pid, count_a, &n, sizeof n) || n == 0 ||
        n > 65536) {
        klog_printf("shvi: resolve: no native table in the image (rows %#llx count %#llx state %#llx off %#llx "
                    "n %u); natives stay unbound\n",
                    (unsigned long long)rows_a, (unsigned long long)count_a, (unsigned long long)state_a,
                    (unsigned long long)off_a, n);
        n = 0;
    } else {
        rows = malloc((size_t)n * sizeof(*rows));
        state = calloc(n, 1);
        off = calloc(n, sizeof(*off));
        if (!rows || !state || !off || shvi_target_read(pid, rows_a, rows, (size_t)n * sizeof(*rows))) {
            klog_printf("shvi: resolve: reading the native table failed; natives stay unbound\n");
            n = 0;
        }
    }

    shvi_resolve_io io;
    memset(&io, 0, sizeof io);
    io.base = game_base;
    io.text_limit = SHVI_PS5_SWEEP_LIMIT;
    io.rd = game_reader;
    io.rctx = &pid;
    io.log = resolve_log;
    io.chunk = 1u << 20;
    /* The validators' view of this process: the pad slot must hold libScePad's scePadReadState (or a lazy
     * PLT entry in our text), which pins the slot to the right import even if a caller pattern drifts. */
    shvi_ps5_target_ctx vctx;
    vctx.base = game_base;
    vctx.text_limit = SHVI_PS5_SWEEP_LIMIT;
    vctx.pad_read_state = (uint64_t)remote_resolve(pid, "scePadReadState");
    if (!vctx.pad_read_state) klog_printf("shvi: resolve: scePadReadState unresolved; pad slot not value-checked\n");
    io.vctx = &vctx;
#ifdef SHVI_RESOLVE_FORCE_PASS
    io.force_pass = 1;
#endif
    shvi_resolve_stats rs;
    uint64_t t0 = mono_ms();
    shvi_scanner *sc =
        shvi_resolve_game(rows, n, state, off, shvi_ps5_targets, shvi_ps5_target_count, &io, &rs);
    klog_printf("shvi: resolve: %llu ms%s: natives %u of %u bound (%u by hint, %u by sweep; %u absent, %u "
                "ambiguous); targets: %d deferred to the pass, %d required missing; %u hint/pass disagreements\n",
                (unsigned long long)(mono_ms() - t0), rs.walked ? " (with a pass over text)" : "",
                rs.by_hint + rs.by_sweep, n, rs.by_hint, rs.by_sweep, rs.absent, rs.ambiguous,
                rs.targets_deferred, rs.targets_missing, rs.disagree);

    shvi_ps5_targets_apply(sc, prof);
    for (int i = 0; i < shvi_ps5_target_count; ++i) {
        const shvi_scan_hit *h = shvi_scanner_find(sc, shvi_ps5_targets[i].name);
        klog_printf("shvi: resolve:   %-14s %#llx%s\n", shvi_ps5_targets[i].name,
                    (unsigned long long)(h ? h->value : 0),
                    !h ? " (unresolved)" : h->how == SHVI_SCAN_BY_HINT ? " (hint)" : h->how == SHVI_SCAN_BY_ANCHOR ? " (anchor)" : " (scan)");
    }
    shvi_scanner_free(sc);

    /* Publish: offsets first, then the verdicts (the runtime reads state, then off; an unbound row is
     * never called, and a bound row with off 0 resolves to nothing). */
    if (n && (shvi_target_write(pid, off_a, off, (size_t)n * sizeof(*off)) ||
              shvi_target_write(pid, state_a, state, n))) {
        klog_printf("shvi: resolve: writing the native bindings failed; natives stay unbound\n");
    } else if (n) {
        /* Read the published tables back: a write that lands wrong (the SDK copyin overrun clobbered 764
         * offsets this way before shvi_copyin) silently disables those natives. Count every mismatch. */
        uint32_t *chk_off = malloc((size_t)n * sizeof(*chk_off));
        uint8_t *chk_state = malloc(n);
        if (chk_off && chk_state && shvi_target_read(pid, off_a, chk_off, (size_t)n * sizeof(*chk_off)) == 0 &&
            shvi_target_read(pid, state_a, chk_state, n) == 0) {
            uint32_t bad = 0, first = 0;
            for (uint32_t i = 0; i < n; ++i) {
                if (chk_off[i] != off[i] || chk_state[i] != state[i]) {
                    if (!bad++) first = i;
                }
            }
            if (bad) {
                klog_printf("shvi: resolve: PUBLISH VERIFY FAILED: %u of %u rows differ in the image (first row %u)\n",
                            bad, n, first);
            } else {
                klog_printf("shvi: resolve: published native bindings verified (%u rows)\n", n);
            }
        } else {
            klog_printf("shvi: resolve: could not read the bindings back to verify them\n");
        }
        free(chk_off);
        free(chk_state);
    }
    free(rows);
    free(state);
    free(off);
}

/* Start the decoupled runtime thread. It is a real game thread, made by the game's own scePthreadCreate.
 * That thread's libc is fully initialized, unlike our injected image's partial CRT. The thread runs the
 * image's `entry` (shvi_ps5_runtime_thread). It runs the engine frame on a clean stack we own. So that
 * work leaves the game's hot PLAYER_PED_ID tick thread, where it crashes the game. The ScePthread handle
 * out-slot and the thread name are staged in the spare tail of the 16 KiB control page (well past the
 * struct). Returns 0, or -1. On -1 the runtime is resident but never ticked, which is non-fatal to the
 * install. */
static int
spawn_runtime_thread(pid_t pid, uint64_t ctrl_addr, uint64_t entry) {
    intptr_t create = remote_resolve(pid, "scePthreadCreate");
    if (!create) {
        klog_printf("shvi: hooks: scePthreadCreate unresolved; runtime thread not started\n");
        return -1;
    }
    uint64_t handle_addr = ctrl_addr + 0x800;  /* ScePthread* out (8 bytes) */
    uint64_t name_addr = ctrl_addr + 0x810;    /* the thread name string */
    uint64_t zero = 0;
    static const char name[] = "shvi_rt";
    if (shvi_copyin(pid, &zero, (intptr_t)handle_addr, sizeof(zero)) ||
        shvi_copyin(pid, name, (intptr_t)name_addr, sizeof(name))) {
        klog_printf("shvi: hooks: stage runtime-thread args failed\n");
        return -1;
    }
    remote_ctx c;
    if (remote_begin(&c, pid)) {
        remote_end(&c);
        klog_printf("shvi: hooks: attach for runtime-thread spawn failed\n");
        return -1;
    }
    /* Give the thread its own 256 KiB stack from system memory (the default one comes out of the game's
     * small budget): attr at ctrl+0x820, scePthreadAttrInit / Setstackaddr / Setstacksize. Any failure
     * falls back to the default attr (NULL). */
    uint64_t attr_arg = 0;
    {
        const size_t kStack = 0x40000;
        intptr_t attr_init = remote_resolve(pid, "scePthreadAttrInit");
        intptr_t set_addr = remote_resolve(pid, "scePthreadAttrSetstackaddr");
        intptr_t set_size = remote_resolve(pid, "scePthreadAttrSetstacksize");
        int sok = 0, aok = 0;
        if (attr_init && set_addr && set_size) {
            int64_t stk = remote_mmap_sysflex(&c, kStack, PROT_READ | PROT_WRITE, &sok);
            if (sok) {
                const uint64_t attr = ctrl_addr + 0x820;
                int64_t r1 = remote_call(&c, attr_init, attr, 0, 0, 0, 0, 0, &aok);
                int64_t r2 = -1, r3 = -1;
                if (aok && r1 == 0) r2 = remote_call(&c, set_addr, attr, (uint64_t)stk, 0, 0, 0, 0, &aok);
                if (aok && r2 == 0) r3 = remote_call(&c, set_size, attr, kStack, 0, 0, 0, 0, &aok);
                if (aok && r1 == 0 && r2 == 0 && r3 == 0) {
                    attr_arg = attr;
                    klog_printf("shvi: hooks: runtime thread stack: %#zx bytes of system flexible memory at %#llx\n",
                                kStack, (unsigned long long)stk);
                } else {
                    klog_printf("shvi: hooks: thread attr setup failed (%lld %lld %lld); default stack\n",
                                (long long)r1, (long long)r2, (long long)r3);
                    remote_munmap(&c, stk, kStack);
                }
            }
        }
    }
    /* int scePthreadCreate(ScePthread *thr, const ScePthreadAttr *attr, void *(*entry)(void *), void *arg,
     *                      const char *name); arg = the control page, so the thread can read usleep_fn. */
    int ok = 0;
    int64_t rc = remote_call(&c, create, handle_addr, attr_arg, entry, ctrl_addr, name_addr, 0, &ok);
    remote_end(&c);
    if (!ok || rc != 0) {
        klog_printf("shvi: hooks: scePthreadCreate -> ok %d, rc %lld\n", ok, (long long)rc);
        return -1;
    }
    uint64_t handle = 0;
    shvi_copyout(pid, (intptr_t)handle_addr, &handle, sizeof(handle));
    klog_printf("shvi: hooks: runtime thread started (entry %#llx, handle %#llx)\n",
                (unsigned long long)entry, (unsigned long long)handle);
    return 0;
}

/* Install the script_call entry detour (the tick source). script_call runs every script function and, on
 * return, leaves a game script thread idle at a clean boundary -- the right place to tick the runtime so
 * its natives run with the thread's script context (unlike the mid-native PLAYER_PED_ID anchor, which
 * destabilized the game). The detour engine steals script_call's plain prologue. Because the mod image
 * maps >2 GiB from the game text, the entry gets a 5-byte `jmp rel32` to a NEAR stub (a 14-byte abs jump
 * to the far thunk), and a trampoline runs the stolen bytes and jumps back into script_call. Both the stub
 * and the trampoline sit on one near page. The thunk calls the trampoline (the original) then ticks.
 *
 * `tramp_g` is the image's shvi_ps5_scriptcall_tramp global; it must hold the trampoline address before the
 * entry is patched. `thunk` is shvi_ps5_scriptcall_thunk. Returns 0 (installed) or -1 (non-fatal: the
 * caller keeps the PLAYER_PED_ID call-site tick instead). On any mid-step failure it frees the near page. */
/* Detour a function's entry to a far image `thunk`, keeping a trampoline that runs the original. The mod
 * image maps >2 GiB from the game text, so the entry gets a 5-byte `jmp rel32` to a NEAR stub (a 14-byte
 * abs jump to the far thunk); the trampoline runs the stolen prologue and jumps back into the function.
 * Both the stub and the trampoline sit on one near page. `tramp_g` (an image global) is set to the
 * trampoline address BEFORE the entry is patched, so the first thunk call has a valid original to run.
 * On success returns the near page (also the value for the uninstall's page field) and fills orig[5] with
 * the original entry bytes; on any failure logs with `what`, frees the page, and returns 0. */
static uint64_t
install_entry_detour(pid_t pid, uint64_t target, uint64_t thunk, uint64_t tramp_g, uint8_t orig[5],
                     const char *what) {
    if (!target) {
        klog_printf("shvi: hooks: %s address unresolved; skipped\n", what);
        return 0;
    }
    uint8_t code[SHVI_DETOUR_MAX_TRAMP];
    if (shvi_target_read(pid, target, code, sizeof(code))) {
        klog_printf("shvi: hooks: read %s prologue failed; skipped\n", what);
        return 0;
    }
    const uint64_t PAGE = SHVI_HOOK_PAGE;
    const uint64_t REACH = 0x78000000ull;
    const uint64_t STUB_OFF = 0, TRAMP_OFF = 0x40;
    int ok = 0;
    int64_t page = shvi_remote_mmap_near(pid, target, REACH, PAGE, &ok);
    if (!ok) {
        klog_printf("shvi: hooks: no near page within +/-2GiB of %s %#llx; skipped\n", what,
                    (unsigned long long)target);
        return 0;
    }
    uint64_t stub = (uint64_t)page + STUB_OFF;
    uint64_t tramp = (uint64_t)page + TRAMP_OFF;

    shvi_detour d;
    int rc = shvi_detour_build(&d, target, code, stub, tramp);
    if (rc != 0 || d.patch_len > 5) {
        klog_printf("shvi: hooks: %s detour build rc %d (patch %d); skipped\n", what, rc, d.patch_len);
        drop_page(pid, (uint64_t)page, PAGE);
        return 0;
    }
    uint8_t pagebuf[0x40 + SHVI_DETOUR_MAX_TRAMP];
    memset(pagebuf, 0xCC, sizeof(pagebuf));
    shvi_emit_abs_jmp(pagebuf + STUB_OFF, thunk);
    memcpy(pagebuf + TRAMP_OFF, d.tramp, (size_t)d.tramp_len);
    if (shvi_copyin(pid, pagebuf, (intptr_t)page, sizeof(pagebuf)) ||
        kernel_set_vmem_protection(pid, (intptr_t)page, PAGE, PROT_READ | PROT_EXEC)) {
        klog_printf("shvi: hooks: write/protect %s near page @%#llx failed; skipped\n", what,
                    (unsigned long long)page);
        drop_page(pid, (uint64_t)page, PAGE);
        return 0;
    }
    if (shvi_target_write(pid, tramp_g, &tramp, 8)) {
        klog_printf("shvi: hooks: set %s tramp global failed; skipped\n", what);
        drop_page(pid, (uint64_t)page, PAGE);
        return 0;
    }
    memcpy(orig, code, 5);
    if (shvi_target_write(pid, target, d.patch, (size_t)d.patch_len)) {
        klog_printf("shvi: hooks: patch %s entry failed; skipped\n", what);
        drop_page(pid, (uint64_t)page, PAGE);
        return 0;
    }
    klog_printf("shvi: hooks: %s detour installed: entry %#llx -> stub %#llx -> thunk %#llx, tramp %#llx\n",
                what, (unsigned long long)target, (unsigned long long)stub, (unsigned long long)thunk,
                (unsigned long long)tramp);
    return (uint64_t)page;
}

/* Install the script_call entry detour (the tick source). On return a game script thread is idle at a clean
 * boundary -- the right place to tick the runtime (unlike the mid-native PLAYER_PED_ID anchor, which
 * destabilized the game). Returns 0 (installed) or -1 (non-fatal: the caller keeps the call-site tick). */
static int
install_scriptcall_detour(pid_t pid, uint64_t sc_addr, uint64_t thunk, uint64_t tramp_g, shvi_hooks_state *st) {
    uint64_t page = install_entry_detour(pid, sc_addr, thunk, tramp_g, st->sc_orig, "script_call");
    if (!page) return -1;
    st->sc_addr = sc_addr;
    st->sc_page = page;
    st->sc_hooked = 1;
    st->installed |= SHVI_PROF_SCRIPTCALL;
    return 0;
}

/* Install the program-patcher detour (spawn support). It records each linked/re-patched program's hash ->
 * pointer, so the spawn path can find the ped/object/vehicle wrapper's program. Non-fatal: on failure the
 * spawn features stay unavailable, but the rest of the runtime is unaffected. Returns 0 or -1. */
static int
install_link_detour(pid_t pid, uint64_t link_addr, uint64_t thunk, uint64_t tramp_g, shvi_hooks_state *st) {
    uint64_t page = install_entry_detour(pid, link_addr, thunk, tramp_g, st->link_orig, "link_patch");
    if (!page) return -1;
    st->link_addr = link_addr;
    st->link_page = page;
    st->link_hooked = 1;
    return 0;
}

/* What the mod asks for (runtime/mod_request.h). Never fatal: what can't be had stays 0. */
static void
serve_mod_request(pid_t pid, const shvi_mapped_image *m, const shvi_elf_image *img, const uint8_t *elf, uint64_t game_base) {
    const uint64_t at = shvi_image_export(m, img, elf, "shvi_ps5_mod_request");
    shvi_ps5_mod_request_t q;
    if (!at || shvi_target_read(pid, at, &q, sizeof q) || q.magic != SHVI_MOD_REQUEST_MAGIC) return;
    uint64_t sizes[2];
    size_t n = 0;
    for (int i = 0; i < 2; ++i)
        if (q.want[i] && q.want[i] <= 0x800000ull) sizes[n++] = (q.want[i] + 0xFFFF) & ~0xFFFFull;
    q.mem = q.mem_size = q.unlocked = 0;
    if (n) q.mem = alloc_gpu_mem(pid, sizes, n, &q.mem_size);
    if (!q.mem) q.mem_size = 0;
    if (q.rva && q.rva < 0x10000000ull && q.len && q.len <= sizeof q.expect && (q.rva & 0x3FFF) + q.len <= 0x4000) {
        uint8_t now[sizeof q.expect];
        const uint64_t a = game_base + q.rva;
        const int prot = kernel_get_vmem_protection(pid, (intptr_t)a, q.len);
        /* data only: a page of code is never left writable */
        if (prot >= 0 && !(prot & PROT_EXEC) && shvi_target_read(pid, a, now, q.len) == 0 && memcmp(now, q.expect, q.len) == 0 &&
            ((prot & PROT_WRITE) || kernel_set_vmem_protection(pid, (intptr_t)(a & ~0x3FFFull), 0x4000, prot | PROT_WRITE) == 0)) {
            q.unlocked = 1;
        }
        klog_printf("shvi: mod request: image+%#llx prot %#x -> %s\n", (unsigned long long)q.rva, (unsigned)prot,
                    q.unlocked ? "writable" : "left as it is");
    }
    klog_printf("shvi: mod request: %#llx bytes at %#llx\n", (unsigned long long)q.mem_size, (unsigned long long)q.mem);
    shvi_target_write(pid, at, &q, sizeof q);
}

int
shvi_hooks_install(pid_t pid, const shvi_mapped_image *m, const shvi_elf_image *img, const uint8_t *elf,
                   size_t len, shvi_hooks_state *st) {
    (void)len; /* the export lookups use img and elf. len is kept for signature symmetry with imgmap */
    if (!m || !img || !elf || !st) {
        return -1;
    }
    memset(st, 0, sizeof(*st));

    uint64_t game_base = shvi_game_base(pid);
    if (!game_base) {
        klog_printf("shvi: hooks: no game base\n");
        return -2;
    }
    st->game_base = game_base;

    /* Runtime entry points + thunks (all in the image's .dynsym, exported by exports.list). */
    uint64_t rt_start = need_export(m, img, elf, "shvi_ps5_runtime_start");
    uint64_t rt_frame = need_export(m, img, elf, "shvi_ps5_runtime_frame");
    uint64_t rt_pad = need_export(m, img, elf, "shvi_ps5_runtime_pad");
    uint64_t rt_draw = need_export(m, img, elf, "shvi_ps5_runtime_draw_scaleform");
    uint64_t pad_thunk = need_export(m, img, elf, "shvi_ps5_pad_thunk");
    uint64_t tick_thunk = need_export(m, img, elf, "shvi_ps5_tick_thunk");
    uint64_t tick_callee_g = need_export(m, img, elf, "shvi_ps5_tick_callee");
    uint64_t ctrl_global = need_export(m, img, elf, "shvi_ps5_runtime_ctrl");
    uint64_t rt_thread = need_export(m, img, elf, "shvi_ps5_runtime_thread");
    uint64_t sc_thunk = need_export(m, img, elf, "shvi_ps5_scriptcall_thunk");
    uint64_t sc_tramp_g = need_export(m, img, elf, "shvi_ps5_scriptcall_tramp");
    uint64_t link_thunk = need_export(m, img, elf, "shvi_ps5_link_thunk");
    uint64_t link_tramp_g = need_export(m, img, elf, "shvi_ps5_link_tramp");
    if (!rt_start || !rt_frame || !rt_pad || !rt_draw || !pad_thunk || !tick_thunk || !tick_callee_g ||
        !ctrl_global || !rt_thread || !sc_thunk || !sc_tramp_g || !link_thunk || !link_tramp_g) {
        return -1;
    }

    /* Build the control page locally. The code ACTIVATES the hooks last (the GOT swap and the call-site
     * patch). It does this only after the control page and the runtime's ctrl global are in place.
     * Otherwise a pad read or a tick that fires mid-install would dereference a null control page.
     * Everything before the activation block only gathers state (reads, the mmap, the copyin). It is
     * harmless if a thunk is not yet reachable. */
    shvi_ps5_control_page cp;
    shvi_control_page_init(&cp, m->base, rt_start, rt_frame, rt_pad, rt_draw, game_base);

    /* Resolve this game build before anything reads the profile: bind the natives by id and fill every profile
     * field from the game's own bytes (payload/targets_ps5.c), not from RVA macros. */
    resolve_game(pid, m, img, elf, game_base, &cp.profile);

    /* The GPU overlay's texture memory (non-fatal: without it the flip-buffer overlay draws the menu). Only
     * worth it when the script-graphics list resolved. */
    if (cp.profile.gfx_list && cp.profile.gfx_list_index && cp.profile.native_lock_acquire &&
        cp.profile.native_lock_release && cp.profile.txd_lookup) {
        uint64_t got = 0;
        static const uint64_t sizes[] = {SHVI_GPU_MEM_SIZE, 0x10000ull + 2ull * 1024 * 512 * 4,
                                         0x10000ull + 2ull * 1024 * 256 * 4, 0x10000ull + 2ull * 1024 * 128 * 4};
        cp.gpu_mem = alloc_gpu_mem(pid, sizes, sizeof sizes / sizeof sizes[0], &got);
        cp.gpu_mem_size = cp.gpu_mem ? got : 0;
    }

    serve_mod_request(pid, m, img, elf, game_base);

    /* The decoupled runtime thread sleeps through the game's sceKernelUsleep between frame-signal polls. */
    cp.usleep_fn = (uint64_t)remote_resolve(pid, "sceKernelUsleep");
    if (!cp.usleep_fn) {
        klog_printf("shvi: hooks: sceKernelUsleep unresolved; runtime thread will spin\n");
    }

    /* The runtime's klog path: the `syscall` inside libkernel's getpid wrapper (getpid + 0xa), the same
     * gate the CRT uses (imgmap shvi_image_crt_init). The runtime logs through it so its logging survives
     * the frame work clobbering the image's libc dispatch pointers. Validated (bytes == 0f 05) before use. */
    {
        intptr_t getpid_a = remote_resolve(pid, "getpid");
        uint8_t ins[2] = {0, 0};
        if (getpid_a && shvi_target_read(pid, (uint64_t)getpid_a + 0xa, ins, 2) == 0 && ins[0] == 0x0f &&
            ins[1] == 0x05) {
            cp.syscall_gate = (uint64_t)getpid_a + 0xa;
        } else {
            cp.syscall_gate = 0;
            klog_printf("shvi: hooks: syscall gate (getpid+0xa) not found; runtime klog uses the SDK path\n");
        }
    }

    /* (No separate "did the game update?" check: resolve_game above read every address from this build's
     * bytes, and each path below null-checks its own field.) */

    /* ---- PAD: gather the saved original. The GOT swap comes later. ---- */
    int do_pad = 0;
    uint8_t tick_patch[5];
    st->pad_slot = cp.profile.pad_got_slot;
    if (!st->pad_slot) {
        klog_printf("shvi: hooks: pad GOT slot unresolved; PAD hook skipped\n");
    } else {
        if (shvi_copyout(pid, (intptr_t)st->pad_slot, &st->pad_original, 8)) {
            klog_printf("shvi: hooks: read pad GOT slot failed\n");
            return -4;
        }
        cp.pad_original = st->pad_original;
        cp.installed |= SHVI_PROF_PAD;
        do_pad = 1;
    }

    /* ---- TICK: gather the original callee and build the patch. The call-site write comes later. ----
     * The tick hook is OPTIONAL (hooks.h). Every failure below only skips the tick. The runtime stays
     * resident, driven by the pad hook. It does not fail the whole install. A tick failure must not take
     * the pad hook down with it. */
    int do_tick = 0;
    st->tick_callsite = cp.profile.tick_callsite;
    if (!st->tick_callsite) {
        klog_printf("shvi: hooks: tick call-site unresolved (game_profile.h TODO); runtime resident but "
                    "un-ticked\n");
    } else if (shvi_copyout(pid, (intptr_t)st->tick_callsite, st->tick_orig, 5)) {
        klog_printf("shvi: hooks: read tick call-site failed; tick skipped\n");
    } else {
        uint64_t callee = 0;
        if (shvi_callsite_target(st->tick_orig, st->tick_callsite, &callee) != 0) {
            klog_printf("shvi: hooks: tick call-site is not a `call rel32` (%02x); tick skipped\n",
                        st->tick_orig[0]);
        } else {
            /* Aim the call-site at the thunk. The image maps >2 GiB away, so a direct rel32 almost never
             * reaches. Fall back to a reach-extending stub placed within rel32 range of the call-site. */
            uint64_t reach = tick_thunk;
            if (shvi_callsite_call(tick_patch, st->tick_callsite, tick_thunk) != 0) {
                st->tick_tramp = alloc_tick_tramp(pid, st->tick_callsite, tick_thunk);
                if (st->tick_tramp && shvi_callsite_call(tick_patch, st->tick_callsite, st->tick_tramp) == 0) {
                    reach = st->tick_tramp;
                    klog_printf("shvi: hooks: tick thunk out of rel32 range; bridged via stub @%#llx\n",
                                (unsigned long long)st->tick_tramp);
                } else {
                    reach = 0;
                    klog_printf("shvi: hooks: tick thunk out of rel32 range and no near page; tick "
                                "skipped\n");
                }
            }
            if (reach) {
                cp.tick_callee = callee;
                cp.installed |= SHVI_PROF_TICK;
                do_tick = 1;
            }
        }
    }

    /* ---- allocate the control page in the game and copy it in (with pad_original / tick_callee) ---- */
    remote_ctx c;
    if (remote_begin(&c, pid)) {
        remote_end(&c);
        klog_printf("shvi: hooks: attach for ctrl mmap failed\n");
        return -3;
    }
    int ok = 0;
    int64_t ctrl = remote_mmap(&c, SHVI_HOOK_PAGE, PROT_READ | PROT_WRITE, &ok);
    remote_end(&c);
    if (!ok) {
        klog_printf("shvi: hooks: ctrl page mmap failed\n");
        return -3;
    }
    st->ctrl_addr = (uint64_t)ctrl;
    if (shvi_copyin(pid, &cp, (intptr_t)ctrl, sizeof(cp))) {
        klog_printf("shvi: hooks: copy ctrl page failed\n");
        return -4;
    }

    /* ---- publish state the thunks read, BEFORE activating them ---- */
    if (shvi_target_write(pid, ctrl_global, &st->ctrl_addr, 8)) {
        klog_printf("shvi: hooks: set runtime ctrl global failed\n");
        return -4;
    }
    if (do_tick && shvi_target_write(pid, tick_callee_g, &cp.tick_callee, 8)) { /* the thunk's tail-call target */
        klog_printf("shvi: hooks: seed tick_callee failed\n");
        return -4;
    }

    /* ---- TICK: the script_call entry detour is the primary tick source. It runs the frame on a game
     * script thread at a clean boundary, where natives have the script context they need. Install it now
     * that the control page and ctrl global are in place (the thunk reads both). On failure, fall back to
     * the PLAYER_PED_ID call-site tick (frame on the hot thread; natives still gated, but it keeps the menu
     * ticking). The two are mutually exclusive: if script_call takes, the call-site stays untouched. ---- */
    int sc_ok = install_scriptcall_detour(pid, cp.profile.script_call, sc_thunk, sc_tramp_g, st) == 0;

    /* ---- SPAWN: detour the program patcher so the runtime records linked programs (it needs the ped/
     * object/vehicle wrapper's program pointer to call it). Non-fatal: spawn features just stay off. ---- */
    install_link_detour(pid, cp.profile.script_link_patch, link_thunk, link_tramp_g, st);

    /* ---- activate: swap the GOT slot and patch the call-site, now that reads are safe ---- */
    if (do_pad) {
        st->pad_thunk = pad_thunk;
        if (shvi_target_write(pid, st->pad_slot, &pad_thunk, 8)) {
            /* Non-fatal, like TICK. A failed pad GOT swap must not take the tick and the runtime thread
             * down with it (e.g. a read-only RELRO page, or a transient at an early game stage). */
            klog_printf("shvi: hooks: write pad GOT slot failed; PAD skipped (non-fatal)\n");
            do_pad = 0;
        } else {
            st->installed |= SHVI_PROF_PAD;
        }
    }
    if (do_tick && !sc_ok) {
        if (shvi_target_write(pid, st->tick_callsite, tick_patch, 5)) {
            klog_printf("shvi: hooks: write tick call-site failed; TICK skipped (non-fatal)\n");
            do_tick = 0;
        } else {
            st->installed |= SHVI_PROF_TICK;
            st->tick_hooked = 1;
            klog_printf("shvi: hooks: script_call tick unavailable; using the PLAYER_PED_ID call-site tick\n");
        }
    }

    /* ---- start the decoupled runtime thread. With the script_call tick it runs the frame itself on the
     * game thread; the runtime thread then only composites the menu overlay (TLS-free). With the call-site
     * fallback the runtime thread runs the frame off the hot path. Non-fatal either way. ---- */
    int thread_ok = spawn_runtime_thread(pid, st->ctrl_addr, rt_thread) == 0;

    klog_printf("shvi: hooks installed: ctrl@%#llx base %#llx, PAD %s, TICK %s, RT-THREAD %s, SPAWN %s\n",
                (unsigned long long)st->ctrl_addr, (unsigned long long)game_base,
                (st->installed & SHVI_PROF_PAD) ? "on" : "off",
                st->sc_hooked ? "on(script_call)" : st->tick_hooked ? "on(callsite)" : "off(unresolved)",
                thread_ok ? "on" : "off", st->link_hooked ? "on" : "off");
    return 0;
}

void
shvi_hooks_uninstall(pid_t pid, const shvi_hooks_state *st) {
    if (!st) {
        return;
    }
    if ((st->installed & SHVI_PROF_PAD) && st->pad_slot && st->pad_original) {
        shvi_target_write(pid, st->pad_slot, &st->pad_original, 8);
    }
    if (st->tick_hooked && st->tick_callsite) {
        shvi_target_write(pid, st->tick_callsite, st->tick_orig, 5);
    }
    if (st->sc_hooked && st->sc_addr) {
        /* Restore the entry. The near page (stub + trampoline) stays mapped on purpose: a thread may still
         * be mid-call in the trampoline just as the entry is restored. One 16 KiB page is negligible. */
        shvi_target_write(pid, st->sc_addr, st->sc_orig, 5);
    }
    if (st->link_hooked && st->link_addr) {
        shvi_target_write(pid, st->link_addr, st->link_orig, 5);
    }
    /* The control page stays mapped on purpose, and so does the tick trampoline page, if the code
     * allocated one. A thunk mid-flight may still run in the trampoline or dereference the control page
     * just as the call-site is restored. One 16 KiB page per injection is negligible against the game's
     * budget. */
}
