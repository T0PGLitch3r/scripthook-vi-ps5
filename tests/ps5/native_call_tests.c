/* Host tests for the native-handler call layout (platforms/ps5/runtime/native_call.h). A fake handler
 * stands in for a game native, so the context layout, arg packing and return read-back are all checked
 * without a console. */
#include "native_call.h"
#include "scan.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int g_fail;
#define CHECK(c)                                                       \
    do {                                                               \
        if (!(c)) {                                                    \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);        \
            ++g_fail;                                                  \
        }                                                              \
    } while (0)

static void test_call_init(void) {
    shvi_vi_call c;
    shvi_vi_call_init(&c, 3);
    CHECK(c.args == c.a);
    CHECK(c.ret == c.r);
    CHECK(c.argc == 3);
    for (int i = 0; i < SHVI_VI_MAX_ARGS; ++i) CHECK(c.a[i] == 0);
    for (int i = 0; i < SHVI_VI_MAX_RET; ++i) CHECK(c.r[i] == 0);
    /* argc is clamped */
    shvi_vi_call_init(&c, 999);
    CHECK(c.argc == SHVI_VI_MAX_ARGS);
    /* the first three members sit at the offsets a handler reads: {args*, ret*, argc} */
    CHECK((char *)&c.args - (char *)&c == 0);
    CHECK((char *)&c.ret - (char *)&c == 8);
    CHECK((char *)&c.argc - (char *)&c == 16);
}

/* A fake native handler: sums its args into ret[0] and records what it saw. */
static uint64_t g_seen_args[SHVI_VI_MAX_ARGS];
static uint32_t g_seen_argc;
static int g_calls;
static void sum_handler(void *ctx) {
    shvi_vi_call *c = (shvi_vi_call *)ctx;
    uint64_t s = 0;
    g_seen_argc = c->argc;
    for (uint32_t i = 0; i < c->argc; ++i) {
        g_seen_args[i] = c->args[i];
        s += c->args[i];
    }
    c->ret[0] = s;
    ++g_calls;
}

static void test_invoke(void) {
    g_calls = 0;
    const uint64_t argv[3] = {10, 20, 12};
    uint64_t r = shvi_vi_invoke(sum_handler, argv, 3);
    CHECK(r == 42);
    CHECK(g_calls == 1);
    CHECK(g_seen_argc == 3);
    CHECK(g_seen_args[0] == 10 && g_seen_args[1] == 20 && g_seen_args[2] == 12);

    /* a NULL handler is inert and returns 0 (an unresolved native address) */
    CHECK(shvi_vi_invoke(NULL, argv, 3) == 0);
    /* zero args is fine */
    CHECK(shvi_vi_invoke(sum_handler, NULL, 0) == 0);
}

/* A recording handler for the control-block test: captures (group, control, related) per call. */
static int32_t g_block_ctl[16];
static uint64_t g_block_group[16], g_block_related[16];
static int g_block_n;
static void record_block(void *ctx) {
    shvi_vi_call *c = (shvi_vi_call *)ctx;
    if (c->argc >= 3 && g_block_n < 16) {
        g_block_group[g_block_n] = c->args[0];
        g_block_ctl[g_block_n] = (int32_t)(uint32_t)c->args[1];
        g_block_related[g_block_n] = c->args[2];
        ++g_block_n;
    }
}

static void test_disable_controls(void) {
    g_block_n = 0;
    const int32_t ids[] = {71, 72, 73, 201, 202};
    int n = shvi_vi_disable_controls(record_block, ids, 5);
    CHECK(n == 5);
    CHECK(g_block_n == 5);
    for (int i = 0; i < 5; ++i) {
        CHECK(g_block_group[i] == 0);      /* PLAYER_CONTROL group */
        CHECK(g_block_ctl[i] == ids[i]);   /* each requested control */
        CHECK(g_block_related[i] == 0);    /* disableRelated: false */
    }
    /* inert on NULL/empty */
    CHECK(shvi_vi_disable_controls(NULL, ids, 5) == 0);
    CHECK(shvi_vi_disable_controls(record_block, NULL, 5) == 0);
    CHECK(shvi_vi_disable_controls(record_block, ids, 0) == 0);
}

