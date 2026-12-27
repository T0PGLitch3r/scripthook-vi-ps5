/* ScriptHook VI PS5 loader (shvi_loader.elf): the payload sent to the console's ELF loader.
 *
 * Milestone 1 does these steps. It finds the running GTA VI process. It makes the
 * process write a line to /data/shvi/hello.log from inside its own address space.
 * It reports the pid and the fd by an on-screen notification and the kernel log.
 * It also lists the mod images in /data/shvi/mods/ (<mod>.elf, built by
 * shvi_add_mod for ps5). The next milestone maps them into the game (W^X code
 * mapping). For now it reports them. It does not start them. Send a mod image to
 * the ELF loader on its own for a dry run outside the game. Use story mode and
 * offline only.
 *
 * Usage (argv from the ELF loader): the optional argv[1] overrides the process
 * name to match (default "eboot.bin").
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <ps5/klog.h>
#include <ps5/kernel.h>

#include "proc.h"
#include "inject.h"
#include "elfmap.h"
#include "dynsym.h"
#include "imgmap.h"
#include "hooks.h"
#include "kcall.h"
#include "state.h"
#include "notify.h"
#include "profile.h"
#include "target.h"

#define LOG_DIR  "/data/shvi"
#define LOG_PATH LOG_DIR "/hello.log"
#define MODS_DIR LOG_DIR "/mods"
#define PREFLIGHT_PATH LOG_DIR "/preflight.txt"
#define STATE_PATH LOG_DIR "/state.bin"   /* the last successful install (see install_record) */

/* Counts the <name>.elf files in MODS_DIR. Writes their names to out, comma separated. */
static int
list_mods(char *out, size_t n) {
    int count = 0;
    size_t used = 0;
    DIR *d = opendir(MODS_DIR);
    if (n) out[0] = 0;
    if (!d) return 0;
    for (struct dirent *e; (e = readdir(d)) != NULL;) {
        size_t len = strlen(e->d_name);
        if (len < 5 || strcmp(e->d_name + len - 4, ".elf") != 0) continue;
        ++count;
        if (used + len + 2 < n) {
            if (used) out[used++] = ',';
            memcpy(out + used, e->d_name, len);
            used += len;
            out[used] = 0;
        }
    }
    closedir(d);
    return count;
}

/* Writes the path of the first <name>.elf in MODS_DIR into `out`. Returns 1 if it found one. */
static int
first_mod_path(char *out, size_t n) {
    DIR *d = opendir(MODS_DIR);
    if (!d) {
        return 0;
    }
    int found = 0;
    for (struct dirent *e; (e = readdir(d)) != NULL;) {
        size_t len = strlen(e->d_name);
        if (len < 5 || strcmp(e->d_name + len - 4, ".elf") != 0) {
            continue;
        }
        snprintf(out, n, "%s/%s", MODS_DIR, e->d_name);
        found = 1;
        break;
    }
    closedir(d);
    return found;
}

/* Reads a whole file into a malloc'd buffer. Returns the buffer and sets *len. The caller frees the buffer. Returns NULL on failure. */
static uint8_t *
read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) {
        fclose(f);
        return NULL;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (rd != (size_t)sz) {
        free(buf);
        return NULL;
    }
    *len = (size_t)sz;
    return buf;
}

/* Read-only import preflight. It parses the first mod image. It proves that every undefined import the
 * image references resolves against the game's loaded modules. It does NOT map anything. It does NOT run
 * any code. It writes the full list to PREFLIGHT_PATH (each import's resolved address or UNRESOLVED). The
 * user reads the list over FTP. The loader has fs access there, but the game does not. Returns 0 if all
 * imports resolve. */
