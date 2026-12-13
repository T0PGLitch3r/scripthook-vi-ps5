/* The GTA VI PS5 signature set — see targets_ps5.h.
 *
 * How each pattern was chosen (game_prospero_master.elf, sub_story): instruction-aligned, rel32 and RIP
 * displacements wildcarded, unique in all of text, and long enough to say what the code does rather than
 * only "a prologue". Function-start patterns keep the shared `push rbp; mov rbp, rsp; push r15..rbx` head
 * but are unique only together with the body that follows it. Where a target is data, the pattern is the
 * code that uses it, and the ops follow the RIP displacement. */
#include "targets_ps5.h"


/* ---- validators ---- */

/* The import slot must hold scePadReadState (bound), or a lazy PLT entry inside the game's text (not yet
 * bound). Without the libScePad address (tests) any readable slot passes. */
static int pad_slot_ok(void *ctx, uint64_t slot, shvi_reader rd, void *rctx) {
    const shvi_ps5_target_ctx *c = (const shvi_ps5_target_ctx *)ctx;
    uint64_t v = 0;
    if (rd(rctx, slot, &v, sizeof v) != 0) return 0;
    if (!c || !c->pad_read_state) return 1;
    if (v == c->pad_read_state) return 1;
    return c->base && v >= c->base && v - c->base < c->text_limit;
}

/* A thread-pointer-relative static-TLS offset: negative (variant II), 8-aligned, within a sane block. */
static int tls_offset_ok(void *ctx, uint64_t value, shvi_reader rd, void *rctx) {
    int64_t off = (int64_t)value;
    (void)ctx;
    (void)rd;
    (void)rctx;
    return off < 0 && off > -0x10000 && (off & 7) == 0;
}

/* ---- shared patterns ---- */

/* Video-out buffer registration (0x851DEB0): mov ecx, [dims.w]; mov r8d, [dims.h]; ...; call
 * SetBufferAttribute; ...; mov r8d, [count]; lea r15, [table]; ...; push r12 x2; call RegisterBuffers. */
#define FLIP_REGISTER                                                                                       \
    "8B 0D ? ? ? ? 44 8B 05 ? ? ? ? 48 8D 5D 80 45 31 E4 31 D2 45 31 C9 48 89 DF 41 54 41 54 E8 ? ? ? ? " \
    "48 83 C4 10 8B 3D ? ? ? ? 44 8B 05 ? ? ? ? 4C 8D 3D ? ? ? ?"
#define FLIP_REGISTER_HINT 0x851E08Aull
/* Front-buffer lookup (in 0x227E0): mov eax, [current]; mov rcx, [..]; mov r15, [rcx+rax*8]; shl rax, 5;
 * lea rcx, [table]; mov r14, [rax+rcx+8]: index * 32-byte entry into the buffer table. */
#define FLIP_FRONT "8B 05 ? ? ? ? 48 8B 0D ? ? ? ? 4C 8B 3C C1 48 C1 E0 05 48 8D 0D ? ? ? ? 4C 8B 74 08 08"
#define FLIP_FRONT_HINT 0x23A54ull
/* The VM call's TLS swap (script_call +0x10C): mov r14, [r12+cur]; mov [r12+cur], rbx; call script_vm_run */
#define TLS_SWAP "4D 8B B4 24 ? ? ? ? 49 89 9C 24 ? ? ? ? E8"
#define TLS_SWAP_HINT 0x124F3DCull

#define NO_OPS {{0}}

