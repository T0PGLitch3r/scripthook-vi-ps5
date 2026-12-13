/* ScriptHook VI PS5 — calling a GTA VI native HANDLER by address.
 *
 * GTA VI natives have no script-draw entry points. But their C++ handlers are ordinary functions. The
 * engine invokes each one with a rage::ViNativeContext. That is a small header of {args*, ret*, argc}. It
 * points at an argument array and a return slot. The PAD path's per-frame control-blocking calls the
 * DISABLE_CONTROL_ACTION handler this way. The Scaleform and sound paths reuse it for PLAY_SOUND and the
 * like.
 *
 * This is the portable half. It lays out the context exactly as a handler reads it. It packs the argument
 * array. It invokes a handler given as a plain function pointer. So a host test drives it with a fake
 * handler. The test checks that the args arrive and the return slot is read back. Only the handler ADDRESS
 * is a game pointer. Nothing here is PS5-specific, so it builds and tests on the desktop
 * (tests/ps5/native_call_tests.c). The handler must run on a thread that carries the game's GtaThread in
 * TLS (the tick thread does). That is the caller's responsibility, not this layout's.
 */
#ifndef SHVI_PS5_NATIVE_CALL_H
#define SHVI_PS5_NATIVE_CALL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SHVI_VI_MAX_ARGS 8
#define SHVI_VI_MAX_RET  4

/* The header a native handler is handed (by pointer, in rdi). The first three members match the game's
 * rage::ViNativeContext {args*, ret*, argc}. The backing arrays follow, so one stack value holds
 * everything. Build it with shvi_vi_call_init, never by hand, so args/ret point at a[]/r[]. */
typedef struct shvi_vi_call {
    uint64_t* args;             /* -> a[]  (handler reads argument i from args[i]) */
    uint64_t* ret;             /* -> r[]  (handler writes its result to ret[0]) */
    uint32_t argc;
    uint32_t _pad;
    uint64_t a[SHVI_VI_MAX_ARGS];
    uint64_t r[SHVI_VI_MAX_RET];
} shvi_vi_call;

/* Wire args/ret to the inline arrays and zero them. Clamps argc to SHVI_VI_MAX_ARGS. */
void shvi_vi_call_init(shvi_vi_call* c, uint32_t argc);

/* A native handler: invoked with the context pointer. */
typedef void (*shvi_vi_handler)(void* ctx);

/* Pack argv[0..argc) into a fresh context, call `fn(&ctx)`, and return ret[0]. `fn` and `argv` may be
 * NULL or zero-argc. A NULL `fn` is a no-op that returns 0, so an unresolved handler is inert. */
uint64_t shvi_vi_invoke(shvi_vi_handler fn, const uint64_t* argv, uint32_t argc);

/* ---- Native handler ids ------------------------------------------------------------------------------ *
 * Every PS5 native handler opens with `cmp dword [reg+0x10], 0` (the context's argc; reg is rdi, or rbx
 * after `mov rbx, rdi`) within its first bytes, then `js` to a branch that stores the handler's 64-bit id:
 * `mov rax, [rbx]; movabs rcx, <id>; mov [rax], rcx`. The runtime binds a native only when its handler
 * carries the id the table names. Game code is execute-only for the runtime, so the LOADER does the check
 * over kernel reads, in two steps (each on a small window it copied out), and writes the verdict into the
 * runtime's state array. */
#define SHVI_VI_GUARD_WINDOW 0x60u /* bytes from the handler start searched for the guard */
#define SHVI_VI_ID_WINDOW    0x18u /* bytes from the js target searched for the movabs */

/* The guard AT buf[g] (buf[0..n) bounds every read): `cmp dword [reg+10h], 0`, up to two moves the
 * compiler schedules in between (`mov r64, r64` or `mov [rbp+disp8], r64`), then `js` (rel8 or rel32).
 * Sets *target to the js target as an offset from buf[0] (may lie outside buf). Returns 1, or 0. */
int shvi_vi_guard_at(const uint8_t* buf, uint64_t n, uint64_t g, int64_t* target);

/* Step 1: the first guard in win[0..min(n, SHVI_VI_GUARD_WINDOW)) (shvi_vi_guard_at). Sets *target to the
 * js target as an offset from win[0] (may lie outside win). Returns 1, or 0. */
int shvi_vi_handler_guard(const uint8_t* win, uint64_t n, int64_t* target);
/* Step 2: the first REX.W `movabs r64, imm64` in win[0..min(n, SHVI_VI_ID_WINDOW + 10)). Returns 1, or 0. */
int shvi_vi_movabs_imm(const uint8_t* win, uint64_t n, uint64_t* imm);
/* Both steps over one contiguous buffer: `text`/`text_size` bound every read, `fn_off` is the handler's
 * offset in it. Returns 1 and sets *out, or 0 when the bytes do not have that shape. */