/* Handler id: the byte shapes of real PS5 handlers (game_prospero_master.elf). */
static void test_handler_id(void) {
    uint8_t text[0x500];
    uint64_t id = 0;
    memset(text, 0xCC, sizeof text);
    /* short form (RVA 0x460B340): push rbp; mov rbp,rsp; push rbx; push rax; cmp [rdi+10h],0; mov rbx,rdi; js +0x3E */
    static const uint8_t a[] = {0x55, 0x48, 0x89, 0xE5, 0x53, 0x50, 0x83, 0x7F, 0x10, 0x00, 0x48, 0x89, 0xFB, 0x78, 0x3E};
    static const uint8_t cold[] = {0x48, 0x8B, 0x03, 0x48, 0xB9, 0x24, 0xD9, 0x4E, 0x44, 0xF7, 0x18, 0xE5, 0x73,
                                   0x48, 0x89, 0x08};
    memcpy(text + 0x10, a, sizeof a);
    memcpy(text + 0x10 + 0x4D, cold, sizeof cold); /* js target: 0x0F (after js) + 0x3E */
    CHECK(shvi_vi_handler_id(text, sizeof text, 0x10, &id) == 1);
    CHECK(id == 0x73E518F7444ED924ull);

    /* long form (SET_ENTITY_HEALTH): the guard after the stack-guard load, js rel32 to a cold block */
    memset(text, 0xCC, sizeof text);
    static const uint8_t b[] = {0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53,
                                0x48, 0x83, 0xEC, 0x48, 0x4C, 0x8B, 0x3D, 0x00, 0xB9, 0x88, 0x03, 0x48, 0x89,
                                0xFB, 0x49, 0x8B, 0x07, 0x48, 0x89, 0x45, 0xD0, 0x83, 0x7F, 0x10, 0x00, 0x0F,
                                0x88, 0x56, 0x03, 0x00, 0x00};
    static const uint8_t cold2[] = {0x48, 0x8B, 0x03, 0x48, 0xB9, 0x12, 0x98, 0xD8, 0x53, 0xEA, 0x54, 0x20, 0x74};
    memcpy(text, b, sizeof b);
    memcpy(text + sizeof b + 0x356, cold2, sizeof cold2);
    CHECK(shvi_vi_handler_id(text, sizeof text, 0, &id) == 1);
    CHECK(id == 0x742054EA53D89812ull);

    /* not a handler: no guard */
    memset(text, 0x90, sizeof text);
    CHECK(shvi_vi_handler_id(text, sizeof text, 0, &id) == 0);
    /* js target past the end of text: refused, never read */
    memcpy(text, a, sizeof a);
    text[14] = 0x7F; /* js +0x7F */
    CHECK(shvi_vi_handler_id(text, 0x40, 0, &id) == 0);
    /* fn_off out of range */
    CHECK(shvi_vi_handler_id(text, sizeof text, sizeof text, &id) == 0);
}

