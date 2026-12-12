/* ScriptHook VI PS5 — the game-address profile (the build-specific seam of the in-game model).
 *
 * The menu does NOT draw into the flip buffer. It does NOT mask pad bits. Instead it installs three
 * in-game hooks. It drives the game's own systems:
 *   - DRAW  : it builds AS3 display objects inside the game's Scaleform/GFx HUD movie (CreateObject /
 *             SetMember / GetMember / Invoke). So it gets the game's fonts, textures, and compositing.
 *   - PAD   : it hooks the scePadReadState import (GOT slot) to read raw buttons. It blocks the game. It
 *             calls the DISABLE_CONTROL_ACTION native handler for the overlapping actions each frame.
 *   - TICK  : it detours a call-site inside a native the game runs once per frame. This gives a
 *             script-thread context for the menu logic.
 *
 * A GAME ADDRESS reaches each one. The address is specific to one PS5 game build. This struct is the
 * complete list. The loader resolves every field from the running game's own bytes (payload/resolve.h with
 * the signature set payload/targets_ps5.c: native-id anchors, unique patterns, one pass over text when a
 * hint misses) and writes the result into the shared control page. The runtime and the hooks read it from
 * there. A field that does not resolve stays 0 and its path stays inert: the image still maps, the engine
 * still ticks, and the CPU-rasterizer draw path (runtime/draw.h) is the fallback.
 *
 * C and C++ compatible: the loader (payload/, C) fills it. The runtime (C++) reads it.
 */