int shvi_vi_handler_id(const uint8_t* text, uint64_t text_size, uint64_t fn_off, uint64_t* out);

/* ---- Handler sweep: id -> handler, with no address table ---------------------------------------------- *
 * The embedded id is unique in .text (game_prospero_master.elf: all 6827 table ids occur exactly once),
 * so one pass over .text finds every handler of ANY build: each guard whose js target holds a movabs gives
 * an (id, handler start) pair. The handler start is recovered from the guard (handlers are 16-aligned and
 * the guard sits at most 0x5C bytes in; see shvi_vi_handler_start). The loader runs it over kernel reads,
 * in chunks, when a row's RVA hint does not carry the row's id (a different game build). */
#define SHVI_VI_START_BACK 0x5Cu /* most bytes a guard sits past its handler's start */
#define SHVI_VI_SWEEP_PAD  0x80u /* lookback / lookahead a sweep chunk carries around its own bytes */

/* The start of the handler whose guard is at buf[g]. `base_off` is the text offset of buf[0] (handlers are
 * 16-aligned in TEXT offsets), and buf[0..g) is the lookback available. The start is the guard itself when
 * it is aligned and padding precedes it, else the nearest aligned `push rbp; mov rbp, rsp` at most
 * SHVI_VI_START_BACK before it with no function end in between. Sets *start (a buf index). Returns 1, or 0. */
int shvi_vi_handler_start(const uint8_t* buf, uint64_t g, uint64_t base_off, uint64_t* start);

typedef int (*shvi_vi_text_reader)(void* ctx, uint64_t off, void* buf, uint64_t n); /* 0 = ok */
typedef void (*shvi_vi_handler_sink)(void* ctx, uint64_t id, uint64_t off);

/* One chunk of the sweep (the loader drives it from its single pass over text, payload/scan.h
 * shvi_scan_walk): buf[0..have) holds text [buf0, buf0 + have) and the guards at buf[from..to) are this
 * chunk's (SHVI_VI_SWEEP_PAD of lookback and lookahead around them, except at the ends of text). A guard's
 * cold block outside buf is read through `rd` (text offsets, bounded by `size`). Calls `sink(id, handler
 * offset)` per handler. Returns the number reported, or -1 on a bad argument. */
long shvi_vi_sweep_chunk(const uint8_t* buf, uint64_t have, uint64_t buf0, uint64_t from, uint64_t to,
                         uint64_t size, shvi_vi_text_reader rd, void* rctx, shvi_vi_handler_sink sink, void* sctx);

/* EngineHash(name) & 0xFFFFFFFF (sdk shvi.hpp, tools/ps5_natives/gen_natives_ps5.js): the key of a native
 * table row. Case-insensitive, '\' as '/', an opening quote ends the name at the closing one. */
uint32_t shvi_vi_name_hash32(const char* name);

/* What a sweep found, as a lookup index. Sort once, then find by id. */
typedef struct shvi_vi_handler_loc {
    uint64_t id;
    uint64_t off; /* handler start, text offset */
} shvi_vi_handler_loc;
void shvi_vi_locs_sort(shvi_vi_handler_loc* v, uint64_t n);
/* 1 and *off for exactly one handler offset, 0 when absent, -1 when the id has several offsets. */
int shvi_vi_locs_find(const shvi_vi_handler_loc* v, uint64_t n, uint64_t id, uint64_t* off);

/* One row of the runtime's native table (natives_ps5.inc), shared with the loader. */
typedef struct shvi_ps5_native_row {
    uint32_t hash; /* EngineHash(name) & 0xFFFFFFFF */
    uint32_t rva;  /* HINT: the handler RVA in the build the table was generated from (0 = none). The loader
                    * binds a row here only if the handler there carries `id`; otherwise it sweeps for it. */
    uint64_t id;   /* the id the handler embeds: what actually binds the row */
} shvi_ps5_native_row;
/* Per-row verdict in the runtime's shvi_ps5_native_state[] (written by the loader). */
#define SHVI_NATIVE_UNCHECKED 0u
#define SHVI_NATIVE_BOUND     1u
#define SHVI_NATIVE_REFUSED   2u

/* Call DISABLE_CONTROL_ACTION(group=0, control=ids[i], disableRelated=0) for each of the `n` control
 * ids, through handler `fn`. A NULL `fn`, or a NULL or empty `ids`, disables nothing. Returns the count
 * actually dispatched. This is the per-frame control block the menu issues while it owns input. */
int shvi_vi_disable_controls(shvi_vi_handler fn, const int32_t* ids, int n);

#ifdef __cplusplus
}
#endif
#endif /* SHVI_PS5_NATIVE_CALL_H */