const shvi_scan_target shvi_ps5_targets[] = {
    /* ---- natives and what hangs off them ---- */

    /* DISABLE_CONTROL_ACTION's handler itself ("?" matches at the anchor: the value is the handler). */
    {"native_disable_control", {{"?", NO_OPS, "native:DISABLE_CONTROL_ACTION", 0, 0, "the handler"}}, 0, 0},
    /* The fallback tick call-site: PLAYER_PED_ID's `cmp [rdi+10h],0; js; lea rdi, [lock]; call acquire`.
     * The value is the E8 (0x6C7C1FB in the analysed build). */
    {"tick_callsite",
     {{"83 7F 10 00 78 ? 48 8D 3D ? ? ? ? E8", {SHVI_ADD(13)}, "native:PLAYER_PED_ID", 0x40, 0,
       "native-lock acquire after the argc guard"}},
     0,
     0},
    /* The int32 frame counter: GET_FRAME_COUNT is `cmp [rdi+10h],0; js; movsxd rax, [rip+frame]`. */
    {"frame_count",
     {{"48 63 05 ? ? ? ?", {SHVI_ADD(3), SHVI_RIP(0)}, "native:GET_FRAME_COUNT", 0x20, 0,
       "movsxd rax, [rip+frame] in GET_FRAME_COUNT"}},
     0,
     0},

    /* ---- script VM (the tick source and the Task<T> spawn path; task_port_rvas.md) ---- */

    /* script_call(thread, fnRef*, argc, args*, ret*, retc) (Xbox 0x143DE1F10): prologue, then the fs:0 TLS
     * read and the thread's state check: mov r12, rsi; mov rsi, fs:[0]; mov rax, [rdi+8]; mov rbx, rdi;
     * cmp byte [rsi+guard], 0; mov r15d, [rax+..]. */
    {"script_call",
     {{"55 48 89 E5 41 57 41 56 41 55 41 54 53 48 83 EC 18 49 89 F4 64 48 8B 34 25 00 00 00 00 48 8B 47 08 "
       "48 89 FB 80 BE ? ? ? ? 00 44 8B B8",
       NO_OPS, 0, 0, SHVI_PS5_RVA_SCRIPT_CALL, "script_call entry"}},
     0,
     0},
    /* The current-script-thread TLS offset (-0x180), read from script_call's own swap around the VM call. */
    {"tls_cur_thread",
     {{TLS_SWAP, {SHVI_ADD(4), SHVI_READ_I32}, "script_call", 0x140, 0, "the swap in script_call"},
      {TLS_SWAP, {SHVI_ADD(4), SHVI_READ_I32}, 0, 0, TLS_SWAP_HINT, "the same swap, scanned"}},
     0,
     tls_offset_ok},
    /* heap enter(u32 saved[2], u32 index) (Xbox 0x140644B10): saved[0] = TLS index, early-outs. */
    {"script_heap_enter",
     {{"55 48 89 E5 41 57 41 56 41 55 41 54 53 48 83 EC 28 4C 8B 2D ? ? ? ? 48 83 3D ? ? ? ? 00 89 F3 49 89 "
       "FC 49 8B 45 00 48 89 45 D0 74 2B",
       NO_OPS, 0, 0, SHVI_PS5_RVA_HEAP_ENTER, "heap enter"}},
     0,
     0},
    /* heap leave(u32 saved[2]) (Xbox 0x140644920): restores the index from saved[0]. */
    {"script_heap_leave",
     {{"55 48 89 E5 41 57 41 56 41 55 41 54 53 48 83 EC 18 48 8B 05 ? ? ? ? 48 83 3D ? ? ? ? 00 48 89 FB 48 "
       "8B 00 48 89 45 D0 44 8B 37",
       NO_OPS, 0, 0, SHVI_PS5_RVA_HEAP_LEAVE, "heap leave"}},
     0,
     0},
    /* pin(u32 holder[4], u64 object) (Xbox 0x14381A110). */
    {"script_pin",
     {{"55 48 89 E5 41 57 41 56 41 55 41 54 53 48 83 EC 18 4C 8B 3D ? ? ? ? 48 83 3D ? ? ? ? 00 49 89 F6 48 "
       "89 FB 49 8B 07",
       NO_OPS, 0, 0, SHVI_PS5_RVA_SCRIPT_PIN, "pin"}},
     0,
     0},
    /* unpin(u32 holder[4]) (Xbox 0x14205D410): `cmp dword [rdi], 0; jz` right after the prologue. */
    {"script_unpin",
     {{"55 48 89 E5 41 57 41 56 41 55 41 54 53 48 83 EC 18 4C 8B 2D ? ? ? ? 48 89 FB 49 8B 45 00 48 89 45 D0 "
       "83 3F 00 0F 84 ? ? ? ?",
       NO_OPS, 0, 0, SHVI_PS5_RVA_SCRIPT_UNPIN, "unpin"}},
     0,
     0},
    /* The program patcher, run last in link (Xbox 0x143E09610). */
    {"script_link_patch",
     {{"55 48 89 E5 41 57 41 56 41 55 41 54 53 48 83 E4 E0 48 81 EC 80 00 00 00 48 89 FB 48 8D 3D ? ? ? ? E8 "
       "? ? ? ? 8B 35 ? ? ? ?",
       NO_OPS, 0, 0, SHVI_PS5_RVA_LINK_PATCH, "program patcher"}},
     0,
     0},
    /* The ScriptStore (fwAssetStore type 89), from its static init, as on Xbox (SysV registers):
     * lea rdi, store; lea rsi, "ScriptStore"; mov edx, 89; mov ecx, 1. */
    {"script_store",
     {{"48 8D 3D ? ? ? ? 48 8D 35 ? ? ? ? BA 59 00 00 00 B9 01 00 00 00", {SHVI_ADD(3), SHVI_RIP(0)}, 0, 0,
       0x262122Aull, "ScriptStore static init"},
      {"48 8D 3D ? ? ? ? 48 8D 35 ? ? ? ? BA ? 00 00 00 B9 01 00 00 00 41 B9 31 00 00 00",
       {SHVI_ADD(3), SHVI_RIP(0)}, 0, 0, 0, "same, asset type id changed"}},
     0,
     0},

    /* ---- PAD: the scePadReadState import slot, from a caller ---- *
     * call stub -> the stub is `jmp [rip+slot]` (FF 25 rel32) -> the slot. Ops: to the call's rel32, Rip to
     * the stub, Add 2 to its rel32, Rip to the slot. Two callers, either will do. */
    {"pad_got_slot",
     {{"8B BF B0 05 00 00 85 FF 78 ? 48 8D B5 ? ? ? ? E8 ? ? ? ? 83 BB B0 05 00 00 00",
       {SHVI_ADD(18), SHVI_RIP(0), SHVI_ADD(2), SHVI_RIP(0)}, 0, 0, 0x84123ECull,
       "scePadReadState(handle = [rdi+5B0h], &data) caller"},
      {"89 C7 48 8D B5 ? ? ? ? E8 ? ? ? ? 85 C0 74 ? 8A 83", {SHVI_ADD(10), SHVI_RIP(0), SHVI_ADD(2), SHVI_RIP(0)},
       0, 0, 0x6F527F9ull, "the second caller"}},
     0,
     pad_slot_ok},

    /* ---- Scaleform/GFx HUD API (the sweep of the member-name strings confirms SetMember/Invoke) ---- */
    {"gfx_create_object",
     {{"55 48 89 E5 41 57 41 56 41 55 41 54 53 48 81 EC 78 02 00 00 48 8B 05 ? ? ? ? 44 89 C3 49 89 CE 49 89 "
       "D5 49 89 FC 48 8B 00",
       NO_OPS, 0, 0, SHVI_PS5_RVA_GFX_CREATE_OBJECT, "CreateObject"}},
     0,
     0},
    {"gfx_set_member",
     {{"55 48 89 E5 41 57 41 56 41 55 41 54 53 48 81 EC 68 04 00 00 48 8B 05 ? ? ? ? 48 89 8D 78 FB FF FF 49 "
       "89 D4 49 89 F5",
       NO_OPS, 0, 0, SHVI_PS5_RVA_GFX_SET_MEMBER, "SetMember"}},
     0,
     0},
    {"gfx_get_member",
     {{"55 48 89 E5 41 57 41 56 41 55 41 54 53 48 81 EC 98 00 00 00 48 8B 05 ? ? ? ? 48 89 8D 50 FF FF FF 49 "
       "89 D7 49 89 F6",
       NO_OPS, 0, 0, SHVI_PS5_RVA_GFX_GET_MEMBER, "GetMember"}},
     0,
     0},
    {"gfx_invoke",
     {{"55 48 89 E5 41 57 41 56 41 55 41 54 53 48 81 EC 18 01 00 00 48 8B 05 ? ? ? ? 4C 89 8D D0 FE FF FF 48 "
       "89 95 C0 FE FF FF",
       NO_OPS, 0, 0, SHVI_PS5_RVA_GFX_INVOKE, "Invoke"}},
     0,
     0},

    /* ---- flip-buffer overlay: the video-out globals, from the code that registers / reads them ---- */
    {"flip_buffer_table",
     {{FLIP_REGISTER, {SHVI_ADD(0x39), SHVI_RIP(0)}, 0, 0, FLIP_REGISTER_HINT, "lea r15, [table] (register)"},
      {FLIP_FRONT, {SHVI_ADD(0x18), SHVI_RIP(0)}, 0, 0, FLIP_FRONT_HINT, "lea rcx, [table] (front lookup)"}},
     0,
     0},
    {"flip_buffer_count",
     {{FLIP_REGISTER, {SHVI_ADD(0x32), SHVI_RIP(0)}, 0, 0, FLIP_REGISTER_HINT, "mov r8d, [count] (register)"}},
     0,
     0},
    {"flip_current_index",
     {{FLIP_FRONT, {SHVI_ADD(2), SHVI_RIP(0)}, 0, 0, FLIP_FRONT_HINT, "mov eax, [current] (front lookup)"}},
     0,
     0},
    {"flip_dims",
     {{FLIP_REGISTER, {SHVI_ADD(2), SHVI_RIP(0)}, 0, 0, FLIP_REGISTER_HINT, "mov ecx, [width] (register)"}},
     0,
     0},

    /* ---- GPU overlay: the game's script-graphics list (GTA V's DRAW_RECT/DRAW_SPRITE queue) ----
     * All anchored in the 15-arg sprite native (_0x9F47B86CD5A28148, a DRAW_SPRITE_WITH_UV shape), which is
     * the list's producer: it takes the native lock, looks the texture up, then appends an 80-byte item to
     * the update buffer (2 x 0x7D08 bytes, count at +0x7D00, 400 items). */
    {"native_lock",
     {{"48 8D 3D ? ? ? ? E8", {SHVI_ADD(3), SHVI_RIP(0)}, "native:VI_DRAW_SPRITE_BY_KEY", 0x40, 0,
       "lea rdi, [lock]; call acquire, after the argc guard"}},
     0,
     0},
    {"native_lock_acquire",
     {{"48 8D 3D ? ? ? ? E8", {SHVI_ADD(8), SHVI_RIP(0)}, "native:VI_DRAW_SPRITE_BY_KEY", 0x40, 0, "the acquire call"}},
     0,
     0},
    {"native_lock_release",
     {{"48 8D 3D ? ? ? ? 48 83 C4 78 5B 41 5C 41 5D 41 5E 41 5F 5D E9", {SHVI_ADD(22), SHVI_RIP(0)},
       "native:VI_DRAW_SPRITE_BY_KEY", 0x3E0, 0, "the epilogue's tail-jump to release"}},
     0,
     0},
    /* call lookup; test rax, rax; je; movsxd rcx, [index]; lea rbx, [list]; imul rdx, rcx, 7D08h */
#define GFX_LIST "E8 ? ? ? ? 48 85 C0 0F 84 ? ? ? ? 48 63 0D ? ? ? ? 48 8D 1D ? ? ? ? 48 69 D1 08 7D 00 00"
    {"txd_lookup",
     {{GFX_LIST, {SHVI_ADD(1), SHVI_RIP(0)}, "native:VI_DRAW_SPRITE_BY_KEY", 0xC0, 0,
       "texture*(u64 txdHash, u32 nameHash)"}},
     0,
     0},
    {"gfx_list_index",
     {{GFX_LIST, {SHVI_ADD(17), SHVI_RIP(0)}, "native:VI_DRAW_SPRITE_BY_KEY", 0xC0, 0, "int32 update-buffer index"}},
     0,
     0},
    {"gfx_list",
     {{GFX_LIST, {SHVI_ADD(24), SHVI_RIP(0)}, "native:VI_DRAW_SPRITE_BY_KEY", 0xC0, 0, "the two item buffers"}},
     0,
     0},
};
const int shvi_ps5_target_count = (int)(sizeof(shvi_ps5_targets) / sizeof(shvi_ps5_targets[0]));