/* The two guard shapes the first matcher missed (game_prospero_master.elf), both found by the sweep now. */
static void test_guard_variants(void) {
    int64_t t = 0;
    /* RVA 0x87629E0: the guard tests [rbx+10h] (rbx = rdi) after the stack-guard load, js rel32 */
    static const uint8_t rbx_form[] = {0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
                                       0x53, 0x48, 0x81, 0xEC, 0xD8, 0x00, 0x00, 0x00, 0x48, 0x89, 0xFB, 0x48,
                                       0x8B, 0x3D, 0xAA, 0x75, 0xC8, 0x01, 0x48, 0x8B, 0x07, 0x48, 0x89, 0x45,
                                       0xD0, 0x83, 0x7B, 0x10, 0x00, 0x0F, 0x88, 0xAD, 0x07, 0x00, 0x00};
    CHECK(shvi_vi_handler_guard(rbx_form, sizeof rbx_form, &t) == 1);
    CHECK(t == (int64_t)sizeof rbx_form + 0x7AD);
    /* RVA 0x6B22170: `mov [rbp-30h], rdi` scheduled between the guard and its js rel32 */
    static const uint8_t spill_form[] = {0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
                                         0x53, 0x48, 0x83, 0xEC, 0x18, 0x83, 0x7F, 0x10, 0x00, 0x48, 0x89, 0x7D,
                                         0xD0, 0x0F, 0x88, 0xE1, 0x01, 0x00, 0x00};
    CHECK(shvi_vi_handler_guard(spill_form, sizeof spill_form, &t) == 1);
    CHECK(t == (int64_t)sizeof spill_form + 0x1E1);
    /* an unrelated cmp [rax+10h],0 without a js before the real guard does not end the search */
    static const uint8_t decoy[] = {0x83, 0x78, 0x10, 0x00, 0x74, 0x05, 0x83, 0x7F, 0x10, 0x00, 0x78, 0x10};
    CHECK(shvi_vi_handler_guard(decoy, sizeof decoy, &t) == 1);
    CHECK(t == 12 + 0x10);
    /* [rsp+..] needs a SIB byte: modrm 0x7C is never a guard */
    static const uint8_t sib[] = {0x83, 0x7C, 0x10, 0x00, 0x78, 0x10};
    CHECK(shvi_vi_guard_at(sib, sizeof sib, 0, &t) == 0);
}

/* Handler start from its guard: the rules the sweep uses, on the shapes the real image has. */
static void test_handler_start(void) {
    uint8_t buf[0x100];
    uint64_t s = 0;
    /* guard at offset 0 of an aligned handler, int3 padding before it, an earlier handler's prologue in
     * reach (RVA 0x6D73170): the guard opens the handler */
    memset(buf, 0xCC, sizeof buf);
    static const uint8_t prev[] = {0x55, 0x48, 0x89, 0xE5, 0x5D, 0xC3};
    memcpy(buf + 0x20, prev, sizeof prev);
    static const uint8_t g0[] = {0x83, 0x7F, 0x10, 0x00, 0x78, 0x4B};
    memcpy(buf + 0x70, g0, sizeof g0);
    CHECK(shvi_vi_handler_start(buf, 0x70, 0x1000, &s) == 1 && s == 0x70);
    /* guard 6 bytes into `push rbp; mov rbp,rsp; push rbx; push rax; cmp ...` */
    memset(buf, 0xCC, sizeof buf);
    static const uint8_t g7[] = {0x55, 0x48, 0x89, 0xE5, 0x53, 0x50, 0x83, 0x7F, 0x10, 0x00, 0x78, 0x3E};
    memcpy(buf + 0x40, g7, sizeof g7);
    CHECK(shvi_vi_handler_start(buf, 0x46, 0x1000, &s) == 1 && s == 0x40);
    /* the alignment is in TEXT offsets: the same bytes at buf index 0x48 with base_off 0x1008 */
    memset(buf, 0xCC, sizeof buf);
    memcpy(buf + 0x48, g7, sizeof g7);
    CHECK(shvi_vi_handler_start(buf, 0x4E, 0x1008, &s) == 1 && s == 0x48);
    /* an unaligned `55 48 89 E5` (inside other code) is not a start */
    memset(buf, 0x90, sizeof buf);
    memcpy(buf + 0x46, g7, 6); /* prologue at 0x46, guard at 0x4C */
    memcpy(buf + 0x4C, g0, sizeof g0);
    CHECK(shvi_vi_handler_start(buf, 0x4C, 0x1000, &s) == 0);
    /* RVA 0x6B17610: the previous function ends in `jmp short` + int3 padding before this prologue; the
     * aligned prologue 0x50 earlier belongs to it and is rejected */
    memset(buf, 0x90, sizeof buf);
    memcpy(buf + 0x00, prev, 4);
    buf[0x3E] = 0xEB;
    buf[0x3F] = 0xCD;
    memset(buf + 0x40, 0xCC, 0x10);
    static const uint8_t g_late[] = {0x55, 0x48, 0x89, 0xE5, 0x41, 0x56, 0x53, 0x83, 0x7F, 0x10, 0x00};
    memcpy(buf + 0x50, g_late, sizeof g_late);
    CHECK(shvi_vi_handler_start(buf, 0x57, 0x1000, &s) == 1 && s == 0x50);
}

