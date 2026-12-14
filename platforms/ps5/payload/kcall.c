/* kcall: the ptrace-free transport. See kcall.h. */
#include "kcall.h"

#include <string.h>
#include <unistd.h>

#include <ps5/kernel.h>
#include <ps5/klog.h>

#include "../runtime/game_profile.h"
#include "inject.h"
#include "resolve.h"
#include "target.h"
#include "targets_ps5.h"

/* push rdi..rbx; r11 = mailbox; if (cmpxchg [r11] 1 -> 2) { rbx = rsp; rsp = [r11+0x48] ?: rsp; align;
 * rax = [r11+8]; rdi..r9 = [r11+0x10..0x38]; call rax; rsp = rbx; r11 = mailbox; [r11+0x40] = rax;
 * [r11] = 3 } pop; rax = real scePadReadState; jmp rax.
 * Mailbox address at +0x0F and +0x5E, the real function at +0x80 (patched in before writing). */
static const uint8_t kstub_bytes[0x8a] = {
    0x57, 0x56, 0x52, 0x51, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53, 0x53, 0x49, 0xbb, 0x11,
    0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0xb8, 0x01, 0x00, 0x00, 0x00, 0xb9, 0x02, 0x00, 0x00,
    0x00, 0xf0, 0x49, 0x0f, 0xb1, 0x0b, 0x75, 0x49, 0x48, 0x89, 0xe3, 0x49, 0x8b, 0x43, 0x48, 0x48,
    0x85, 0xc0, 0x74, 0x03, 0x48, 0x89, 0xc4, 0x48, 0x83, 0xe4, 0xf0, 0x49, 0x8b, 0x43, 0x08, 0x49,
    0x8b, 0x7b, 0x10, 0x49, 0x8b, 0x73, 0x18, 0x49, 0x8b, 0x53, 0x20, 0x49, 0x8b, 0x4b, 0x28, 0x4d,
    0x8b, 0x43, 0x30, 0x4d, 0x8b, 0x4b, 0x38, 0xff, 0xd0, 0x48, 0x89, 0xdc, 0x49, 0xbb, 0x11, 0x11,
    0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x49, 0x89, 0x43, 0x40, 0x49, 0xc7, 0x03, 0x03, 0x00, 0x00,
    0x00, 0x5b, 0x41, 0x5b, 0x41, 0x5a, 0x41, 0x59, 0x41, 0x58, 0x59, 0x5a, 0x5e, 0x5f, 0x48, 0xb8,
    0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0xff, 0xe0,
};
#define KSTUB_MAILBOX_A 0x0f
#define KSTUB_MAILBOX_B 0x5e
#define KSTUB_REAL      0x80
#define KSTUB_SIZE      sizeof(kstub_bytes)

#define MBOX_SIZE  0x60
#define MBOX_STATE 0x00
#define MBOX_FN    0x08
#define MBOX_RET   0x40

#define ST_IDLE 0ull
#define ST_REQ  1ull
#define ST_DONE 3ull

#define REGION_STEP   0x100000ull
#define REGION_LIMIT  0x1ff00000ull
#define PAGE_MASK     (~(uint64_t)0x3fff)

static struct {
    int active;
    pid_t pid;
    uint64_t slot;    /* the pad GOT slot */
    uint64_t real;    /* what it held: libScePad's scePadReadState */
    uint64_t cave;    /* the stub */
    uint64_t mailbox;
    uint64_t scratch; /* a 16 KiB RW page mapped through the stub */
    int foreign;      /* the slot held another payload's hook (e.g. PoorDS4); the stub chains through it */
    uint8_t cave_orig[KSTUB_SIZE];
} g_k;

int shvi_kcall_active(void) { return g_k.active; }
int shvi_kcall_chained(void) { return g_k.active && g_k.foreign; }
uint64_t shvi_kcall_scratch(void) { return g_k.scratch; }
uint64_t shvi_kcall_real_pad(void) { return g_k.real; }