static int
run_preflight(pid_t pid) {
    char modpath[256];
    if (!first_mod_path(modpath, sizeof(modpath))) {
        shvi_notify("shvi: preflight: no mod image in %s", MODS_DIR);
        return 2;
    }

    size_t len = 0;
    uint8_t *elf = read_file(modpath, &len);
    if (!elf) {
        shvi_notify("shvi: preflight: cannot read %s", modpath);
        return 3;
    }

    shvi_elf_image img;
    int pr = shvi_elf_parse(elf, len, &img);
    if (pr != 0) {
        shvi_notify("shvi: preflight: %s is not a mappable mod image (parse %d)", modpath, pr);
        free(elf);
        return 4;
    }

    /* Walk the relocations. Collect each DISTINCT undefined import with its weak flag. A WEAK undefined
     * symbol can resolve to 0 (e.g. the optional shvi_plugin_unload callback). So the code reports it,
     * but it never counts as a blocking failure. Only a non-weak unresolved import blocks the mapping. */
    enum { MAXIMP = 256 };
    static const char *names[MAXIMP];
    static int weak[MAXIMP];
    int nimp = 0;
    int total = shvi_elf_reloc_count(&img);
    for (int i = 0; i < total; i++) {
        shvi_elf_reloc r;
        if (shvi_elf_reloc_at(&img, elf, i, &r) != 0 || !r.name) {
            continue;
        }
        int seen = 0;
        for (int k = 0; k < nimp; k++) {
            if (strcmp(names[k], r.name) == 0) {
                seen = 1;
                break;
            }
        }
        if (seen || nimp >= MAXIMP) {
            continue;
        }
        names[nimp] = r.name;
        weak[nimp] = r.weak;
        ++nimp;
    }

    FILE *rep = fopen(PREFLIGHT_PATH, "w");
    if (rep) {
        fprintf(rep, "preflight for %s\n%d distinct imports\n\n", modpath, nimp);
    }

    int unresolved = 0;   /* blocking (non-weak) only */
    int weak_missing = 0; /* weak + unresolved: optional, resolves to 0 */
    for (int i = 0; i < nimp; i++) {
        intptr_t a = shvi_dlsym_game(pid, names[i]);
        const char *tag;
        if (a) {
            tag = "OK  ";
        } else if (weak[i]) {
            tag = "WEAK";
            ++weak_missing;
        } else {
            tag = "UNRESOLVED";
            ++unresolved;
            klog_printf("shvi: preflight UNRESOLVED %s\n", names[i]);
        }
        if (rep) {
            if (a) {
                fprintf(rep, "  OK          %p  %s\n", (void *)a, names[i]);
            } else {
                fprintf(rep, "  %-10s            %s\n", tag, names[i]);
            }
        }
    }
    if (rep) {
        fprintf(rep, "\n%d imports, %d blocking unresolved, %d weak-optional (->0)\n",
                nimp, unresolved, weak_missing);
        fclose(rep);
    }
    free(elf);

    shvi_notify("shvi: preflight %d imports, %d unresolved, %d weak-optional (%s)", nimp, unresolved,
           weak_missing, unresolved ? "STOP, see preflight.txt" : "clean");
    return unresolved ? 5 : 0;
}

/* Logs how much of the game's own flexible-memory budget is left, at a named point of the install. */
static void
shvi_log_flex(pid_t pid, const char *when) {
    intptr_t fn = remote_resolve(pid, "sceKernelAvailableFlexibleMemorySize");
    if (!fn) {
        mem_log("mem: %s: sceKernelAvailableFlexibleMemorySize unresolved", when);
        return;
    }
    remote_ctx c;
    if (remote_begin(&c, pid)) {
        remote_end(&c);
        mem_log("mem: %s: attach failed", when);
        return;
    }
    uint64_t zero = 0, avail = 0;
    if (!shvi_copyin(pid, &zero, c.scratch, 8)) {
        int ok = 0;
        int rc = (int)remote_call(&c, fn, (uint64_t)c.scratch, 0, 0, 0, 0, 0, &ok);
        shvi_copyout(pid, c.scratch, &avail, 8);
        mem_log("mem: %-28s game flexible memory free %llu KiB (rc %#x)", when, (unsigned long long)(avail >> 10),
                (unsigned)rc);
    }
    remote_end(&c);
}

/* Map the first mod image into the game. Run its C++ static constructors (DT_INIT_ARRAY). Then call
 * shvi_ps5_runtime_start from inside the game. The image stays resident, and we detach. The runtime's own
 * klog banner proves its code ran inside GTA VI.
 *
 * With `install_hooks`, the code installs the in-game hooks after the runtime has started (the pad GOT
 * swap, the tick call-site detour) and the control page (platforms/ps5/payload/hooks.c). The game then
 * drives the mapped runtime instead of leaving it idle. The install happens AFTER the start call and the
 * detach. So the host exists before any thunk can fire. So the install's own attach does not nest inside
 * ours. */