#ifndef SHVI_PS5_GAME_PROFILE_H
#define SHVI_PS5_GAME_PROFILE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Bump this whenever the field layout changes. Then the loader and the mapped runtime cannot disagree
 * about the control page they share. ABI 2 added `frame_count` (the tick-dedup counter). ABI 3 added
 * `usleep_fn` (the game's sceKernelUsleep, for the decoupled runtime thread's poll sleep). ABI 4 added the
 * flip-buffer overlay globals. ABI 5 added `game_base` (the runtime binds native handlers from it). ABI 6
 * added `script_call` (the entry-detour tick site). ABI 7 added `syscall_gate` (a klog path independent of
 * the image's fragile libc dispatch pointers). ABI 8 added the async-spawn engine functions
 * (script_heap_enter/leave, script_pin/unpin, script_link_patch). ABI 9 added `script_store` (the program
 * registry the runtime walks to find a wrapper's program). ABI 10 added `tls_cur_thread` (the engine's
 * current-script-thread TLS offset, read from the game's code instead of a constant). ABI 11 added the GPU
 * overlay: the script-graphics list, its index, the native lock and the txd lookup (profile), and the
 * GPU-readable memory block the loader allocates (control page). */
#define SHVI_PS5_PROFILE_ABI 11

/* Size of the game's .text (RVA 0 .. this) in the analysed build. */
#define SHVI_PS5_TEXT_SIZE 0x8F692DCull
/* How far the loader's native-handler sweep reads (payload/resolve.c). The loader cannot learn
 * the running build's .text size (the kernel reports unmapped and non-text memory as present), so this is
 * the analysed size plus 25% for a larger build. Reading past .text is harmless: a match needs a handler
 * guard whose js target stores a known native id. */
#define SHVI_PS5_SWEEP_LIMIT (SHVI_PS5_TEXT_SIZE + SHVI_PS5_TEXT_SIZE / 4)

/* ---- RVAs of the analysed build (sub_story, SDK 7.00): HINTS, not the source of truth ----------------- *
 * The loader no longer adds these to game_base. The signature set (payload/targets_ps5.c) resolves every
 * profile field from the game's bytes; a function-start pattern uses the RVA below as its hint (the fast
 * path: check the bytes there, no scan), and tests/ps5/resolve_tests.cpp proves against the ELF that each
 * target resolves to exactly these values with every hint ignored. A different build only costs one pass
 * over text. Sources (2026-11-29):
 *   [tsv]   a crossmapped native-handler table (game-derived), ps5_rva column.
 *   [got]   a DT_JMPREL parse of a game-derived image (the import GOT slots).
 *   [derived] derived offline by cross-binary correlation. Confirm it at runtime before you rely on it. An
 *           offline RIP-xref sweep of the member-name strings also confirms the GFx SetMember/Invoke
 *           entries. Data-pointer fields that are not yet resolved stay TODO. */
#define SHVI_PS5_BUILD_SUBSTORY 0 /* TODO: the build id, for the sanity check */

/* Native handlers — called by address with a rage::ViNativeContext {args*, ret*, argc}. */
#define SHVI_PS5_RVA_DISABLE_CONTROL 0x6C32120ull /* [tsv] PAD::DISABLE_CONTROL_ACTION, verified-high argc3 */
#define SHVI_PS5_RVA_PLAYER_PED_ID   0x6C7C1D0ull /* [tsv+derived] PLAYER::PLAYER_PED_ID (tick anchor) */
#define SHVI_PS5_RVA_PLAY_SOUND      0x1F12970ull /* [derived] HUD sound-play fn, for nav feedback */
#define SHVI_PS5_RVA_SCRIPT_VM_RUN   0xF8ECA0ull  /* [anchor] script_vm_run (530-case switch @ +0xF8EDA9) */

/* Pad import GOT slot (JUMP_SLOT for NID YndgXqQVV7c = scePadReadState). */
#define SHVI_PS5_RVA_PAD_GOT_SLOT    0xA3EA780ull /* [got] */

/* Tick anchor (the fallback tick when the script_call detour cannot install) — not a hardcoded call-site:
 * the signature set anchors on the PLAYER_PED_ID handler (bound by its native id) and takes the call that
 * follows its argc guard, `lea rdi, [lock]; call lock_acquire` (target "tick_callsite"). PLAYER_PED_ID is
 * tiny and runs every frame; in the analysed build that call is at RVA 0x6C7C1FB and targets 0x1050. The
 * anchor fires many times per frame, so the tick thunk dedups on the frame counter and the menu still
 * ticks exactly once. */
#define SHVI_PS5_RVA_TICK_ANCHOR          0x6C7C1D0ull /* [tsv] PLAYER::PLAYER_PED_ID handler */

/* Frame counter — MISC::GET_FRAME_COUNT (handler 0x6BC4A40) returns the int32 at this RVA. The tick thunk
 * reads it. This collapses the anchor's many per-frame calls into a single runtime_frame (frame_at). */
#define SHVI_PS5_RVA_FRAME_COUNT 0xE799614ull /* [derived] int32 read by GET_FRAME_COUNT (SDWORD1 of 0xE799610) */

/* script_call(thread, fnRef*, argc, args*, ret*, retc) — the VM entry the game runs every script function
 * through (analysis task_port_rvas.md §1). An entry detour here ticks the runtime AFTER the game's own
 * script call returns, on a thread that carries the script context (so natives and, later, pinned spawns
 * run with the thread state they need) and at a clean boundary (not mid-native like the PLAYER_PED_ID
 * anchor, which destabilized the game). Prologue is plain push/mov/sub, no rip-relative, so the detour
 * engine steals it cleanly. SysV: (rdi thread, rsi fnRef, edx argc, rcx args, r8 ret, r9d retc). */
#define SHVI_PS5_RVA_SCRIPT_CALL 0x124F2D0ull /* [analysis] script_call entry (Xbox 0x143DE1F10) */

/* Async "script function" (spawn) support — the engine functions the Task<T> path calls, all from
 * task_port_rvas.md. CallFunction enters a script heap, runs script_call for the game's own ped/object/
 * vehicle wrapper (program 0x48391B87), then leaves the heap. PinObject/UnpinObject hold the returned Task
 * with a strong, script-owned handle so the runtime does not reclaim it. The link patcher is detoured so
 * the loader records each linked program's hash -> pointer (the wrapper's program must be known to call it).
 * These are build-specific; regenerate per game update. */
#define SHVI_PS5_RVA_HEAP_ENTER   0x124D160ull /* script-heap enter(u32 saved[2], u32 index) (Xbox 0x140644B10) */
#define SHVI_PS5_RVA_HEAP_LEAVE   0x124CCA0ull /* script-heap leave(u32 saved[2]) (Xbox 0x140644920) */
#define SHVI_PS5_RVA_SCRIPT_PIN   0x7C56F80ull /* pin(u32 holder[4], u64 object) (Xbox 0x14381A110) */
#define SHVI_PS5_RVA_SCRIPT_UNPIN 0x3927510ull /* unpin(u32 holder[4]) (Xbox 0x14205D410) */
#define SHVI_PS5_RVA_LINK_PATCH   0x8A8EED0ull /* the program patcher, run last in link (Xbox 0x143E09610) */
#define SHVI_PS5_RVA_SCRIPT_STORE 0xD82F518ull /* the ScriptStore (fwAssetStore type 89): all loaded programs */

/* ScriptStore slot-pool layout (from the re-patch sweep 0x54D73D0, program_enum.md), relative to the store
 * object. Walking it records every loaded program by hash, so the spawn path finds a wrapper's program even
 * when it linked before injection (the link detour only catches later (re)links). Each present slot's value
 * IS the program pointer; a program's name hash is at +0x10 and its resource-version u16 at +0x18 (== 111). */
#define SHVI_PS5_STORE_COUNT_OFF  0x10u /* u32 slot count */
#define SHVI_PS5_STORE_SLOTS_OFF  0x38u /* pointer to the slot array */
#define SHVI_PS5_STORE_STRIDE_OFF 0x40u /* u32 slot stride in bytes */
#define SHVI_PS5_STORE_BITMAP_OFF 0x58u /* pointer to the presence bitmap (bit idx = slot occupied) */
#define SHVI_PS5_PROGRAM_VERSION  111u  /* *(u16*)(program + 0x18) of a valid script program */

/* Engine TLS block (fs-relative) and script-object struct offsets for the spawn path (task_port_rvas.md
 * §2/§3). The frame runs on a game script thread, whose static TLS block holds these. The current script
 * thread lives at fs:0 - SHVI_PS5_TLS_CUR_THREAD; the instance is *(thread + SHVI_PS5_SCRIPT_INSTANCE_OFF).
 * The default script heap for a VM wrapper call is 2 (Xbox and PS5; the pooled Task type has a region in
 * heaps 1 and 2, and heap 1 crashed on Xbox). */
#define SHVI_PS5_TLS_CUR_THREAD   0x180u  /* analysed build; the runtime uses profile.tls_cur_thread (-this) */
#define SHVI_PS5_SCRIPT_INSTANCE_OFF 8u   /* instance object = *(thread + this) */
#define SHVI_PS5_THREAD_STATE_OFF 0x10u   /* thread state byte: set 1 (running) before the VM call */
#define SHVI_PS5_SPAWN_HEAP       2        /* the script heap a wrapper call runs under */

/* Scaleform / GFx HUD API — [derived]; SetMember/Invoke also confirmed by the offline sweep. */
#define SHVI_PS5_RVA_GFX_CREATE_OBJECT 0x1D4F9B0ull /* CreateObject(movie, outVal, className, argv, argc) */
#define SHVI_PS5_RVA_GFX_SET_MEMBER    0x1D4C170ull /* SetMember(movie, obj, name, valuePtr)  [sweep ✓] */
#define SHVI_PS5_RVA_GFX_GET_MEMBER    0x1D49810ull /* GetMember(movie, obj, name, outValPtr) */
#define SHVI_PS5_RVA_GFX_INVOKE        0x1D516D0ull /* Invoke(movie, obj, retPtr, method, argv, argc)  [sweep ✓] */

/* Game HUD-manager notification methods — [derived]; the singleton pointer itself is data (see below). */
#define SHVI_PS5_RVA_HUD_HELP          0x5312040ull /* help-text */
#define SHVI_PS5_RVA_HUD_FEED          0x5312B80ull /* feed / ticker */
#define SHVI_PS5_RVA_HUD_BIG_MESSAGE   0x5311C60ull /* centre big-message */
#define SHVI_PS5_RVA_HUD_OBJECTIVE     0x327A5C0ull /* objective text */

/* Data globals. The HUD-manager singleton is NOT known: the former candidate 0xA3E9FA8 ("first global the
 * help fn dereferences") is the __stack_chk_guard GOT slot every function reads (99,486 references), so
 * hud_manager_ptr stays 0 and the notify path stays off. hud_help/feed/big_message and native_play_sound
 * are unused by the runtime and unverified; the loader does not resolve them either. */
/* hud_movie_root stays 0. The game's Scaleform HUD is real: GFx CreateObject 0x1D4F9B0, the movie builder
 * around 0x1C8EA40 that references '_root'/'scaleform.gfx'. The display classes flash.display.Sprite and
 * TextField, and addChild/htmlText, are all present. But the live HUD GFx::Movie* is runtime data in .bss
 * (near the 0xEB6FED0 hint). It is 0 in the static image. FindHudMovie must walk it on the console. Until
 * then the Scaleform draw path stays inert and the CPU rasterizer draws. */
#define SHVI_PS5_RVA_HUD_MOVIE_ROOT  0x0ull /* runtime .bss pointer (near 0xEB6FED0); resolve on console */
#define SHVI_PS5_RVA_TXD_STORE       0x0ull /* runtime .bss pointer (near 0xEB923E8); resolve on console */

/* Flip-buffer overlay — the game's video-out globals. The runtime reads them live, because it is
 * in-process. The menu is CPU-composited into the scan-out buffer. payload/probe.c found them on 4K
 * output. Re-probe if the title updates or the output mode changes (see [[ps5-flip-buffer-tiling]]). */
#define SHVI_PS5_RVA_FLIP_BUFFER_TABLE 0xE3BEE20ull /* buffer table, 32 bytes/entry, buffer VA at offset 0 */
#define SHVI_PS5_RVA_FLIP_BUFFER_COUNT 0xE7BBAC4ull /* uint32 count of registered buffers */
#define SHVI_PS5_RVA_FLIP_CURRENT_INDEX 0xE7BB968ull /* uint32 index of the buffer on screen now (front) */
#define SHVI_PS5_RVA_FLIP_DIMS         0xE7BBA84ull /* uint64: width (low 32) x height (high 32) */
#define SHVI_PS5_FLIP_TABLE_STRIDE     32u          /* bytes per buffer-table entry */
/* uint32 scan-out pixel format, 16 bytes after the dims (DXGI numbering): 28 R8G8B8A8_UNORM on SDR output
 * (probe, 2026-11-27), 24 R10G10B10A2_UNORM on HDR output (2026-12-12, ps5-01.002.001). */
#define SHVI_PS5_FLIP_FORMAT_OFFSET    0x10u

/* Magic at the head of the control page. It identifies a SHVI control page. It
 * also works as the "already loaded" guard. */
#define SHVI_PS5_CTRL_MAGIC 0x3249565348535356ull /* "SVSHSVI2" LE-ish; any distinct 8 bytes */

/* All addresses are absolute runtime addresses in the game process (0 = unresolved). They are grouped by
 * the subsystem that uses them. */
typedef struct shvi_ps5_game_profile {
    uint32_t abi;        /* == SHVI_PS5_PROFILE_ABI */
    uint32_t build;      /* game build id, for logging / sanity */

    /* ---- Scaleform / GFx HUD draw ------------------------------------------------------------------ *
     * Argument order is given per field. Every field takes the HUD movie handle as the first argument. */
    uintptr_t gfx_create_object; /* CreateObject(movie, outVal, "flash.display.Sprite"/Shape/TextField/..) */
    uintptr_t gfx_set_member;    /* SetMember(movie, obj, name, valuePtr) : x,y,width,height,alpha,htmlText.. */
    uintptr_t gfx_get_member;    /* GetMember(movie, obj, name, outValPtr) : textWidth, textHeight */
    uintptr_t gfx_invoke;        /* Invoke(movie, obj, retPtr, method, argsPtr, argc) : addChild, graphics.* */
    uintptr_t hud_movie_root;    /* where the HUD movie list walk starts (find_hud); 0 => no movie found */
    uintptr_t txd_store;         /* texture-dictionary store base, to gate img:// loads on a loaded dict */

    /* ---- Native handler invocation (control blocking, sounds, feature natives) ---------------------- *
     * A handler is called by address with a rage::ViNativeContext {args*, ret*, argc}. */
    uintptr_t native_disable_control; /* DISABLE_CONTROL_ACTION(group, control, disableRelated) */
    uintptr_t native_play_sound;      /* the HUD/sound play native, for nav feedback */

    /* ---- Game notifications (optional; the game's own HUD manager) ---------------------------------- */
    uintptr_t hud_manager_ptr;   /* *address of the HUD-manager singleton (NULL until the HUD is up) */
    uintptr_t hud_help;          /* help-text method */
    uintptr_t hud_feed;          /* feed / ticker method */
    uintptr_t hud_big_message;   /* centre big-message method */

    /* ---- Hook sites (installed by the loader with the detour engine) -------------------------------- */
    uintptr_t frame_count;       /* abs addr of the int32 frame counter; the tick thunk dedups on it (0 => no dedup) */
    uintptr_t pad_got_slot;      /* GOT entry for scePadReadState; swapped to the pad hook thunk */
    uintptr_t tick_callsite;     /* a `call rel32` inside a once-per-frame native; detoured to the tick thunk */
    uintptr_t tick_return;       /* where the tick trampoline jumps back to (callsite + 5, or the callee) */
    uintptr_t script_call;       /* script_call entry; an entry detour ticks after the game's script call */
    uintptr_t flip_hook_slot;    /* the HUD "acquire"/present callback slot, if the draw path needs a flip tick */

    /* ---- Async spawn (Task<T>): the engine functions the script-function/pin ABI calls --------------- */
    uintptr_t script_heap_enter; /* enter a script heap around a wrapper call */
    uintptr_t script_heap_leave; /* leave it */
    uintptr_t script_pin;        /* pin a returned Task object (strong, script-owned handle) */
    uintptr_t script_unpin;      /* release a pin */
    uintptr_t script_link_patch; /* the program patcher; the loader detours it to record linked programs */
    uintptr_t script_store;      /* the ScriptStore; the runtime walks it to record every loaded program */

    /* ---- Flip-buffer overlay (video-out globals, read live by the in-process runtime) --------------- */
    uintptr_t flip_buffer_table; /* abs addr of the buffer table (32 B/entry, VA at offset 0) */
    uintptr_t flip_buffer_count; /* abs addr of the uint32 registered-buffer count */
    uintptr_t flip_current_index;/* abs addr of the uint32 on-screen buffer index (front) */
    uintptr_t flip_dims;         /* abs addr of the uint64 width(lo)/height(hi) */

    /* ---- Engine TLS (read from the game's own `mov r14, [r12+off]` around the VM call) --------------- */
    int64_t tls_cur_thread;      /* fs:0-relative offset of the current script thread (-0x180); 0 = unknown */

    /* ---- GPU overlay (runtime/gpu_overlay.h): the game's script-graphics list --------------------------- */
    uintptr_t gfx_list;            /* two 0x7D08-byte buffers of 80-byte items, count u32 at +0x7D00 */
    uintptr_t gfx_list_index;      /* int32: the buffer the update (script) side appends to */
    uintptr_t native_lock;         /* the lock every native handler holds while it runs */
    uintptr_t native_lock_acquire; /* void(lock*) */
    uintptr_t native_lock_release; /* void(lock*) */
    uintptr_t txd_lookup;          /* texture*(u64 txdHash, u32 nameHash): a live texture to clone */
} shvi_ps5_game_profile;

/* Layout of the shared control page. The loader allocates it in the game. The kernel places it, and the
 * loader passes the address to the runtime. The loader fills `magic`, `profile`, and the entry thunks.
 * The in-game hooks read them. It is POD and fixed-size on purpose. */
typedef struct shvi_ps5_control_page {
    uint64_t magic;                   /* SHVI_PS5_CTRL_MAGIC once installed */
    uint64_t image_base;              /* base the mod image was mapped at */
    uint64_t runtime_start;           /* &shvi_ps5_runtime_start in the image */
    uint64_t runtime_frame;           /* &shvi_ps5_runtime_frame */
    uint64_t runtime_pad;             /* &shvi_ps5_runtime_pad */
    uint64_t runtime_draw_scaleform;  /* &shvi_ps5_runtime_draw_scaleform (the GFx backend entry) */
    shvi_ps5_game_profile profile;    /* the resolved game addresses above */

    /* ---- hook-saved originals (the loader writes these at install; the thunks read them) ----------- *
     * They are here, not in the profile, because they are runtime state of one install, not build data. */
    uint64_t pad_original;   /* the scePadReadState the pad GOT slot held, called through by the pad thunk */
    uint64_t tick_callee;    /* the original callee at tick_callsite, tail-called by the tick thunk */
    uint64_t frame_id;       /* the tick thunk bumps this; drives shvi_ps5_runtime_frame_at de-duplication */
    uint64_t usleep_fn;      /* the game's sceKernelUsleep(microseconds); the decoupled runtime thread polls
                              * the tick's frame signal and calls runtime_frame off the game's hot thread,
                              * sleeping through this between polls (0 => the thread falls back to a spin) */
    uint64_t syscall_gate;   /* a `syscall; ret` in libkernel (getpid + 0xa): the runtime makes klog writes
                              * through it, so logging does not depend on the image's libc dispatch pointers
                              * (which the frame work has been seen to clobber). 0 => klog via the SDK path */
    uint32_t installed;      /* bit mask of installed hooks (SHVI_PROF_* from profile.h), for uninstall */
    uint32_t _pad;
    uint64_t game_base;      /* the game eboot's load address (RVA 0); native handlers are game_base + RVA */
    uint64_t gpu_mem;        /* CPU-RW + GPU-readable direct memory for the GPU overlay (0 = none: the overlay
                              * stays off and the flip-buffer overlay draws instead) */
    uint64_t gpu_mem_size;   /* bytes at gpu_mem */
} shvi_ps5_control_page;

#ifdef __cplusplus
}
#endif
#endif /* SHVI_PS5_GAME_PROFILE_H */