static int kcall_plant(pid_t pid, uint64_t base, uint64_t slot, uint64_t real, int foreign);

/* The page protection has `bits` (a negative result, an unmapped page, never does). */
static int
page_has(pid_t pid, uint64_t addr, int bits) {
    int prot = kernel_get_vmem_protection(pid, (intptr_t)(addr & PAGE_MASK), 0x4000);
    return prot >= 0 && (prot & bits) == bits;
}

static int
game_rd(void *ctx, uint64_t addr, void *buf, size_t n) {
    return shvi_target_read(*(pid_t *)ctx, addr, buf, n);
}

static uint64_t
pad_slot_lookup(pid_t pid, int checked) {
    intptr_t base = kernel_dynlib_mapbase_addr(pid, 0);
    if (base <= 0) return 0;
    shvi_ps5_target_ctx vctx;
    vctx.base = (uint64_t)base;
    vctx.text_limit = SHVI_PS5_SWEEP_LIMIT;
    /* pad_read_state 0 turns the slot's value check off (targets_ps5.c pad_slot_ok) */
    vctx.pad_read_state = checked ? (uint64_t)remote_resolve(pid, "scePadReadState") : 0;
    shvi_resolve_io io;
    memset(&io, 0, sizeof io);
    io.base = (uint64_t)base;
    io.text_limit = SHVI_PS5_SWEEP_LIMIT;
    io.rd = game_rd;
    io.rctx = &pid;
    io.chunk = 1u << 20;
    io.vctx = &vctx;
    uint64_t slot = 0;
    shvi_scanner *sc = shvi_resolve_game(NULL, 0, NULL, NULL, shvi_ps5_targets, shvi_ps5_target_count, &io, NULL);
    if (sc) {
        const shvi_scan_hit *h = shvi_scanner_find(sc, "pad_got_slot");
        slot = h ? h->value : 0;
        shvi_scanner_free(sc);
    }
    return slot;
}

uint64_t shvi_kcall_pad_slot(pid_t pid) { return pad_slot_lookup(pid, 1); }

/* Does `fn` (what the pad slot holds) belong to ScriptHook VI? Its pad thunk loads the runtime's control-page
 * pointer with `lea rax, [rip+rel32]` in its first instructions; follow it and check the page's magic. Any
 * ScriptHook VI install (v14 included) has it; another payload's hook (PoorDS4's gateway) does not. */
int
shvi_kcall_fn_is_shvi_pad_thunk(pid_t pid, uint64_t fn) {
    uint8_t code[32];
    if (!fn || shvi_target_read(pid, fn, code, sizeof code)) return 0;
    for (size_t i = 0; i + 7 <= sizeof code; ++i) {
        if (code[i] != 0x48 || code[i + 1] != 0x8d || code[i + 2] != 0x05) continue; /* lea rax, [rip+d32] */
        int32_t rel;
        memcpy(&rel, code + i + 3, 4);
        const uint64_t global = fn + i + 7 + (uint64_t)(int64_t)rel;
        uint64_t ctrl = 0, magic = 0;
        if (shvi_target_read(pid, global, &ctrl, 8) || !ctrl || shvi_target_read(pid, ctrl, &magic, 8)) return 0;
        return magic == SHVI_PS5_CTRL_MAGIC;
    }
    return 0;
}
uint64_t shvi_kcall_pad_slot_unchecked(pid_t pid) { return pad_slot_lookup(pid, 0); }

/* The first run of `need` bytes equal to `fill` in [start, start+len), 16-aligned; 0 if none. A run may
 * cross the 64 KiB read chunks; an unreadable chunk breaks it. */