static int
run_map_image(pid_t pid, int install_hooks, shvi_hooks_state *hk_out) {
    char modpath[256];
    if (!first_mod_path(modpath, sizeof(modpath))) {
        shvi_notify("shvi: map-image: no mod image in %s", MODS_DIR);
        return 2;
    }
    size_t len = 0;
    uint8_t *elf = read_file(modpath, &len);
    if (!elf) {
        shvi_notify("shvi: map-image: cannot read %s", modpath);
        return 3;
    }
    shvi_elf_image img;
    if (shvi_elf_parse(elf, len, &img) != 0) {
        shvi_notify("shvi: map-image: %s is not a mappable image", modpath);
        free(elf);
        return 4;
    }

    shvi_log_flex(pid, "before mapping the mod");
    shvi_mapped_image m;
    int rc = shvi_map_image(pid, elf, len, &m);
    shvi_log_flex(pid, "after mapping the mod");
    if (rc != 0) {
        shvi_notify("shvi: map-image failed (rc %d, %d unresolved)", rc, m.nunresolved);
        free(elf);
        return 5;
    }

    uintptr_t start = shvi_image_export(&m, &img, elf, "shvi_ps5_runtime_start");
    if (!start) {
        shvi_notify("shvi: mapped at %#lx but no shvi_ps5_runtime_start export", (unsigned long)m.base);
        free(elf);
        return 6;
    }

    /* Run constructors + the runtime entry on one borrowed thread. */
    remote_ctx c;
    if (remote_begin(&c, pid)) {
        remote_end(&c);
        shvi_notify("shvi: map-image: attach for start failed");
        free(elf);
        return 7;
    }
    /* The constructors and shvi_ps5_runtime_start (host init, plugin load, the mod's setup) need far more
     * stack than the few KiB of scratch below the borrowed thread's saved rsp. The borrowed thread does
     * NOT have megabytes of spare stack below the capture point. Hardware proved this (2026-11-30): the
     * call at c.scratch - 0x20000 faulted on the first constructor's opening `push %rbp` (sig 11, rip at
     * the push, rsp == c.scratch - 0x20000, that is past the mapped stack). So give the call its own
     * mmap'd 256 KiB stack. GTA VI has only ~3-4 MiB of mmap budget free. So the code unmaps this stack
     * once the synchronous call returns. It also unmaps the image if the run failed. */
    const size_t kCallStack = 256u << 10;
    int sok = 0;
    int64_t stk = remote_mmap(&c, kCallStack, PROT_READ | PROT_WRITE, &sok);
    if (!sok) {
        remote_munmap(&c, (int64_t)m.base, m.span);
        remote_end(&c);
        shvi_notify("shvi: map-image: no stack for the start call");
        free(elf);
        return 8;
    }
    c.stack_top = (intptr_t)(stk + (int64_t)kCallStack - 64);

    /* This path never runs the ELF entry point (_start) that would initialize the SDK CRT's libc
     * dispatch. So bootstrap it here (seed ptr_syscall and the .bss libc dispatch pointers). Without this,
     * the first libc call inside a constructor or runtime_start faults through a null .bss pointer. */
    int crc = shvi_image_crt_init(pid, &m, elf, len, &c);
    if (crc != 0) {
        c.stack_top = 0; /* unmap off the scratch stack, not the call stack being freed (see below) */
        remote_munmap(&c, (int64_t)m.base, m.span);
        remote_munmap(&c, stk, kCallStack);
        remote_end(&c);
        shvi_notify("shvi: map-image: CRT libc bootstrap failed (%d)", crc);
        free(elf);
        return 9;
    }

    int irc = shvi_image_run_init(&c, &m, &img);
    int64_t rc_start = -1;
    int start_ok = 0;
    if (irc == 0) {
        /* A zeroed shvi_ps5_runtime_config (NULL paths keep the defaults, to_stdout = 0). It is staged at
         * c.scratch (the borrowed thread's own scratch), independent of the mmap'd call stack above. */
        uint8_t cfg[32];
        memset(cfg, 0, sizeof(cfg));
        if (!shvi_copyin(pid, cfg, (intptr_t)c.scratch, sizeof(cfg))) {
            rc_start = remote_call(&c, (intptr_t)start, (uint64_t)c.scratch, 0, 0, 0, 0, 0, &start_ok);
            if (!start_ok) {
                rc_start = -999;
            }
        }
    }

    /* The synchronous call has returned. So nothing references the call stack any more. Reclaim its
     * 256 KiB. Keep the image resident only when the runtime actually started. Otherwise unmap the whole
     * span (we are still attached). Then a failed run does not leak ~1 MiB of the game's scarce mmap
     * budget. Repeated debug sends would otherwise exhaust it, and even the image mmap would start to
     * fail.
     *
     * Run these munmaps on the borrowed thread's OWN scratch stack, not the mmap'd call stack. If munmap
     * frees stk while a remote_call uses it as its stack, the call faults on the callee's return (the call
     * pushes the int3 trampoline onto stk, and munmap then frees it). The image munmap after it would
     * never run, and the image would leak. A cleared stack_top makes remote_call fall back to
     * c.scratch - 0x200. */
    c.stack_top = 0;
    if (!start_ok) {
        remote_munmap(&c, (int64_t)m.base, m.span);
    }
    remote_munmap(&c, stk, kCallStack);
    remote_end(&c);
    shvi_log_flex(pid, "after the mod started");

    /* Install the in-game hooks now that the runtime is up and we have detached (hooks.c re-attaches for
     * its own control-page mmap). Only when the runtime actually started; a failed start left nothing to
     * drive. */
    shvi_hooks_state hk;
    int hrc = 0;
    memset(&hk, 0, sizeof(hk));
    if (install_hooks && start_ok) {
        hrc = shvi_hooks_install(pid, &m, &img, elf, len, &hk);
        shvi_log_flex(pid, "after the hooks");
        if (hrc == 0 && (hk.installed & SHVI_PROF_PAD) && hk.pad_thunk) {
            shvi_install_record_write(pid, STATE_PATH, &hk, &m, modpath);
        }
    }
    if (hk_out) *hk_out = hk;
    free(elf);

    if (install_hooks) {
        shvi_notify("shvi: mapped %#lx, start -> %lld, %s; hooks rc %d, PAD %s TICK %s, ctrl@%#llx",
               (unsigned long)m.base, (long long)rc_start, start_ok ? "RESIDENT" : "unmapped",
               hrc, (hk.installed & SHVI_PROF_PAD) ? "on" : "off", hk.tick_hooked ? "on" : "off",
               (unsigned long long)hk.ctrl_addr);
    } else {
        shvi_notify("shvi: image mapped at %#lx, init %d, runtime_start -> %lld, %s (game alive?)",
               (unsigned long)m.base, irc, (long long)rc_start,
               start_ok ? "RESIDENT" : "unmapped (failed)");
    }
    /* 10 means the constructors or runtime_start faulted on the borrowed thread. The image was unmapped,
     * so a retry is clean. The fault is intermittent. During an early cutscene, the hijacked game thread's
     * state can make the first init_array call fault on its opening instruction, while an immediate re-map
     * runs through. So the dispatch retries on 10. Any other non-zero is a hard error that a retry does
     * not fix. */
    return start_ok ? 0 : 10;
}

