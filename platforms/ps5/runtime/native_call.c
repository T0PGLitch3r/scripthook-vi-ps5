/* Calling a GTA VI native handler by address. See native_call.h. It is portable and host-tested. */
#include "native_call.h"

void shvi_vi_call_init(shvi_vi_call* c, uint32_t argc) {
    int i;
    if (!c) return;
    if (argc > SHVI_VI_MAX_ARGS) argc = SHVI_VI_MAX_ARGS;
    c->args = c->a;
    c->ret = c->r;
    c->argc = argc;
    c->_pad = 0;
    for (i = 0; i < SHVI_VI_MAX_ARGS; ++i) c->a[i] = 0;
    for (i = 0; i < SHVI_VI_MAX_RET; ++i) c->r[i] = 0;
}

uint64_t shvi_vi_invoke(shvi_vi_handler fn, const uint64_t* argv, uint32_t argc) {
    shvi_vi_call c;
    uint32_t i;
    if (!fn) return 0;
    shvi_vi_call_init(&c, argc);
    for (i = 0; i < c.argc && argv; ++i) c.a[i] = argv[i];
    fn(&c);
    return c.r[0];
}

int shvi_vi_guard_at(const uint8_t* buf, uint64_t n, uint64_t g, int64_t* target) {
    uint64_t i;
    int skip;
    uint8_t m;
    if (!buf || !target || g >= n || n - g < 4) return 0;
    /* 83 /7 ib with [reg+disp8]: modrm 01 111 rrr, rrr != 100 (that would need a SIB byte) */
    m = buf[g + 1];
    if (buf[g] != 0x83 || (m & 0xF8) != 0x78 || m == 0x7C || buf[g + 2] != 0x10 || buf[g + 3] != 0x00) return 0;
    i = g + 4;
    /* up to two REX.W moves scheduled before the jcc: `mov r64, r64` or `mov [rbp+disp8], r64` */
    for (skip = 0; skip < 2 && i + 3 <= n; ++skip) {
        if ((buf[i] & 0xF8) != 0x48 || buf[i + 1] != 0x89) break;
        if ((buf[i + 2] & 0xC0) == 0xC0) {
            i += 3;
        } else if ((buf[i + 2] & 0xC7) == 0x45 && i + 4 <= n) {
            i += 4;
        } else {
            break;
        }
    }
    if (i + 2 <= n && buf[i] == 0x78) {
        *target = (int64_t)i + 2 + (int8_t)buf[i + 1];
        return 1;
    }
    if (i + 6 <= n && buf[i] == 0x0F && buf[i + 1] == 0x88) {
        int32_t rel = (int32_t)((uint32_t)buf[i + 2] | (uint32_t)buf[i + 3] << 8 | (uint32_t)buf[i + 4] << 16 |
                                (uint32_t)buf[i + 5] << 24);
        *target = (int64_t)i + 6 + rel;
        return 1;
    }
    return 0;
}

int shvi_vi_handler_guard(const uint8_t* win, uint64_t n, int64_t* target) {
    uint64_t i, end;
    if (!win || !target) return 0;
    end = n < SHVI_VI_GUARD_WINDOW ? n : SHVI_VI_GUARD_WINDOW;
    for (i = 0; i + 4 <= end; ++i) {
        if (shvi_vi_guard_at(win, n, i, target)) return 1;
    }
    return 0;
}

int shvi_vi_movabs_imm(const uint8_t* win, uint64_t n, uint64_t* imm) {
    uint64_t j, stop;
    if (!win || !imm) return 0;
    stop = n < SHVI_VI_ID_WINDOW + 10 ? n : SHVI_VI_ID_WINDOW + 10;
    for (j = 0; j + 10 <= stop; ++j) {
        if ((win[j] == 0x48 || win[j] == 0x49) && win[j + 1] >= 0xB8 && win[j + 1] <= 0xBF) {
            uint64_t v = 0;
            int k;
            for (k = 7; k >= 0; --k) v = v << 8 | win[j + 2 + k];
            *imm = v;
            return 1;
        }
    }
    return 0;
}

int shvi_vi_handler_id(const uint8_t* text, uint64_t text_size, uint64_t fn_off, uint64_t* out) {
    int64_t t;
    uint64_t at;
    if (!text || !out || fn_off >= text_size) return 0;
    if (!shvi_vi_handler_guard(text + fn_off, text_size - fn_off, &t)) return 0;
    if (t < -(int64_t)fn_off) return 0;
    at = (uint64_t)((int64_t)fn_off + t);
    if (at >= text_size) return 0;
    return shvi_vi_movabs_imm(text + at, text_size - at, out);
}

/* ---- handler sweep ------------------------------------------------------------------------------------ */

/* Does a function end inside s[0..n)? `pop rbp; ret`, `pop rbp; jmp` (tail call), or int3 padding. These
 * never occur between a handler's prologue and its argc guard (pushes, a stack-guard load, moves). */
static int has_fn_end(const uint8_t* s, uint64_t n) {
    uint64_t i;
    for (i = 0; i + 1 < n; ++i) {
        if (s[i] == 0x5D && (s[i + 1] == 0xC3 || s[i + 1] == 0xE9)) return 1;
        if (s[i + 1] == 0xCC && (s[i] == 0xCC || s[i] == 0xC3)) return 1;
    }
    return 0;
}