static uint64_t
find_cave(pid_t pid, uint64_t start, uint64_t len, uint8_t fill, uint64_t need) {
    static uint8_t buf[0x10000];
    uint64_t run_start = 0, run_len = 0;
    for (uint64_t off = 0; off < len; off += sizeof buf) {
        uint64_t n = len - off < sizeof buf ? len - off : sizeof buf;
        if (shvi_target_read(pid, start + off, buf, n)) {
            run_len = 0;
            continue;
        }
        for (uint64_t i = 0; i < n; ++i) {
            if (buf[i] != fill) {
                run_len = 0;
                continue;
            }
            if (run_len == 0) run_start = start + off + i;
            uint64_t aligned = (run_start + 0xf) & ~(uint64_t)0xf;
            if (aligned + need <= run_start + run_len + 1) return aligned;
            ++run_len;
        }
    }
    return 0;
}

/* The first run of 1 MiB chunks of the game image whose protection matches (prot & mask) == want. */
static int
find_region(pid_t pid, uint64_t base, int mask, int want, uint64_t *out_start, uint64_t *out_len) {
    uint64_t start = 0, len = 0;
    for (uint64_t off = 0; off <= REGION_LIMIT; off += REGION_STEP) {
        int prot = kernel_get_vmem_protection(pid, (intptr_t)((base + off) & PAGE_MASK), 0x4000);
        int hit = prot >= 0 && (prot & mask) == want;
        if (hit) {
            if (!len) start = base + off;
            len += REGION_STEP;
        } else if (len) {
            break;
        }
    }
    *out_start = start;
    *out_len = len;
    return len ? 0 : -1;
}

int64_t
shvi_kcall(uint64_t fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
           uint64_t stack, int *ok) {
    *ok = 0;
    if (!g_k.active) return -1;
    const pid_t pid = g_k.pid;
    uint64_t req[9] = {fn, a0, a1, a2, a3, a4, a5, 0, stack}; /* +0x08 .. +0x48 */
    if (shvi_target_write(pid, g_k.mailbox + MBOX_FN, req, sizeof req)) return -1;
    uint64_t st = ST_REQ;
    if (shvi_target_write(pid, g_k.mailbox + MBOX_STATE, &st, 8)) return -1;
    for (int i = 0; i < 60000; ++i) { /* the input thread polls every frame; give it up to a minute */
        uint64_t now = 0;
        if (shvi_target_read(pid, g_k.mailbox + MBOX_STATE, &now, 8) == 0 && now == ST_DONE) {
            uint64_t ret = 0, idle = ST_IDLE;
            shvi_target_read(pid, g_k.mailbox + MBOX_RET, &ret, 8);
            shvi_target_write(pid, g_k.mailbox + MBOX_STATE, &idle, 8);
            *ok = 1;
            return (int64_t)ret;
        }
        usleep(1000);
    }
    /* Timed out. Withdraw the request if the stub has not picked it up (state still 1). */
    uint64_t now = 0, idle = ST_IDLE;
    if (shvi_target_read(pid, g_k.mailbox + MBOX_STATE, &now, 8) == 0 && now == ST_REQ) {
        shvi_target_write(pid, g_k.mailbox + MBOX_STATE, &idle, 8);
    }
    klog_printf("shvi: kcall: fn %#llx timed out (state %llu)\n", (unsigned long long)fn, (unsigned long long)now);
    return -1;
}