/* Map and (optionally) hook. Retry the borrowed-thread start a few times if it faults (code 10). Each
 * run_map_image attempt cleans up its own mapping on failure. So a retry starts from a clean slate. */
static int
run_map_image_retry(pid_t pid, int install_hooks, shvi_hooks_state *hk_out) {
    int rc = 10;
    for (int attempt = 1; attempt <= 3 && rc == 10; ++attempt) {
        if (attempt > 1) {
            shvi_notify("shvi: start faulted on the borrowed thread; retry %d/3", attempt);
        }
        rc = run_map_image(pid, install_hooks, hk_out);
    }
    return rc;
}

/* GTA VI runs in a sandbox whose root is /mnt/sandbox/<title>_000: /data is not in it, so a mod's files (ViceMenu's
 * settings and previews) and the runtime's own log can't be reached from inside the game. Mount the real /data at
 * <sandbox>/data (nullfs, as homebrew tools do), so the game sees /data as the loader does. Read-only checks first;
 * an existing mount is left as it is. Returns 1 when /data is visible in the game's sandbox. */
int sceKernelGetAppInfo(pid_t pid, void *info);
#include <unistd.h>  /* syscall */
struct shvi_iov { const void *base; size_t len; };
static int
mount_data_into_game(pid_t pid) {
    struct { uint32_t app_id; uint64_t unk; char title_id[14]; char pad[0x3c]; } ai;
    memset(&ai, 0, sizeof(ai));
    if (sceKernelGetAppInfo(pid, &ai) != 0 || !ai.title_id[0]) {
        klog_printf("shvi: data mount: no title id for pid %d\n", (int)pid);
        return 0;
    }
    ai.title_id[sizeof(ai.title_id) - 1] = '\0';
    char root[128], point[160], probe[192];
    snprintf(root, sizeof(root), "/mnt/sandbox/%s_000", ai.title_id);
    DIR *d = opendir(root);
    if (!d) {
        klog_printf("shvi: data mount: %s not found (errno %d)\n", root, errno);
        return 0;
    }
    closedir(d);
    snprintf(point, sizeof(point), "%s/data", root);
    snprintf(probe, sizeof(probe), "%s/shvi", point);
    if ((d = opendir(probe)) != NULL) {  /* /data/shvi already shows there: mounted before */
        closedir(d);
        klog_printf("shvi: data mount: /data is already visible in %s\n", root);
        return 1;
    }
    mkdir(point, 0777);
    struct shvi_iov iov[] = {
        {"fstype", 7}, {"nullfs", 7}, {"fspath", 7}, {point, strlen(point) + 1}, {"target", 7}, {"/data", 6},
    };
    const long r = (long)syscall(378 /* nmount */, iov, 6, 0);
    const int err = errno;
    if ((d = opendir(probe)) != NULL) {
        closedir(d);
        klog_printf("shvi: data mount: /data mounted at %s; the game can read and write /data now\n", point);
        return 1;
    }
    klog_printf("shvi: data mount: nmount %s -> %ld (errno %d); mods in the game can't reach /data\n", point, r, err);
    return 0;
}

