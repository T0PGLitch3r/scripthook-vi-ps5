// ScriptHook VI PS5 — the in-game hook entry thunks.
//
// The loader installs two hooks that enter the runtime (platforms/ps5/payload/hooks.c):
//
//   PAD  : the loader swaps the scePadReadState import GOT slot to shvi_ps5_pad_thunk. The thunk calls the
//          original scePadReadState (saved in the control page). Then it hands the button mask to
//          shvi_ps5_runtime_pad. It writes back what the game should still see. So the menu claims its
//          own buttons without the game feeling them.
//   TICK : the loader redirects a `call rel32` inside a once-per-frame native to shvi_ps5_tick_thunk. The
//          thunk ticks the runtime once. Then it tail-calls the original callee (saved by the loader in
//          shvi_ps5_tick_callee), so the game's control flow is unchanged.
//
// The thunks live in the mapped runtime image. They are exported (shvi_ps5_*), so the loader can resolve
// their addresses. They read the control page through shvi_ps5_runtime_ctrl (runtime.cpp). The tick thunk
// is naked x86-64 asm. It must leave the callee's arguments and stack exactly as the game set them. So it
// is built only for the console. The host dry run never installs hooks.
#include "game_profile.h"
#include "runtime.h"

#include <atomic>
#include <cstdint>

// Defined in runtime.cpp. The loader writes the control-page game address here before runtime_start.
extern "C" shvi_ps5_control_page* shvi_ps5_runtime_ctrl;

// The tick thunk calls this on every anchor hit, on the game script thread calling PLAYER_PED_ID. It reads
// the game's frame counter (profile.frame_count) and hands it to shvi_ps5_runtime_tick, which runs the
// engine frame here once per frame (natives need this thread's script context). SHVI_PS5_TICK_DECOUPLED
// builds instead PUBLISH the id with shvi_ps5_runtime_signal for the runtime thread (natives then return
// zeros). If the frame counter is unresolved (0), a monotonically increasing id stands in. Exported, so
// the naked-asm thunk can reach it with a direct call.
extern "C" void shvi_ps5_tick_enter(void) {
#if defined(SHVI_TICK_DIAG_NOOP)
    // Diagnostic build (-DSHVI_TICK_DIAG_NOOP): the tick thunk still fires and tail-calls the original
    // callee, but it publishes nothing. This isolates the hook mechanism (stub -> thunk -> tail-call) from
    // the per-frame runtime work. It tells which one destabilizes the game on hardware.
    return;
#endif
    shvi_ps5_control_page* ctrl = shvi_ps5_runtime_ctrl;
    std::uint64_t id;
    if (ctrl && ctrl->profile.frame_count) {
        id = *reinterpret_cast<const volatile std::uint32_t*>(
            static_cast<std::uintptr_t>(ctrl->profile.frame_count));
    } else {
        static std::atomic<std::uint64_t> fallback{0};
        id = fallback.fetch_add(1, std::memory_order_relaxed) + 1;
    }
#if defined(SHVI_PS5_TICK_DECOUPLED)
    shvi_ps5_runtime_signal(id);
#else
    shvi_ps5_runtime_tick(id);
#endif
}

// The original callee the tick thunk tail-calls. The loader fills it at install time. It is kept as a
// dedicated symbol, not only the control-page field, so the asm thunk can reach it with one rip-relative
// load. Exported (shvi_ps5_*).
extern "C" std::uint64_t shvi_ps5_tick_callee = 0;

// The script_call entry detour's trampoline (the loader allocates it in the game and writes its address
// here). It runs script_call's stolen prologue, then jumps into the rest of script_call, which returns to
// our thunk. So calling it is calling the original script_call. The loader fills it before it patches the
// entry. Exported (shvi_ps5_*), so the naked-asm thunk can reach it rip-relative.
extern "C" std::uint64_t shvi_ps5_scriptcall_tramp = 0;