/* ---- sweep over a synthetic text: handlers on chunk boundaries, far cold blocks, a duplicate id ---- */
typedef struct {
    const uint8_t *text;
    uint64_t size;
    int reads;
} mem_text;
static int mem_read(void *ctx, uint64_t off, void *buf, uint64_t n) {
    mem_text *m = (mem_text *)ctx;
    if (off > m->size || n > m->size - off) return -1;
    memcpy(buf, m->text + off, (size_t)n);
    ++m->reads;
    return 0;
}
static shvi_vi_handler_loc g_locs[64];
static uint64_t g_nlocs;
static void collect(void *ctx, uint64_t id, uint64_t off) {
    (void)ctx;
    if (g_nlocs < 64) {
        g_locs[g_nlocs].id = id;
        g_locs[g_nlocs].off = off;
        ++g_nlocs;
    }
}
/* The loader's drive of the sweep: one pass (scan.h shvi_scan_walk) handing each chunk to
 * shvi_vi_sweep_chunk. Returns the handlers reported; *covered = text bytes the pass read. */
typedef struct {
    mem_text *m;
    uint64_t size;
    long n;
} sweep_ctx;
static void sweep_visit(void *ctx, const uint8_t *buf, uint64_t have, uint64_t buf0, uint64_t from, uint64_t to) {
    sweep_ctx *s = (sweep_ctx *)ctx;
    long r = shvi_vi_sweep_chunk(buf, have, buf0, from, to, s->size, mem_read, s->m, collect, NULL);
    if (r > 0) s->n += r;
}
static long sweep_all(mem_text *m, uint64_t size, uint8_t *scratch, uint64_t chunk, uint64_t *covered) {
    sweep_ctx s = {m, size, 0};
    shvi_scan_visitor v = {sweep_visit, &s};
    *covered = shvi_scan_walk(mem_read, m, size, scratch, chunk, &v, 1);
    return s.n;
}
/* handler at `at` (16-aligned): push rbp; mov rbp,rsp; push rbx; push rax; cmp [rdi+10h],0; mov rbx,rdi;
 * js rel32 -> cold block at `cold`: mov rax,[rbx]; movabs rcx, id; mov [rax],rcx */
