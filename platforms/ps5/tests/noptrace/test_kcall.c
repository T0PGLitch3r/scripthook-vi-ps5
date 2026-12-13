/* Host test for payload/kcall.c: a fake "game" in this process (an RWX text region, a data region with a
 * pad GOT slot) and a thread that calls through the slot like the game's input thread. kcall.c runs
 * unmodified against it: region + cave + mailbox search, stub patching, the stub really executing, the
 * mailbox protocol, the getpid self-test, the scratch mmap, both shutdown paths, and the failure codes. */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "kcall.h"
#include "inject.h"
#include "resolve.h"
#include "scan.h"
#include "targets_ps5.h"

#define PID 4242
#define TEXT_LEN 0x200000ull
#define DATA_LEN 0x100000ull

static uint8_t *g_img;  /* text at +0, data at +TEXT_LEN */
static uint8_t *g_other; /* another RWX mapping outside the game image: payload hooks live here */
#define OTHER_LEN 0x4000ull
static uint64_t g_slot; /* the pad GOT slot (in data) */
static int g_resolve_slot = 1;
static volatile int g_run = 1;
static volatile long g_pad_calls;

/* ---- fakes for the PS5 kernel / loader helpers kcall.c uses ---- */
int klog_puts(const char *s) { return fputs(s, stdout); }
int klog_printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vprintf(fmt, ap);
    va_end(ap);
    return n;
}
intptr_t kernel_dynlib_mapbase_addr(pid_t pid, uint32_t h) { (void)pid; (void)h; return (intptr_t)g_img; }
int kernel_get_vmem_protection(pid_t pid, intptr_t a, size_t len) {
    (void)pid; (void)len;
    if (g_other && (uint64_t)a >= (uint64_t)g_other && (uint64_t)a < (uint64_t)g_other + OTHER_LEN) return 5;
    uint64_t o = (uint64_t)a - (uint64_t)g_img;
    if ((uint64_t)a < (uint64_t)g_img || o >= TEXT_LEN + DATA_LEN) return -1;
    return o < TEXT_LEN ? 5 : 3;
}
int shvi_target_read(pid_t pid, uint64_t addr, void *buf, size_t len) { (void)pid; memcpy(buf, (void *)addr, len); return 0; }
int shvi_target_write(pid_t pid, uint64_t addr, const void *buf, size_t len) {
    (void)pid;
    memcpy((void *)addr, buf, len);
    __sync_synchronize();
    return 0;
}

static int fake_pad(int handle, void *data) { (void)handle; (void)data; __sync_fetch_and_add(&g_pad_calls, 1); return 0; }
static volatile long g_foreign_calls;
static int foreign_hook(int handle, void *data) { __sync_fetch_and_add(&g_foreign_calls, 1); return fake_pad(handle, data); }

/* In g_other: [0x000] a PoorDS4-style gateway (movabs rax, foreign_hook; jmp rax);
 *             [0x100] the start of a ScriptHook pad thunk (push rbp; mov rbp,rsp; push r14; push rbx;
 *                     lea rax,[rip+d32] -> the runtime ctrl global at [0x200]); [0x200] the global;
 *             [0x400] a control page with SHVI_PS5_CTRL_MAGIC. */