// The game script thread of the script_call the tick is riding (its first argument, rdi). The thunk saves
// it before calling the original (which clobbers rdi), so the spawn path can run its own wrapper call on a
// genuine script thread -- the same trick as the Windows t_tickThread. Exported (shvi_ps5_*).
extern "C" std::uint64_t shvi_ps5_tick_thread = 0;

// The program patcher's detour trampoline (loader-filled), called by the link thunk to run the original
// patcher. And the recorder the link thunk calls to note each linked program (runtime.cpp / script_ps5).
extern "C" std::uint64_t shvi_ps5_link_tramp = 0;
extern "C" void shvi_ps5_record_program(std::uint64_t program);

#if defined(SHVI_PLATFORM_PS5)
// The script_call entry detour's thunk. The game's patched `script_call` entry jumps here with the six
// script_call arguments still in their SysV registers. It calls the original (the trampoline), then ticks
// the runtime once per frame ON THIS THREAD -- a game script thread, at the clean boundary right after a
// script function returns, where the natives the frame runs have the script context they need. Then it
// returns script_call's result to the caller. shvi_ps5_tick_enter does the once-per-frame dedup and the
// gate. Re-entry is cheap: a second call this frame hits the frame-id dedup and returns at once.
extern "C" void shvi_ps5_scriptcall_thunk(void);
__asm__(
    ".text\n"
    ".p2align 4\n"
    ".globl shvi_ps5_scriptcall_thunk\n"
    ".type shvi_ps5_scriptcall_thunk,@function\n"
    "shvi_ps5_scriptcall_thunk:\n"
    // We reach here by `jmp` from the patched entry, so rsp is as the game's `call script_call` left it
    // (16-aligned + 8). Calling the trampoline would push one more return address and run the original
    // script_call body 8 bytes out of phase -- its aligned SSE/AVX stack accesses then fault (SIGBUS in
    // the VM). `sub $8` restores the phase so the original runs exactly as if the game had called it.
    "    mov  %rdi, shvi_ps5_tick_thread(%rip)\n" // capture the script thread before the call clobbers rdi
    "    sub  $8, %rsp\n"                         // compensate the extra return address of the call below
    "    call *shvi_ps5_scriptcall_tramp(%rip)\n" // run the original script_call; rax = its result
    "    add  $8, %rsp\n"                         // undo the compensation
    // Keep every register a result can come back in (rax:rdx, xmm0:xmm1), not just rax: the C++ tick below
    // is free to clobber all of them, and a caller that reads rdx or xmm0 would see our values.
    // rsp%16 == 8 here; 56 bytes makes it 16-aligned for the call.
    "    sub  $56, %rsp\n"
    "    mov  %rax, 0(%rsp)\n"
    "    mov  %rdx, 8(%rsp)\n"
    "    movdqu %xmm0, 16(%rsp)\n"
    "    movdqu %xmm1, 32(%rsp)\n"
    "    call shvi_ps5_tick_enter\n"              // tick once this frame, on this game script thread
    "    movdqu 32(%rsp), %xmm1\n"
    "    movdqu 16(%rsp), %xmm0\n"
    "    mov  8(%rsp), %rdx\n"
    "    mov  0(%rsp), %rax\n"
    "    add  $56, %rsp\n"
    "    ret\n"                                   // return to script_call's caller
    ".size shvi_ps5_scriptcall_thunk, .-shvi_ps5_scriptcall_thunk\n");
#endif  // SHVI_PLATFORM_PS5

// scePadReadState(int handle, ScePadData* data): ScePadData's first field is `uint32_t buttons`. So the
// button mask is *(uint32_t*)data. Returns the original call's result (>=0 is the number of states read).
// On failure or a null control page, it leaves the buttons untouched.
extern "C" int shvi_ps5_pad_thunk(int handle, void* data) {
    shvi_ps5_control_page* ctrl = shvi_ps5_runtime_ctrl;
    using PadReadFn = int (*)(int, void*);
    int rc = -1;
    if (ctrl && ctrl->pad_original) {
        rc = reinterpret_cast<PadReadFn>(static_cast<std::uintptr_t>(ctrl->pad_original))(handle, data);
    }
    if (rc >= 0 && data) {
        std::uint32_t* buttons = static_cast<std::uint32_t*>(data);
        *buttons = shvi_ps5_runtime_pad(*buttons);
    }
    return rc;
}