static void put_handler(uint8_t *text, uint64_t at, uint64_t cold, uint64_t id) {
    static const uint8_t pro[] = {0x55, 0x48, 0x89, 0xE5, 0x53, 0x50, 0x83, 0x7F, 0x10, 0x00, 0x48, 0x89, 0xFB};
    uint8_t *p = text + at;
    int32_t rel = (int32_t)((int64_t)cold - (int64_t)(at + sizeof pro + 6));
    memcpy(p, pro, sizeof pro);
    p += sizeof pro;
    *p++ = 0x0F;
    *p++ = 0x88;
    memcpy(p, &rel, 4);
    p = text + cold;
    *p++ = 0x48;
    *p++ = 0x8B;
    *p++ = 0x03;
    *p++ = 0x48;
    *p++ = 0xB9;
    memcpy(p, &id, 8);
}
static void test_sweep(void) {
    static uint8_t text[0x3000];
    static uint8_t scratch[0x3FA + 2 * SHVI_SCAN_PAD];
    /* chunk 0x3FA: boundaries at 0x3FA, 0x7F4, 0xBEE, ... (not 16-aligned, so a handler can start in one
     * chunk and have its guard in the next) */
    memset(text, 0xCC, sizeof text);
    put_handler(text, 0x0000, 0x2F00, 0x1111111111111111ull); /* at offset 0: no lookback at all */
    put_handler(text, 0x03F0, 0x0100, 0x2222222222222222ull); /* js straddles the chunk 0 end */
    put_handler(text, 0x07F0, 0x2B00, 0x8888888888888888ull); /* start in chunk 1, guard in chunk 2 */
    put_handler(text, 0x0900, 0x0950, 0x3333333333333333ull); /* cold block in the same chunk */
    put_handler(text, 0x0BF0, 0x2E00, 0x4444444444444444ull); /* cold block far away */
    put_handler(text, 0x1200, 0x2D00, 0x5555555555555555ull); /* duplicate id ... */
    put_handler(text, 0x1600, 0x2C00, 0x5555555555555555ull); /* ... at a second handler: ambiguous */
    put_handler(text, 0x1A00, sizeof text - 13, 0x6666666666666666ull); /* cold block ends exactly at text end */
    mem_text m = {text, sizeof text, 0};
    uint64_t covered = 0, off = 0;
    g_nlocs = 0;
    long n = sweep_all(&m, sizeof text, scratch, 0x3FA, &covered);
    CHECK(n == 8);
    CHECK(covered == sizeof text);
    shvi_vi_locs_sort(g_locs, g_nlocs);
    for (uint64_t i = 1; i < g_nlocs; ++i) CHECK(g_locs[i - 1].id <= g_locs[i].id);
    CHECK(shvi_vi_locs_find(g_locs, g_nlocs, 0x1111111111111111ull, &off) == 1 && off == 0x0000);
    CHECK(shvi_vi_locs_find(g_locs, g_nlocs, 0x2222222222222222ull, &off) == 1 && off == 0x03F0);
    CHECK(shvi_vi_locs_find(g_locs, g_nlocs, 0x8888888888888888ull, &off) == 1 && off == 0x07F0);
    CHECK(shvi_vi_locs_find(g_locs, g_nlocs, 0x3333333333333333ull, &off) == 1 && off == 0x0900);
    CHECK(shvi_vi_locs_find(g_locs, g_nlocs, 0x4444444444444444ull, &off) == 1 && off == 0x0BF0);
    CHECK(shvi_vi_locs_find(g_locs, g_nlocs, 0x5555555555555555ull, &off) == -1);
    CHECK(shvi_vi_locs_find(g_locs, g_nlocs, 0x6666666666666666ull, &off) == 1 && off == 0x1A00);
    CHECK(shvi_vi_locs_find(g_locs, g_nlocs, 0x7777777777777777ull, &off) == 0);

    /* a size past the readable text: the sweep halves toward the first failed read, stops there,
     * and reports what it covered. 0x6666 is lost: its cold-block read (a full id window) runs past the end */
    g_nlocs = 0;
    n = sweep_all(&m, sizeof text + 0x1000, scratch, 0x3FA, &covered);
    CHECK(covered < sizeof text && covered >= sizeof text - 2 * SHVI_SCAN_PAD);
    CHECK(n == 7);
    /* bad arguments */
    CHECK(shvi_vi_sweep_chunk(NULL, 0, 0, 0, 0, sizeof text, mem_read, &m, collect, NULL) == -1);
    CHECK(shvi_vi_sweep_chunk(text, 0x10, 0, 0, 0x20, sizeof text, mem_read, &m, collect, NULL) == -1); /* to > have */
}

int main(void) {
    test_call_init();
    test_invoke();
    test_disable_controls();
    test_handler_id();
    test_guard_variants();
    test_handler_start();
    test_sweep();
    if (g_fail) {
        printf("%d native-call test(s) FAILED\n", g_fail);
        return 1;
    }
    printf("all native-call tests passed\n");
    return 0;
}