int
shvi_kcall_init(pid_t pid) {
    memset(&g_k, 0, sizeof g_k);
    intptr_t base_i = kernel_dynlib_mapbase_addr(pid, 0);
    if (base_i <= 0) return SHVI_KCALL_E_NOBASE;
    const uint64_t base = (uint64_t)base_i;

    const uint64_t slot = shvi_kcall_pad_slot(pid);
    uint64_t real = 0;
    if (!slot || shvi_target_read(pid, slot, &real, 8) || !real) {
        /* Why? Look at the slot without the value check: redirected outside the game's code means a
         * ScriptHook VI pad hook from an earlier send is still in place in this game process. */
        const uint64_t raw = shvi_kcall_pad_slot_unchecked(pid);
        uint64_t held = 0;
        const int readable = raw && shvi_target_read(pid, raw, &held, 8) == 0;
        const uint64_t lib = (uint64_t)remote_resolve(pid, "scePadReadState");
        klog_printf("shvi: kcall: pad slot unresolved/unreadable (pid %d, base %#llx, slot %#llx holds %#llx, "
                    "scePadReadState %#llx)\n",
                    (int)pid, (unsigned long long)base, (unsigned long long)raw, (unsigned long long)held,
                    (unsigned long long)lib);
        uint64_t text = 0, text_len = 0;
        if (find_region(pid, base, 0x80000004, 4, &text, &text_len)) text = text_len = 0;
        const int outside = readable && held && held != lib && (held < text || held - text >= text_len);
        if (outside && shvi_kcall_fn_is_shvi_pad_thunk(pid, held)) {
            klog_printf("shvi: kcall: the pad slot is already hooked (%#llx): ScriptHook VI still runs in this game\n",
                        (unsigned long long)held);
            return SHVI_KCALL_E_HOOKED;
        }
        if (!outside || !page_has(pid, held, 4)) {
            return SHVI_KCALL_E_PADSLOT;
        }
        /* Another payload owns the slot (PoorDS4 redirects it to its DS4 bridge gateway). Chain through it:
         * the stub, and later the pad hook, call what the slot holds, so that payload keeps working. */
        klog_printf("shvi: kcall: pad slot %#llx is hooked by another payload (%#llx, e.g. PoorDS4); chaining "
                    "through it\n", (unsigned long long)raw, (unsigned long long)held);
        return kcall_plant(pid, base, raw, held, 1);
    }
    return kcall_plant(pid, base, slot, real, 0);
}