static uint64_t g_gateway, g_shvi_thunk;
static void build_other(void) {
    g_other = mmap(NULL, OTHER_LEN, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(g_other != MAP_FAILED);
    uint8_t *gw = g_other;
    uint64_t target = (uint64_t)foreign_hook;
    gw[0] = 0x48; gw[1] = 0xb8; memcpy(gw + 2, &target, 8); gw[10] = 0xff; gw[11] = 0xe0;
    g_gateway = (uint64_t)gw;
    uint8_t *th = g_other + 0x100;
    static const uint8_t pro[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x56, 0x53, 0x48, 0x8d, 0x05};
    memcpy(th, pro, sizeof pro);
    int32_t rel = (int32_t)((g_other + 0x200) - (th + 7 + 7));
    memcpy(th + 10, &rel, 4);
    th[14] = 0xc3;
    g_shvi_thunk = (uint64_t)th;
    uint64_t ctrl = (uint64_t)(g_other + 0x400);
    memcpy(g_other + 0x200, &ctrl, 8);
    uint64_t magic = SHVI_PS5_CTRL_MAGIC;
    memcpy(g_other + 0x400, &magic, 8);
}
static int64_t fake_getpid(void) { return PID; }
static int64_t fake_mmap(uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags, uint64_t fd, uint64_t off) {
    (void)addr; (void)prot; (void)flags; (void)fd; (void)off;
    return (int64_t)(uintptr_t)aligned_alloc(0x4000, len);
}
static int64_t add6(int64_t a, int64_t b, int64_t c, int64_t d, int64_t e, int64_t f) {
    return a + 10 * b + 100 * c + 1000 * d + 10000 * e + 100000 * f;
}
static int64_t stack_probe(void) { return (int64_t)(uintptr_t)__builtin_frame_address(0); }

intptr_t remote_resolve(pid_t pid, const char *sym) {
    (void)pid;
    if (!strcmp(sym, "getpid")) return (intptr_t)fake_getpid;
    if (!strcmp(sym, "mmap")) return (intptr_t)fake_mmap;
    if (!strcmp(sym, "scePadReadState")) return (intptr_t)fake_pad;
    return 0;
}

static shvi_scan_hit g_hit;
shvi_scanner *shvi_resolve_game(const shvi_ps5_native_row *rows, uint32_t n, uint8_t *state, uint32_t *off,
                                const shvi_scan_target *t, int nt, const shvi_resolve_io *io, shvi_resolve_stats *st) {
    (void)rows; (void)n; (void)state; (void)off; (void)t; (void)nt; (void)st;
    /* the real validator: the slot must hold scePadReadState or a value inside game text */
    const shvi_ps5_target_ctx *v = io->vctx;
    uint64_t val = *(uint64_t *)g_slot;
    int ok = !v->pad_read_state || val == v->pad_read_state || (val >= io->base && val - io->base < TEXT_LEN);
    return (g_resolve_slot && ok) ? (shvi_scanner *)&g_hit : NULL;
}
const shvi_scan_hit *shvi_scanner_find(const shvi_scanner *s, const char *name) {
    (void)s;
    if (strcmp(name, "pad_got_slot")) return NULL;
    g_hit.value = g_slot;
    return &g_hit;
}
void shvi_scanner_free(shvi_scanner *s) { (void)s; }
const shvi_scan_target shvi_ps5_targets[1];
const int shvi_ps5_target_count = 0;

/* ---- the game's input thread ---- */
static void *input_thread(void *arg) {
    (void)arg;
    uint8_t pad[0x200];
    while (g_run) {
        int (*fn)(int, void *) = *(int (**)(int, void *))g_slot;
        fn(7, pad);
        usleep(300);
    }
    return NULL;
}

static void fresh_game(int with_zero_tail, int data_has_room) {
    memset(g_img, 0x90, TEXT_LEN);
    if (with_zero_tail) memset(g_img + TEXT_LEN - 0x1000, 0, 0x200);
    memset(g_img + TEXT_LEN, data_has_room ? 0 : 0xAB, DATA_LEN);
    memset(g_img + TEXT_LEN, 0xEE, 16);
    g_slot = (uint64_t)(g_img + TEXT_LEN + 8);
    *(uint64_t *)g_slot = (uint64_t)fake_pad;
}

int main(void) {
    build_other();
    g_img = mmap(NULL, TEXT_LEN + DATA_LEN, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(g_img != MAP_FAILED);
    fresh_game(1, 1);
    pthread_t th;
    pthread_create(&th, NULL, input_thread, NULL);

    /* 1. init: plants the stub, self-tests getpid through it, maps the scratch page */
    int rc = shvi_kcall_init(PID);
    printf("init -> %d\n", rc);
    assert(rc == 0 && shvi_kcall_active());
    uint64_t cave = *(uint64_t *)g_slot;
    assert(cave >= (uint64_t)g_img && cave < (uint64_t)g_img + TEXT_LEN && (cave & 0xf) == 0);
    assert(shvi_kcall_real_pad() == (uint64_t)fake_pad);
    assert(shvi_kcall_scratch() != 0);

    /* 2. calls with six arguments come back with the right result, many times over */
    for (int i = 0; i < 200; ++i) {
        int ok = 0;
        int64_t r = shvi_kcall((uint64_t)add6, 1, 2, 3, 4, 5, i % 10, 0, &ok);
        assert(ok && r == 1 + 20 + 300 + 4000 + 50000 + 100000 * (i % 10));
    }
    printf("200 six-arg calls OK\n");

    /* 3. a call on a caller-provided stack runs on that stack */
    uint8_t *stk = aligned_alloc(16, 0x10000);
    int ok = 0;
    int64_t fp = shvi_kcall((uint64_t)stack_probe, 0, 0, 0, 0, 0, 0, (uint64_t)(stk + 0x10000 - 64), &ok);
    assert(ok && fp > (int64_t)(uintptr_t)stk && fp < (int64_t)(uintptr_t)(stk + 0x10000));
    printf("call on own stack OK (frame %#llx)\n", (unsigned long long)fp);

    /* 4. the game kept running through the stub: the real pad function is still reached */
    long before = g_pad_calls;
    usleep(50000);
    assert(g_pad_calls > before);

    /* 5. shutdown, pad hook path: the hook replaced the stub, its saved original is the stub */
    uint64_t ctrl[0x200 / 8];
    memset(ctrl, 0, sizeof ctrl);
    ctrl[0x150 / 8] = cave;
    *(uint64_t *)g_slot = g_shvi_thunk; /* the pad hook took the slot (not called by the test thread) */
    g_run = 0;
    pthread_join(th, NULL);
    shvi_kcall_shutdown(PID, (uint64_t)ctrl, 0x150);
    assert(!shvi_kcall_active() && ctrl[0x150 / 8] == (uint64_t)fake_pad && *(uint64_t *)g_slot == g_shvi_thunk);
    printf("shutdown (hooked) OK: pad_original -> real\n");

    /* 6. re-send into the same hooked game: the slot holds a ScriptHook pad thunk -> "already hooked",
     *    nothing changed */
    uint8_t snap[0x100];
    memcpy(snap, (void *)(g_slot - 8), sizeof snap);
    rc = shvi_kcall_init(PID);
    printf("re-init on hooked game -> %d\n", rc);
    assert(rc == SHVI_KCALL_E_HOOKED && memcmp(snap, (void *)(g_slot - 8), sizeof snap) == 0);

    /* 6b. PoorDS4 first: the slot holds another payload's gateway -> chain through it */
    *(uint64_t *)g_slot = g_gateway;
    g_run = 1;
    pthread_create(&th, NULL, input_thread, NULL);
    rc = shvi_kcall_init(PID);
    printf("init over a foreign hook -> %d (chained %d)\n", rc, shvi_kcall_chained());
    assert(rc == 0 && shvi_kcall_chained() && shvi_kcall_real_pad() == g_gateway);
    for (int i = 0; i < 20; ++i) {
        int cok = 0;
        assert(shvi_kcall((uint64_t)add6, 1, 1, 1, 1, 1, 1, 0, &cok) == 111111 && cok);
    }
    long fbefore = g_foreign_calls;
    usleep(50000);
    assert(g_foreign_calls > fbefore); /* the game's reads still reach PoorDS4's bridge through the stub */
    /* the pad hook takes over and shutdown points its original at the gateway, not at libScePad */
    memset(ctrl, 0, sizeof ctrl);
    ctrl[0x150 / 8] = *(uint64_t *)g_slot;
    *(uint64_t *)g_slot = g_shvi_thunk;
    g_run = 0;
    pthread_join(th, NULL);
    shvi_kcall_shutdown(PID, (uint64_t)ctrl, 0x150);
    assert(ctrl[0x150 / 8] == g_gateway);
    printf("chained install keeps the foreign hook in the chain OK\n");

    /* 7. shutdown, plain path: nothing replaced the stub -> slot restored */
    *(uint64_t *)g_slot = (uint64_t)fake_pad;
    g_run = 1;
    pthread_create(&th, NULL, input_thread, NULL);
    rc = shvi_kcall_init(PID);
    assert(rc == 0);
    shvi_kcall_shutdown(PID, 0, 0);
    assert(*(uint64_t *)g_slot == (uint64_t)fake_pad && !shvi_kcall_active());
    printf("init + shutdown (plain) OK: slot restored\n");

    /* 8. no room for the mailbox -> -4, slot untouched */
    g_run = 0;
    pthread_join(th, NULL);
    fresh_game(1, 0);
    *(uint64_t *)(g_img + TEXT_LEN + 8) = (uint64_t)fake_pad;
    rc = shvi_kcall_init(PID);
    printf("no mailbox room -> %d\n", rc);
    assert(rc == SHVI_KCALL_E_NOCAVE && *(uint64_t *)g_slot == (uint64_t)fake_pad);

    /* 9. no zero tail: falls back to an int3 cave */
    fresh_game(0, 1);
    memset(g_img + 0x40000, 0xCC, 0x400);
    g_run = 1;
    pthread_create(&th, NULL, input_thread, NULL);
    rc = shvi_kcall_init(PID);
    printf("int3 cave -> %d (cave %#llx)\n", rc, (unsigned long long)*(uint64_t *)g_slot);
    assert(rc == 0 && *(uint64_t *)g_slot >= (uint64_t)g_img + 0x40000 && *(uint64_t *)g_slot < (uint64_t)g_img + 0x40400);
    shvi_kcall_shutdown(PID, 0, 0);

    /* 10. pad slot does not resolve -> -2 */
    g_resolve_slot = 0;
    rc = shvi_kcall_init(PID);
    assert(rc == SHVI_KCALL_E_PADSLOT);
    g_run = 0;
    pthread_join(th, NULL);
    printf("ALL KCALL TESTS PASSED\n");
    return 0;
}