int shvi_vi_handler_start(const uint8_t* buf, uint64_t g, uint64_t base_off, uint64_t* start) {
    uint64_t abs_g, a, best = 0;
    int have = 0;
    if (!buf || !start) return 0;
    abs_g = base_off + g;
    for (a = abs_g & ~(uint64_t)15; a + SHVI_VI_START_BACK >= abs_g && a >= base_off; a -= 16) {
        uint64_t ai = a - base_off; /* buf index of the candidate */
        if (a == abs_g) {
            best = ai;
            have = 1;
            if (ai > 0 && buf[ai - 1] == 0xCC) break; /* padding right before the guard: it opens the handler */
        } else if (buf[ai] == 0x55 && buf[ai + 1] == 0x48 && buf[ai + 2] == 0x89 && buf[ai + 3] == 0xE5) {
            if (has_fn_end(buf + ai, g - ai)) break; /* that prologue belongs to an earlier function */
            best = ai;
            have = 1;
        }
        if (a < 16) break;
    }
    if (have) *start = best;
    return have;
}

long shvi_vi_sweep_chunk(const uint8_t* buf, uint64_t have, uint64_t buf0, uint64_t from, uint64_t to,
                         uint64_t size, shvi_vi_text_reader rd, void* rctx, shvi_vi_handler_sink sink, void* sctx) {
    long found = 0;
    uint64_t g;
    if (!buf || !rd || !sink || to > have) return -1;
    for (g = from; g < to; ++g) {
        int64_t t;
        uint64_t id, start, at, wn;
        uint8_t idw[SHVI_VI_ID_WINDOW + 10];
        const uint8_t* w;
        if (buf[g] != 0x83 || !shvi_vi_guard_at(buf, have, g, &t)) continue;
        if (t < -(int64_t)buf0) continue;
        at = (uint64_t)((int64_t)buf0 + t); /* text offset of the js target */
        if (at >= size) continue;
        wn = size - at < sizeof idw ? size - at : sizeof idw;
        if (t >= 0 && (uint64_t)t + wn <= have) {
            w = buf + t; /* the cold block is in this chunk (rel8, or a near rel32) */
        } else {
            if (rd(rctx, at, idw, wn) != 0) continue;
            w = idw;
        }
        if (!shvi_vi_movabs_imm(w, wn, &id)) continue;
        if (!shvi_vi_handler_start(buf, g, buf0, &start)) continue;
        sink(sctx, id, buf0 + start);
        ++found;
    }
    return found;
}

uint32_t shvi_vi_name_hash32(const char* name) {
    uint32_t h = 0;
    int quoted;
    if (!name) return 0;
    quoted = *name == '"';
    if (quoted) ++name;
    for (; *name && !(quoted && *name == '"'); ++name) {
        uint32_t c = (uint8_t)*name;
        if (c >= 'A' && c <= 'Z') c += 32;
        else if (c == 0x5C) c = '/'; /* '\\' */
        h += c;
        h += h << 10;
        h ^= h >> 6;
    }
    h += h << 3;
    h ^= h >> 11;
    h += h << 15;
    return h;
}

static int loc_less(const shvi_vi_handler_loc* a, const shvi_vi_handler_loc* b) {
    return a->id < b->id || (a->id == b->id && a->off < b->off);
}

static void loc_sift(shvi_vi_handler_loc* v, uint64_t root, uint64_t n) {
    for (;;) {
        uint64_t c = 2 * root + 1;
        shvi_vi_handler_loc tmp;
        if (c >= n) return;
        if (c + 1 < n && loc_less(&v[c], &v[c + 1])) ++c;
        if (!loc_less(&v[root], &v[c])) return;
        tmp = v[root];
        v[root] = v[c];
        v[c] = tmp;
        root = c;
    }
}

void shvi_vi_locs_sort(shvi_vi_handler_loc* v, uint64_t n) { /* heapsort: no libc, no recursion */
    uint64_t i;
    if (!v || n < 2) return;
    for (i = n / 2; i-- > 0;) loc_sift(v, i, n);
    for (i = n - 1; i > 0; --i) {
        shvi_vi_handler_loc tmp = v[0];
        v[0] = v[i];
        v[i] = tmp;
        loc_sift(v, 0, i);
    }
}

int shvi_vi_locs_find(const shvi_vi_handler_loc* v, uint64_t n, uint64_t id, uint64_t* off) {
    uint64_t lo = 0, hi = n, i;
    if (!v || !off) return 0;
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2;
        if (v[mid].id < id) lo = mid + 1;
        else hi = mid;
    }
    if (lo >= n || v[lo].id != id) return 0;
    for (i = lo + 1; i < n && v[i].id == id; ++i) {
        if (v[i].off != v[lo].off) return -1; /* the same id at two handlers: refuse rather than guess */
    }
    *off = v[lo].off;
    return 1;
}

int shvi_vi_disable_controls(shvi_vi_handler fn, const int32_t* ids, int n) {
    int i, done = 0;
    if (!fn || !ids || n <= 0) return 0;
    for (i = 0; i < n; ++i) {
        uint64_t argv[3];
        argv[0] = 0;                        /* control group PLAYER_CONTROL (0) */
        argv[1] = (uint64_t)(uint32_t)ids[i]; /* the control action id */
        argv[2] = 0;                        /* disableRelated: false, as the Windows build (vi_ui_adapters.h) */
        shvi_vi_invoke(fn, argv, 3);
        ++done;
    }
    return done;
}