/* The runtime runs inside GTA VI, whose sandbox cannot create /data/shvi/shvi.log, so its lines go to the kernel
 * log as "[shvi] ...". After a successful load the loader stays in the background and copies those lines to
 * /data/shvi/shvi.log (flushed per line) until the game exits. If something else already reads /dev/klog (a klog
 * server payload), the lines stay in the kernel log and the loader says so. */
static void
relay_runtime_log(pid_t pid) {
    int kfd = open("/dev/klog", O_RDONLY);
    if (kfd < 0) {
        klog_printf("shvi: log relay: cannot open /dev/klog (errno %d; a klog server may hold it); the runtime's "
                    "lines stay in the kernel log\n", errno);
        return;
    }
    FILE *out = fopen(LOG_DIR "/shvi.log", "a");
    if (!out) {
        klog_printf("shvi: log relay: cannot open %s/shvi.log (errno %d)\n", LOG_DIR, errno);
        close(kfd);
        return;
    }
    fprintf(out, "==== runtime log (loader %s), game pid %d, time %lld ====\n", SHVI_LOADER_VERSION, (int)pid,
            (long long)time(NULL));
    fflush(out);
    klog_printf("shvi: log relay: copying the runtime's [shvi] lines to %s/shvi.log until the game exits\n", LOG_DIR);
    char buf[2048], line[1024];
    size_t len = 0;
    while (kill(pid, 0) == 0) {
        ssize_t n = read(kfd, buf, sizeof buf);
        if (n <= 0) {
            usleep(100u * 1000u);
            continue;
        }
        for (ssize_t i = 0; i < n; ++i) {
            const char c = buf[i];
            if (c != '\n' && len < sizeof line - 1) {
                line[len++] = c;
                continue;
            }
            if (c != '\n') continue;  /* overlong line: keep its start, drop the rest */
            line[len] = '\0';
            const char *at = strstr(line, "[shvi] ");
            if (at) {
                fputs(at + 7, out);
                fputc('\n', out);
                fflush(out);
            }
            len = 0;
        }
    }
    fprintf(out, "==== game pid %d exited ====\n", (int)pid);
    fclose(out);
    close(kfd);
}