static int
kcall_plant(pid_t pid, uint64_t base, uint64_t slot, uint64_t real, int foreign) {

    uint64_t text = 0, text_len = 0, data = 0, data_len = 0;
    if (find_region(pid, base, 0x80000004, 4, &text, &text_len) ||
        find_region(pid, base, 0x80000006, 2, &data, &data_len)) {
        klog_printf("shvi: kcall: regions not found\n");
        return SHVI_KCALL_E_REGIONS;
    }

    /* The cave: zero padding near the end of text first, then int3 padding there, then int3 anywhere. */
    const uint64_t tail = text_len < 0x200000 ? text_len : 0x200000;
    const uint64_t tail_start = text + text_len - tail;
    uint64_t cave = find_cave(pid, tail_start, tail, 0x00, 0xa0);
    if (!cave) cave = find_cave(pid, tail_start, tail, 0xcc, 0xa0);
    if (!cave) cave = find_cave(pid, text, text_len, 0xcc, 0xa0);
    /* The mailbox: a zero run in the first 4 MiB of the writable region. */
    const uint64_t dscan = data_len < 0x400000 ? data_len : 0x400000;
    const uint64_t mailbox = find_cave(pid, data, dscan, 0x00, 0x80);
    if (!cave || !page_has(pid, cave, 4) || !mailbox || !page_has(pid, mailbox, 2)) {
        klog_printf("shvi: kcall: no cave (%#llx) or mailbox (%#llx)\n", (unsigned long long)cave,
                    (unsigned long long)mailbox);
        return SHVI_KCALL_E_NOCAVE;
    }

    uint8_t stub[KSTUB_SIZE];
    memcpy(stub, kstub_bytes, sizeof stub);
    memcpy(stub + KSTUB_MAILBOX_A, &mailbox, 8);
    memcpy(stub + KSTUB_MAILBOX_B, &mailbox, 8);
    memcpy(stub + KSTUB_REAL, &real, 8);
    uint8_t zero[MBOX_SIZE];
    memset(zero, 0, sizeof zero);
    if (shvi_target_read(pid, cave, g_k.cave_orig, KSTUB_SIZE) || shvi_target_write(pid, mailbox, zero, sizeof zero) ||
        shvi_target_write(pid, cave, stub, sizeof stub)) {
        klog_printf("shvi: kcall: writing stub/mailbox failed\n");
        return SHVI_KCALL_E_WRITE;
    }
    uint8_t back[KSTUB_SIZE];
    if (shvi_target_read(pid, cave, back, sizeof back) || memcmp(back, stub, sizeof back) != 0) {
        klog_printf("shvi: kcall: stub readback mismatch\n");
        return SHVI_KCALL_E_READBACK;
    }
    if (shvi_target_write(pid, slot, &cave, 8)) return SHVI_KCALL_E_SLOT;

    g_k.active = 1;
    g_k.foreign = foreign;
    g_k.pid = pid;
    g_k.slot = slot;
    g_k.real = real;
    g_k.cave = cave;
    g_k.mailbox = mailbox;
    klog_printf("shvi: kcall: stub %#llx in pad slot %#llx (real %#llx), mailbox %#llx\n", (unsigned long long)cave,
                (unsigned long long)slot, (unsigned long long)real, (unsigned long long)mailbox);

    /* Self-test: getpid on the game's thread must return the game's pid. */
    int ok = 0;
    intptr_t getpid_fn = remote_resolve(pid, "getpid");
    int64_t got = getpid_fn ? shvi_kcall((uint64_t)getpid_fn, 0, 0, 0, 0, 0, 0, 0, &ok) : -1;
    klog_printf("shvi: kcall: getpid in game -> %lld (ok %d, expect %d)\n", (long long)got, ok, (int)pid);
    if (!ok || got != pid) {
        shvi_kcall_shutdown(pid, 0, 0);
        return SHVI_KCALL_E_SELFTEST;
    }
    /* A scratch page for staging (strings, out-parameters): mmap(0, 16K, RW, ANON|PRIVATE, -1, 0). */
    intptr_t mmap_fn = remote_resolve(pid, "mmap");
    int64_t page = mmap_fn ? shvi_kcall((uint64_t)mmap_fn, 0, 0x4000, 3, 0x1002, (uint64_t)-1, 0, 0, &ok) : -1;
    if (!ok || page == -1 || page == 0) {
        klog_printf("shvi: kcall: scratch mmap failed (%#llx)\n", (unsigned long long)page);
        shvi_kcall_shutdown(pid, 0, 0);
        return SHVI_KCALL_E_SCRATCH;
    }
    g_k.scratch = (uint64_t)page;
    klog_printf("shvi: kcall: scratch page %#llx; ptrace-free calls ready\n", (unsigned long long)page);
    return 0;
}

void
shvi_kcall_shutdown(pid_t pid, uint64_t ctrl_addr, uint64_t pad_original_off) {
    if (!g_k.active) return;
    uint64_t cur = 0;
    shvi_target_read(pid, g_k.slot, &cur, 8);
    if (cur == g_k.cave) {
        /* Nothing replaced the stub: give the slot back to libScePad. */
        shvi_target_write(pid, g_k.slot, &g_k.real, 8);
        klog_printf("shvi: kcall: pad slot restored to %#llx\n", (unsigned long long)g_k.real);
    } else if (ctrl_addr) {
        /* The pad hook took the slot and saved the stub as its "original": point that at the real one. */
        uint64_t orig = 0;
        shvi_target_read(pid, ctrl_addr + pad_original_off, &orig, 8);
        if (orig == g_k.cave) {
            shvi_target_write(pid, ctrl_addr + pad_original_off, &g_k.real, 8);
            klog_printf("shvi: kcall: pad hook now calls the real scePadReadState directly\n");
        }
    }
    usleep(200000); /* let an in-flight pass through the stub finish */
    uint8_t zero[MBOX_SIZE];
    memset(zero, 0, sizeof zero);
    shvi_target_write(pid, g_k.mailbox, zero, sizeof zero);
    g_k.active = 0;
}