#if defined(SHVI_PLATFORM_PS5)
// The tick entry thunk. The game's rewritten `call shvi_ps5_tick_thunk` reaches it:
//   - save the caller-clobbered registers (the callee's integer arguments live here),
//   - keep the stack 16-aligned across `call shvi_ps5_tick_enter` (ticks the menu once this frame),
//   - restore the registers and stack exactly as the game left them,
//   - tail-jump to the saved original callee, which then returns straight to the game.
// This runs once per frame. So a plain runtime_frame (no frame-id de-duplication) is correct.
extern "C" void shvi_ps5_tick_thunk(void);
__asm__(
    ".text\n"
    ".p2align 4\n"
    ".globl shvi_ps5_tick_thunk\n"
    ".type shvi_ps5_tick_thunk,@function\n"
    "shvi_ps5_tick_thunk:\n"
    "    push %rdi\n"
    "    push %rsi\n"
    "    push %rdx\n"
    "    push %rcx\n"
    "    push %r8\n"
    "    push %r9\n"
    "    push %r10\n"
    "    push %r11\n"
    "    sub  $8, %rsp\n"          // 8 pushes keep rsp%16==8; this makes it 16-aligned for the call
    "    call shvi_ps5_tick_enter\n"
    "    add  $8, %rsp\n"
    "    pop  %r11\n"
    "    pop  %r10\n"
    "    pop  %r9\n"
    "    pop  %r8\n"
    "    pop  %rcx\n"
    "    pop  %rdx\n"
    "    pop  %rsi\n"
    "    pop  %rdi\n"
    "    jmp  *shvi_ps5_tick_callee(%rip)\n"
    ".size shvi_ps5_tick_thunk, .-shvi_ps5_tick_thunk\n");

// The program-patcher detour thunk. The game runs the patcher last in a program's link, and again in a
// re-patch sweep over every stored program, so it is the point at which a program is fully linked. The
// loader detours the patcher's entry to here (via a near stub). This records the program (its hash ->
// pointer) so the spawn path can find the wrapper's program, then runs the original patcher so the program
// is still patched. The patcher is `void(program*)` (rdi = program).
extern "C" void shvi_ps5_link_thunk(void);
__asm__(
    ".text\n"
    ".p2align 4\n"
    ".globl shvi_ps5_link_thunk\n"
    ".type shvi_ps5_link_thunk,@function\n"
    "shvi_ps5_link_thunk:\n"
    // Save every integer argument register, not only rdi: the recorder is C++ and clobbers rsi..r9, and the
    // patcher must get exactly what the game passed. 6 pushes keep rsp%16 == 8; sub 8 aligns the call.
    "    push %rdi\n"
    "    push %rsi\n"
    "    push %rdx\n"
    "    push %rcx\n"
    "    push %r8\n"
    "    push %r9\n"
    "    sub  $8, %rsp\n"
    "    call shvi_ps5_record_program\n"       // record_program(rdi = program); aligned
    "    add  $8, %rsp\n"
    "    pop  %r9\n"
    "    pop  %r8\n"
    "    pop  %rcx\n"
    "    pop  %rdx\n"
    "    pop  %rsi\n"
    "    pop  %rdi\n"                          // the program (and the rest) for the original
    "    sub  $8, %rsp\n"                      // compensate the trampoline call's return address
    "    call *shvi_ps5_link_tramp(%rip)\n"    // run the original patcher(program)
    "    add  $8, %rsp\n"
    "    ret\n"
    ".size shvi_ps5_link_thunk, .-shvi_ps5_link_thunk\n");
#endif  // SHVI_PLATFORM_PS5