/* The player's path (ScriptHookVI.elf): no ptrace. Plant the kcall stub, map + start + hook, take the stub
 * out again. A second send into a game that already runs the hooks only says so: it changes nothing. */
static int
run_noptrace(pid_t pid) {
    shvi_install_record rec;
    const int live = shvi_install_record_live(pid, STATE_PATH, &rec);
    if (live == 1) {
        klog_printf("shvi: already running in this game (pid %d, %s, ctrl %#llx); nothing to do\n", pid, rec.mod,
                    (unsigned long long)rec.ctrl_addr);
        shvi_notify("ScriptHook VI is already running (%s). L1+R3 opens the mod menu. "
                    "To load a different mod, restart GTA VI - no PS5 reboot needed.", rec.mod);
        return 0;
    }
    if (live == 2) {
        klog_printf("shvi: already running in this game (pid %d, %s) but its pad hook was replaced since\n", pid,
                    rec.mod);
        shvi_notify("ScriptHook VI is already running (%s), but a payload sent after it (PoorDS4?) took over the "
                    "controller hook, so L1+R3 may not work. Restart GTA VI and send PoorDS4 BEFORE ScriptHook VI.",
                    rec.mod);
        return 0;
    }

    {
        char mods[512], first[256];
        const int n = list_mods(mods, sizeof mods);
        const int have = first_mod_path(first, sizeof first);
        klog_printf("shvi: game pid %d; mods folder: %d .elf (%s); loading %s\n", (int)pid, n, n ? mods : "-", have ? first : "nothing");
        if (!have) {
            shvi_notify("ScriptHook VI: no mod .elf in %s; nothing was loaded.", MODS_DIR);
            return 5;
        }
        const char *file = strrchr(first, '/');
        file = file ? file + 1 : first;
        if (n > 1) shvi_notify("ScriptHook VI: %d mods in the folder, only one can run: %s. Move the others out.", n, file);
        else shvi_notify("ScriptHook VI: loading %s", file);
    }

    const int dataMounted = mount_data_into_game(pid);

    /* Plant the stub. Right after the game starts its image may not be fully laid out yet (no cave /
     * regions), so wait for it rather than failing the send. */
    int krc = 0;
    for (int attempt = 1; attempt <= 12; ++attempt) {
        krc = shvi_kcall_init(pid);
        if (krc == 0) break;
        const int loading = krc == SHVI_KCALL_E_NOCAVE || krc == SHVI_KCALL_E_REGIONS;
        const int maybe_loading = krc == SHVI_KCALL_E_PADSLOT && attempt < 12;
        if (!loading && !maybe_loading) break;
        if (attempt == 1) shvi_notify("ScriptHook VI: waiting for GTA VI to finish loading...");
        usleep(5u * 1000u * 1000u);
    }
    if (krc == SHVI_KCALL_E_HOOKED) {
        shvi_notify("ScriptHook VI is already running in this game (sent earlier, possibly by v14). L1+R3 opens "
                    "the mod menu. To load again, fully close GTA VI (Options > Close Game) and start it again.");
        return 0;
    }
    if (krc == SHVI_KCALL_E_PADSLOT) {
        shvi_notify("shvi: controller hook point not found (-2); nothing was changed. If ScriptHook VI was already "
                    "sent in this game session it is still running (L1+R3). Otherwise restart GTA VI.");
        return 4;
    }
    if (krc != 0) {
        shvi_notify("shvi: ptrace-free loader could not start (%d); nothing was changed. Load into story mode "
                    "and send again.", krc);
        return 4;
    }

    if (shvi_kcall_chained()) {
        shvi_notify("ScriptHook VI: another controller payload (PoorDS4?) is active; loading on top of it");
    }
    shvi_hooks_state hk;
    memset(&hk, 0, sizeof hk);
    int rc = run_map_image_retry(pid, 1, &hk);
    if (shvi_kcall_active()) {
        shvi_kcall_shutdown(pid, hk.ctrl_addr, offsetof(shvi_ps5_control_page, pad_original));
    }
    if (rc == 0 && !dataMounted) relay_runtime_log(pid);  /* mounted: the runtime writes shvi.log itself */
    return rc;
}