void shvi_ps5_targets_apply(const shvi_scanner *sc, shvi_ps5_game_profile *p) {
    uint64_t cs;
    if (!p) return;
    p->native_disable_control = (uintptr_t)shvi_scanner_value(sc, "native_disable_control");
    cs = shvi_scanner_value(sc, "tick_callsite");
    p->tick_callsite = (uintptr_t)cs;
    p->tick_return = cs ? (uintptr_t)(cs + 5) : 0;
    p->frame_count = (uintptr_t)shvi_scanner_value(sc, "frame_count");

    p->script_call = (uintptr_t)shvi_scanner_value(sc, "script_call");
    p->tls_cur_thread = (int64_t)shvi_scanner_value(sc, "tls_cur_thread");
    p->script_heap_enter = (uintptr_t)shvi_scanner_value(sc, "script_heap_enter");
    p->script_heap_leave = (uintptr_t)shvi_scanner_value(sc, "script_heap_leave");
    p->script_pin = (uintptr_t)shvi_scanner_value(sc, "script_pin");
    p->script_unpin = (uintptr_t)shvi_scanner_value(sc, "script_unpin");
    p->script_link_patch = (uintptr_t)shvi_scanner_value(sc, "script_link_patch");
    p->script_store = (uintptr_t)shvi_scanner_value(sc, "script_store");

    p->pad_got_slot = (uintptr_t)shvi_scanner_value(sc, "pad_got_slot");

    p->gfx_create_object = (uintptr_t)shvi_scanner_value(sc, "gfx_create_object");
    p->gfx_set_member = (uintptr_t)shvi_scanner_value(sc, "gfx_set_member");
    p->gfx_get_member = (uintptr_t)shvi_scanner_value(sc, "gfx_get_member");
    p->gfx_invoke = (uintptr_t)shvi_scanner_value(sc, "gfx_invoke");

    p->flip_buffer_table = (uintptr_t)shvi_scanner_value(sc, "flip_buffer_table");
    p->flip_buffer_count = (uintptr_t)shvi_scanner_value(sc, "flip_buffer_count");
    p->flip_current_index = (uintptr_t)shvi_scanner_value(sc, "flip_current_index");
    p->flip_dims = (uintptr_t)shvi_scanner_value(sc, "flip_dims");

    p->native_lock = (uintptr_t)shvi_scanner_value(sc, "native_lock");
    p->native_lock_acquire = (uintptr_t)shvi_scanner_value(sc, "native_lock_acquire");
    p->native_lock_release = (uintptr_t)shvi_scanner_value(sc, "native_lock_release");
    p->txd_lookup = (uintptr_t)shvi_scanner_value(sc, "txd_lookup");
    p->gfx_list = (uintptr_t)shvi_scanner_value(sc, "gfx_list");
    p->gfx_list_index = (uintptr_t)shvi_scanner_value(sc, "gfx_list_index");
}