/* Read-only reconnaissance for the tick trampoline. It answers two questions. Where does the kernel place
 * a hinted page relative to the game's low call-site? What does the address space look like? It maps
 * nothing resident. It calls no game code. It only attaches, mmaps scratch pages (freed at once), and
 * reads single bytes. So it is safe to run many times against a live game, even an already-injected one,
 * and it leaves no state behind. */
static int
run_probe_tramp(pid_t pid) {
    const uint64_t PAGE = 0x4000ull;
    const uint64_t REACH = 0x78000000ull;
    uint64_t base = shvi_game_base(pid);
    if (!base) {
        shvi_notify("shvi: probe: no game base");
        return 1;
    }
    uint64_t callsite = base + SHVI_PS5_RVA_TICK_ANCHOR + 0x2B; /* the resolved tick call-site */
    klog_printf("shvi: probe: game_base %#llx, tick callsite %#llx\n",
                (unsigned long long)base, (unsigned long long)callsite);

    /* 1) Layout and copyout-reliability sweep. Can a 1-byte kernel read tell mapped from unmapped? */
    static const uint64_t marks[] = {
        0x10000ull, 0x400000ull, 0x4000000ull, 0x10000000ull, 0x40000000ull, 0x80000000ull,
        0x100000000ull, 0x180000000ull, 0x200000000ull, 0x200100000ull, 0x208000000ull, 0x400000000ull,
    };
    for (size_t i = 0; i < sizeof(marks) / sizeof(marks[0]); ++i) {
        uint8_t b = 0;
        int rc = shvi_copyout(pid, (intptr_t)marks[i], &b, 1);
        klog_printf("shvi: probe: read %#llx -> %s\n", (unsigned long long)marks[i],
                    rc ? "UNMAPPED" : "mapped");
    }

    /* 2) Hint sweep. Ask the kernel for a free page at or above each hint. Log where it lands. */
    const uint64_t below2 = callsite > 0x40000000ull ? (callsite - 0x40000000ull) & ~(PAGE - 1) : PAGE;
    const uint64_t below1 = callsite > 0x04000000ull ? (callsite - 0x04000000ull) & ~(PAGE - 1) : PAGE;
    uint64_t hints[] = {
        below2, below1, (callsite + 0x01000000ull) & ~(PAGE - 1),
        0x10000000ull, 0x30000000ull, 0x50000000ull, 0x70000000ull, 0x100000000ull,
    };
    for (size_t i = 0; i < sizeof(hints) / sizeof(hints[0]); ++i) {
        remote_ctx c;
        if (remote_begin(&c, pid)) {
            remote_end(&c);
            continue;
        }
        int ok = 0;
        int64_t got = remote_mmap_hint(&c, (int64_t)hints[i], PAGE, PROT_READ | PROT_WRITE, &ok);
        if (ok) {
            uint64_t d = (uint64_t)got > callsite ? (uint64_t)got - callsite : callsite - (uint64_t)got;
            klog_printf("shvi: probe: hint %#llx -> %#llx (dist %#llx, %s)\n", (unsigned long long)hints[i],
                        (unsigned long long)got, (unsigned long long)d, d < REACH ? "IN RANGE" : "too far");
            remote_munmap(&c, got, PAGE);
        } else {
            klog_printf("shvi: probe: hint %#llx -> mmap failed\n", (unsigned long long)hints[i]);
        }
        remote_end(&c);
    }
    shvi_notify("shvi: probe-tramp done (see klog)");
    return 0;
}

int
main(int argc, char *argv[]) {
    shvi_filelog_banner();
    shvi_notify("ScriptHookVI v15.7 (no ptrace) started");
    /* argv[1] may be a mode flag (--jit-selftest), else the process-name override. */
    const char *mode = NULL;
    int ai = 1;
    if (argc >= 2 && argv[1] && argv[1][0] == '-' && argv[1][1] == '-') {
        mode = argv[1];
        ai = 2;
    }
    const char *name = (argc > ai && argv[ai] && argv[ai][0]) ? argv[ai] : "eboot.bin";

    /* The ELF loader this payload is sent to (and Padpilot) streams the ELF with no argv. So the mode flag
     * above is unreachable that way. Build with -DSHVI_FORCE_JIT_SELFTEST for an image that always runs
     * the W^X self-test (shvi_jit_selftest.elf). */
#ifdef SHVI_FORCE_JIT_SELFTEST
    mode = "--jit-selftest";
#endif
#ifdef SHVI_FORCE_PREFLIGHT
    mode = "--preflight";
#endif
#ifdef SHVI_FORCE_MAP_IMAGE
    mode = "--map-image";
#endif
#ifdef SHVI_FORCE_RUN
    mode = "--run";
#endif
#ifdef SHVI_FORCE_PROBETRAMP
    mode = "--probe-tramp";
#endif

    pid_t pid = find_game(name);
    if (pid < 0 && mode && !strcmp(mode, "--run")) {
        klog_printf("shvi: GTA VI is not running yet; waiting up to 5 minutes for it\n");
        shvi_notify("ScriptHook VI: GTA VI is not running. Start it now; the mod loads by itself.");
        for (int i = 0; i < 150 && pid < 0; ++i) {
            usleep(2u * 1000u * 1000u);
            pid = find_game(name);
        }
        if (pid >= 0) {
            klog_printf("shvi: GTA VI has started (pid %d)\n", (int)pid);
            usleep(10u * 1000u * 1000u);  /* let it lay out its image and modules */
        }
    }
    if (pid < 0) {
        klog_printf("shvi: GTA VI was not found; nothing was loaded\n");
        shvi_notify("ScriptHook VI: GTA VI was not found. Start the game, then send this again.");
        return 1;
    }

    if (mode && !strcmp(mode, "--preflight")) {
        /* Read-only: prove the mod image's imports resolve against the game before any mapping. */
        return run_preflight(pid);
    }

    if (mode && !strcmp(mode, "--probe-tramp")) {
        /* Read-only: where can a tick trampoline land relative to the game's call-site? Leaves no state. */
        return run_probe_tramp(pid);
    }

    if (mode && !strcmp(mode, "--map-image")) {
        /* Map the mod image and run shvi_ps5_runtime_start inside the game (no hooks). */
        return run_map_image_retry(pid, 0, NULL);
    }

    if (mode && !strcmp(mode, "--run")) {
        /* Map and start the runtime. Also install the in-game hooks (pad, tick) and the control page. The
         * game then drives the menu. Ptrace-free (kcall) unless built with SHVI_PTRACE_RUN. */
#ifdef SHVI_PTRACE_RUN
        return run_map_image_retry(pid, 1, NULL);
#else
        return run_noptrace(pid);
#endif
    }

    if (mode && !strcmp(mode, "--jit-selftest")) {
        /* Prove the W^X code-mapping primitive in the game, touching no game code. */
        int64_t val = 0;
        int rc = inject_jit_selftest(pid, &val);
        if (rc)
            shvi_notify("shvi: jit selftest failed (pid %d, rc %d)", pid, rc);
        else
            shvi_notify("shvi: jit selftest OK, stub returned %#llx (expect 0x5176), game alive",
                   (long long)(unsigned long long)val);
        return rc ? 3 : 0;
    }

    /* The payload creates the directory (it has fs access). The target only
     * opens the file. */
    mkdir("/data", 0777);
    if (mkdir(LOG_DIR, 0777) && errno != EEXIST) {
        shvi_notify("shvi: cannot create %s (errno %d)", LOG_DIR, errno);
        return 2;
    }

    char line[160];
    snprintf(line, sizeof(line), "hello from inside GTA VI pid=%d\n", pid);

    int64_t fd = -1;
    int rc = inject_write_line(pid, LOG_PATH, line, &fd);
    if (rc) {
        shvi_notify("shvi: injection failed (pid %d, rc %d)", pid, rc);
        return 3;
    }

    shvi_notify("shvi: injected into pid %d, wrote %s (fd %lld)", pid, LOG_PATH,
           (long long)fd);

    char mods[512];
    int nmods = list_mods(mods, sizeof(mods));
    if (nmods)
        shvi_notify("shvi: %d mod image(s) in %s: %s (mapping into the game: next milestone)",
               nmods, MODS_DIR, mods);
    else
        shvi_notify("shvi: no mod images in %s", MODS_DIR);
    return 0;
}
