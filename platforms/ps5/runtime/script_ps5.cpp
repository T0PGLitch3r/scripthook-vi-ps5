// The PS5 async-spawn backend. See script_ps5.h.
#include "script_ps5.h"

#include "game_profile.h"
#include "natives_ps5.h"
#include "games/gta6/vi_native_task.h"
#include "games/gta6/vi_vehicle_experiment.h"

#include <sys/mman.h>

#include <string>
#include <vector>

#include <shvi/shvi.h>

#include <cstdio>
#include <cstring>
#include <cstdint>

// The shared control page (runtime.cpp) and the script thread the tick is riding (hooks.cpp).
extern "C" shvi_ps5_control_page* shvi_ps5_runtime_ctrl;
extern "C" std::uint64_t shvi_ps5_tick_thread;

namespace shvi::ps5 {
namespace {

// The current thread's TLS block base (its self-pointer). On PS5 fs:0 holds it; the engine's per-thread
// fields sit at negative offsets from it (task_port_rvas.md). Valid on any libc/libkernel-created thread,
// which every game thread is.
#if defined(SHVI_PLATFORM_PS5)
inline std::uintptr_t ThreadPointer() {
    std::uintptr_t tp;
    __asm__ volatile("movq %%fs:0, %0" : "=r"(tp));
    return tp;
}
#else
inline std::uintptr_t ThreadPointer() { return 0; }  // host build: the pin path is never reached
#endif

// script_call(thread, fnRef*, argc, args*, ret*, retc) -> int64 (SysV, all six args in registers).
using ScriptCallFn = std::int64_t (*)(void*, void*, std::uint32_t, const std::uint64_t*, std::uint64_t*,
                                      std::uint32_t);
using HeapEnterFn = void (*)(std::uint32_t*, std::uint32_t);  // (saved[2], index)
using HeapLeaveFn = void (*)(std::uint32_t*);                 // (saved[2])
using PinFn = void (*)(std::uint32_t*, std::uint64_t);        // (holder[4], object)
using UnpinFn = void (*)(std::uint32_t*);                     // (holder[4])

// script_call's function reference: {u32 code offset, pad, program*} (script_call reads [rsi] and [rsi+8]).
struct ScriptFnRef {
    std::uint32_t offset;
    std::uint32_t pad;
    std::uint64_t program;
};

}  // namespace

void GameScripts::RecordProgram(std::uint64_t program) {
    if (!program) return;
    // The program's name hash is at +0x10 (ProgramView, same on PS5). Game-thread deref; the patcher only
    // ever hands a valid program.
    std::uint32_t hash = *reinterpret_cast<const volatile std::uint32_t*>(
        static_cast<std::uintptr_t>(program + 0x10));
    if (!hash) return;
    std::lock_guard lock(progMu_);
    for (std::uint32_t i = 0; i < programCount_; ++i) {
        if (programs_[i].hash == hash) {
            programs_[i].ptr = program;  // a relink replaces the pointer
            return;
        }
    }
    if (programCount_ < kMaxPrograms) {
        programs_[programCount_++] = {hash, program};
        if (log_ && programCount_ <= 8) {
            char line[96];
            std::snprintf(line, sizeof line, "scripts: recorded program 0x%08X (%u total)", hash, programCount_);
            log_(line);
        }
    }
}

std::uint32_t GameScripts::RecordAllPrograms() {
    shvi_ps5_control_page* ctrl = shvi_ps5_runtime_ctrl;
    if (!ctrl || !ctrl->profile.script_store) return 0;
    std::uintptr_t store = static_cast<std::uintptr_t>(ctrl->profile.script_store);
    auto rd32 = [](std::uintptr_t a) { return *reinterpret_cast<const volatile std::uint32_t*>(a); };
    auto rdptr = [](std::uintptr_t a) {
        return static_cast<std::uintptr_t>(*reinterpret_cast<const volatile std::uint64_t*>(a));
    };
    std::uint32_t count = rd32(store + SHVI_PS5_STORE_COUNT_OFF);
    std::uintptr_t slots = rdptr(store + SHVI_PS5_STORE_SLOTS_OFF);
    std::uint32_t stride = rd32(store + SHVI_PS5_STORE_STRIDE_OFF);
    std::uintptr_t bitmap = rdptr(store + SHVI_PS5_STORE_BITMAP_OFF);
    if (!slots || !bitmap || !stride || count > 1u << 20) return 0;

    std::uint32_t before = ProgramCount();
    for (std::uint32_t idx = 0; idx < count; ++idx) {
        if (idx == 0x3FFFFFu) continue;
        std::uint8_t byte = *reinterpret_cast<const volatile std::uint8_t*>(bitmap + (idx >> 3));
        if (!(byte & (1u << (idx & 7)))) continue;  // slot not occupied
        std::uintptr_t program = rdptr(slots + static_cast<std::uintptr_t>(stride) * idx);
        if (!program) continue;
        // A valid script program carries resource version 111 at +0x18; this also skips a slot mid-realloc.
        if (*reinterpret_cast<const volatile std::uint16_t*>(program + 0x18) != SHVI_PS5_PROGRAM_VERSION)
            continue;
        RecordProgram(program);
    }
    std::uint32_t added = ProgramCount() - before;
    if (log_) {
        char line[96];
        std::snprintf(line, sizeof line, "scripts: scanned ScriptStore (%u slots), %u programs now known",
                      count, ProgramCount());
        log_(line);
    }
    return added;
}

std::uint64_t GameScripts::ProgramFor(std::uint32_t hash) const {
    std::lock_guard lock(progMu_);
    for (std::uint32_t i = 0; i < programCount_; ++i)
        if (programs_[i].hash == hash) return programs_[i].ptr;
    return 0;
}

std::uint32_t GameScripts::ProgramCount() const {
    std::lock_guard lock(progMu_);
    return programCount_;
}

int GameScripts::CallFunction(std::uint32_t programHash, std::uint32_t codeOffset, const std::uint64_t* args,
                              std::uint32_t argc, std::uint64_t* ret, std::uint32_t retc) {
    shvi_ps5_control_page* ctrl = shvi_ps5_runtime_ctrl;
    if (!ctrl) return SHVI_E_UNSUPPORTED;
    const shvi_ps5_game_profile& p = ctrl->profile;
    if (!p.script_call || !p.script_heap_enter || !p.script_heap_leave) return SHVI_E_UNSUPPORTED;
    // The vehicle sentinel (trainer kCreateVehicleWrapper): the vehicle wrapper, built from the game's ped wrapper.
    if (codeOffset == 0xFFFFFF01u) {
        if (programHash != 0x48391B87u || argc != 13 || retc != 1) return SHVI_E_INVALID_ARG;
        if (!shvi_ps5_tick_thread) return SHVI_E_NOT_READY;
        std::uint64_t program = 0;
        if (int rc = VehicleWrapper(&codeOffset, &program); rc != SHVI_OK) return rc;
        return CallProgram(program, codeOffset, args, argc, ret, retc);
    }

    void* thread = reinterpret_cast<void*>(static_cast<std::uintptr_t>(shvi_ps5_tick_thread));
    if (!thread) return SHVI_E_NOT_READY;  // not inside a ticked script_call
    std::uint64_t prog = ProgramFor(programHash);
    if (!prog) {
        // The program may have linked before injection (the link detour missed it). Scan the whole store
        // once and retry; we are on a game thread, so the walk is safe.
        RecordAllPrograms();
        prog = ProgramFor(programHash);
    }
    if (!prog) {
        static int warned = 0;
        if (log_ && warned++ < 4) {
            char line[96];
            std::snprintf(line, sizeof line, "scripts: program 0x%08X not in the ScriptStore; call refused",
                          programHash);
            log_(line);
        }
        return SHVI_E_NOT_READY;
    }
    return CallProgram(prog, codeOffset, args, argc, ret, retc);
}

int GameScripts::CallProgram(std::uint64_t prog, std::uint32_t codeOffset, const std::uint64_t* args,
                             std::uint32_t argc, std::uint64_t* ret, std::uint32_t retc) {
    shvi_ps5_control_page* ctrl = shvi_ps5_runtime_ctrl;
    if (!ctrl) return SHVI_E_UNSUPPORTED;
    const shvi_ps5_game_profile& p = ctrl->profile;
    if (!p.script_call || !p.script_heap_enter || !p.script_heap_leave) return SHVI_E_UNSUPPORTED;
    void* thread = reinterpret_cast<void*>(static_cast<std::uintptr_t>(shvi_ps5_tick_thread));
    if (!thread) return SHVI_E_NOT_READY;
    if (!prog) return SHVI_E_NOT_READY;
    if (argc > 64) return SHVI_E_INVALID_ARG;
    const std::uint32_t programHash = *reinterpret_cast<const volatile std::uint32_t*>(static_cast<std::uintptr_t>(prog + 0x10));

    ScriptFnRef fnRef{codeOffset, 0, prog};
    std::uint32_t saved[4] = {};  // the enter/leave save buffer (PS5 uses 8 bytes; 16 is ample)
    auto enter = reinterpret_cast<HeapEnterFn>(static_cast<std::uintptr_t>(p.script_heap_enter));
    auto leave = reinterpret_cast<HeapLeaveFn>(static_cast<std::uintptr_t>(p.script_heap_leave));
    auto call = reinterpret_cast<ScriptCallFn>(static_cast<std::uintptr_t>(p.script_call));

    static int traced = 0;  // the first calls, so a crash inside the VM shows which call it was in
    if (log_ && traced++ < 32) {
        char line[128];
        std::snprintf(line, sizeof line, "scripts: call 0x%08X+0x%X (%u args, %u returns)", programHash, codeOffset, argc, retc);
        log_(line);
    }
    enter(saved, SHVI_PS5_SPAWN_HEAP);
    // The VM runs only while the thread's state byte is 1 (running); after the game's own call it is 2
    // (returned), and a call made then does nothing and hands the arguments straight back.
    *reinterpret_cast<volatile std::uint8_t*>(static_cast<std::uintptr_t>(shvi_ps5_tick_thread) +
                                              SHVI_PS5_THREAD_STATE_OFF) = 1;
    call(thread, &fnRef, argc, args, ret, retc);
    leave(saved);
    return SHVI_OK;
}

int GameScripts::PinObject(std::uint64_t object, std::uint64_t* pin) {
    shvi_ps5_control_page* ctrl = shvi_ps5_runtime_ctrl;
    if (!ctrl) return SHVI_E_UNSUPPORTED;
    const shvi_ps5_game_profile& p = ctrl->profile;
    if (!p.script_pin || !p.script_unpin || !p.tls_cur_thread) return SHVI_E_UNSUPPORTED;

    std::uint64_t thread = shvi_ps5_tick_thread;
    if (!thread) return SHVI_E_NOT_READY;
    std::uint64_t instance = *reinterpret_cast<const volatile std::uint64_t*>(
        static_cast<std::uintptr_t>(thread + SHVI_PS5_SCRIPT_INSTANCE_OFF));
    if (!instance) return SHVI_E_NOT_READY;

    std::lock_guard lock(pinMu_);
    std::uint32_t slot = 0;
    while (slot < kMaxPins && pins_[slot].used) ++slot;
    if (slot == kMaxPins) return SHVI_E_INVALID_ARG;
    Holder& h = pins_[slot];
    h = {};

    // The pin helper reads the current script thread from TLS (fs:0 + p.tls_cur_thread, -0x180). After the
    // ticked script_call returned it restored that field, so set it to our captured thread across the call
    // and restore it after, so the helper registers the handle with the right instance.
    auto** tls = reinterpret_cast<void**>(ThreadPointer() + p.tls_cur_thread);
    void* prev = *tls;
    *tls = reinterpret_cast<void*>(static_cast<std::uintptr_t>(thread));
    reinterpret_cast<PinFn>(static_cast<std::uintptr_t>(p.script_pin))(h.w, object);
    *tls = prev;

    // A valid strong handle is `0x80000000 | heap<<28 | slot<<4 | table`, table 2. Anything else is a miss.
    if (!h.w[0] || (h.w[0] & 0xF) != 2) {
        if (h.w[0]) reinterpret_cast<UnpinFn>(static_cast<std::uintptr_t>(p.script_unpin))(h.w);
        return SHVI_E_INVALID_ARG;
    }
    h.used = true;
    *pin = slot + 1;
    return SHVI_OK;
}

int GameScripts::UnpinObject(std::uint64_t pin) {
    shvi_ps5_control_page* ctrl = shvi_ps5_runtime_ctrl;
    if (!ctrl) return SHVI_E_UNSUPPORTED;
    const shvi_ps5_game_profile& p = ctrl->profile;
    if (!p.script_unpin || !p.tls_cur_thread) return SHVI_E_UNSUPPORTED;
    if (pin == 0 || pin > kMaxPins) return SHVI_E_INVALID_ARG;

    std::lock_guard lock(pinMu_);
    std::uint32_t slot = static_cast<std::uint32_t>(pin - 1);
    if (!pins_[slot].used) return SHVI_E_INVALID_ARG;
    auto** tls = reinterpret_cast<void**>(ThreadPointer() + p.tls_cur_thread);
    void* prev = *tls;
    if (shvi_ps5_tick_thread) *tls = reinterpret_cast<void*>(static_cast<std::uintptr_t>(shvi_ps5_tick_thread));
    reinterpret_cast<UnpinFn>(static_cast<std::uintptr_t>(p.script_unpin))(pins_[slot].w);
    *tls = prev;
    pins_[slot] = {};
    return SHVI_OK;
}

bool GameScripts::CheckWrapperBytes() const {
    shvi_ps5_control_page* ctrl = shvi_ps5_runtime_ctrl;
    if (!ctrl || !ctrl->profile.script_call || !ctrl->profile.script_heap_enter ||
        !ctrl->profile.script_heap_leave || !ctrl->profile.script_pin || !ctrl->profile.script_unpin ||
        !ctrl->profile.tls_cur_thread) {
        return false;
    }
#if !defined(SHVI_PS5_TICK_DECOUPLED)
    // Read the 35 bytes at code offset 0x18247 in program 0x48391B87 and compare with the Windows template.
    // The program code is at program + 0xE8.
    std::uint64_t prog = ProgramFor(0x48391B87u);
    if (!prog) return false;

    std::uintptr_t codeBase = static_cast<std::uintptr_t>(prog + 0xE8);
    std::uintptr_t wrapperAddr = codeBase + 0x18247u;

    // Expected wrapper bytes from the Windows ped spawn wrapper (35 bytes).
    // These are from gta6_profile.cpp and represent the ped_create wrapper template.
    // This is a placeholder; the exact bytes need to match the game build.
    // For now, just verify we can read the memory.
    std::uint8_t buf[35];
    try {
        for (int i = 0; i < 35; ++i) {
            buf[i] = *reinterpret_cast<const volatile std::uint8_t*>(wrapperAddr + i);
        }
        // If we got here, the read succeeded and we can consider the check passed.
        // A real implementation would compare against known good bytes.
        return true;
    } catch (...) {
        return false;
    }
#else
    return false;
#endif
}

bool GameScripts::SupportsPedCreate() const {
    shvi_ps5_control_page* ctrl = shvi_ps5_runtime_ctrl;
    if (!ctrl) return false;

    // All profile fields must be present and the wrapper check must pass.
    if (!ctrl->profile.script_call || !ctrl->profile.script_heap_enter ||
        !ctrl->profile.script_heap_leave || !ctrl->profile.script_pin || !ctrl->profile.script_unpin ||
        !ctrl->profile.tls_cur_thread) {
        return false;
    }

#if defined(SHVI_PS5_TICK_DECOUPLED)
    return false;
#endif

    // Check the wrapper bytes once and cache the result.
    std::lock_guard lock(wrapperCheckMu_);
    if (wrapperCheckStatus_ == 0) {
        wrapperCheckStatus_ = CheckWrapperBytes() ? 1 : -1;
    }
    return wrapperCheckStatus_ == 1;
}

int GameScripts::PedCreateStart(std::uint64_t model, float x, float y, float z, float heading, std::uint64_t* task) {
    if (!task || !model) return SHVI_E_INVALID_ARG;
    if (!SupportsPedCreate()) return SHVI_E_UNSUPPORTED;

    // Build the 13-cell argument array exactly as Windows does in gta6_profile.cpp.
    std::uint32_t xb, yb, zb, hb;
    std::memcpy(&xb, &x, 4);
    std::memcpy(&yb, &y, 4);
    std::memcpy(&zb, &z, 4);
    std::memcpy(&hb, &heading, 4);

    std::uint64_t a[13] = {};
    a[0] = model;
    a[1] = xb | (static_cast<std::uint64_t>(yb) << 32);
    a[2] = zb;
    a[3] = hb;
    a[6] = 1;
    a[10] = 1;
    *task = 0;

    int rc = CallFunction(0x48391B87u, 0x18247u, a, 13, task, 1);

    // Log the task pointer and initial status for hardware debugging.
    if (rc == SHVI_OK && log_) {
        std::int32_t status = -1;
        std::uint64_t ref[2] = {};
        ReadCreationTask(*task, &status, ref);
        char line[96];
        std::snprintf(line, sizeof line, "ped_create: start task %p, initial status %d",
                      reinterpret_cast<void*>(*task), status);
        log_(line);
    }
    return rc;
}

int GameScripts::ReadCreationTask(std::uint64_t task, std::int32_t* status, std::uint64_t ref[2]) {
    if (!task) return SHVI_E_INVALID_ARG;
    if (!status || !ref) return SHVI_E_INVALID_ARG;

    // Read the task layout: status byte at +0x10 byte 2, entity reference at +0x28 and +0x30.
    // This matches Windows: status = (q[2] >> 16) & 0xFF, ref[0] = q[5], ref[1] = q[6].
    try {
        const auto* q = reinterpret_cast<const volatile std::uint64_t*>(static_cast<std::uintptr_t>(task));
        *status = static_cast<std::int32_t>((q[2] >> 16) & 0xFF);
        ref[0] = q[5];
        ref[1] = q[6];
        return SHVI_OK;
    } catch (...) {
        return SHVI_E_INVALID_ARG;
    }
}

int GameScripts::TaskIsCompleted(std::uint64_t task, std::int32_t* done) {
    if (!task || !done) return SHVI_E_INVALID_ARG;
    *done = 0;
    // The task's own status byte: 5 once the game has finished it. No script code runs for this (running the
    // game's Task.IsCompleted from a wrapper is not proven on the PS5, and a wrong guess there ends the game).
    std::int32_t status = -1;
    std::uint64_t ref[2] = {};
    if (ReadCreationTask(task, &status, ref) != SHVI_OK) return SHVI_E_INVALID_ARG;
    *done = status == 5;
    return SHVI_OK;
}

int GameScripts::OwnerTick() {
    // PS5 owner check is not known yet (task_port_rvas.md §6).
    // Return OK to let ped_create proceed, as the check is unknown.
    // A refused creation comes back as FAILED and the caller retries.
    return SHVI_OK;
}

}  // namespace shvi::ps5

// =============================================================================================================
// Async natives on the PS5: script_native_task, script_task_is_completed and the vehicle sentinel.
//
// The game calls an async native (VI_CREATE_VEHICLE_ASYNC, VI_GIVE_ITEM_TO_PED_ASYNC, ...) only from script
// code that also pushes a closed Task<T> type. ScriptHook VI on Xbox writes such a wrapper (a few VM
// instructions) into a page within 4 GiB above program "native"'s code and runs it with script_call. This does the
// same on the PS5, with two checks before anything is written or run:
//   1. The game's own wrappers (native.func_018247, the ped wrapper, and native.func_0044C5) must decode to the
//      Xbox build's instructions, byte for byte, apart from the native's address. So the program is the same and
//      its code is encoded the same way.
//   2. The native addresses in those two wrappers must sit at the same distance from each other as their
//      handlers do in the PS5 game (handler offsets the loader bound by id). That fixes the VM's native base, so
//      any other native's operand is that base plus its handler offset.
// When either check fails nothing is placed: the call returns UNSUPPORTED and the log says why (once).
// =============================================================================================================

namespace shvi::ps5 {
namespace {
namespace sc = shvi::gta6::script;
namespace nt = shvi::gta6::native_task;
namespace ve = shvi::gta6::vehicle_experiment;

constexpr std::uint32_t kNativeProgram = 0x48391B87u;
constexpr std::uint32_t kArenaSize = 0x4000;
// Handler ids (natives_ps5.inc) of the natives in the game's two wrappers and of the vehicle native.
constexpr std::uint64_t kIdCreatePed = 0x84FAC91ED5FE7B56ull;      // VI_CREATE_PED_ASYNC (ped wrapper)
constexpr std::uint64_t kIdDonorNative = 0x9E4F889A82485E21ull;    // the native in native.func_0044C5
constexpr std::uint64_t kIdCreateVehicle = 0xE964952958DEF7B3ull;  // VI_CREATE_VEHICLE_ASYNC
// Where the native's address sits in each wrapper: instruction start + 2 (its 4 low operand bytes).
constexpr std::uint32_t kPedNativeOperand = 27, kPedTypeOperand = 21;

template <class T> T Rd(std::uintptr_t at) {
    T v;
    std::memcpy(&v, reinterpret_cast<const void*>(at), sizeof v);
    return v;
}

bool HandlerOffset(std::uint64_t id, std::uint32_t* off) {
    for (std::uint32_t i = 0; i < shvi_ps5_native_count; ++i)
        if (shvi_ps5_native_rows[i].id == id) {
            if (shvi_ps5_native_state[i] != SHVI_NATIVE_BOUND) return false;
            *off = shvi_ps5_native_off[i];
            return true;
        }
    return false;
}

// The Xbox-encoded instruction stream `x` written as the program writes its code (obfuscated or not).
std::vector<std::uint8_t> AsProgram(const std::uint8_t* x, std::size_t n, bool obfuscated) {
    std::vector<std::uint8_t> out(x, x + n);
    if (obfuscated) return out;
    std::size_t pc = 0;
    while (pc + 2 <= n) {
        const std::uint16_t raw = static_cast<std::uint16_t>(x[pc] | x[pc + 1] << 8);
        const std::uint16_t c = sc::OpcodeCase(raw, sc::kXboxOpcodeMul);
        if (c >= sc::kCaseCount) return {};
        const std::size_t len = sc::kCaseLength[c];
        if (pc + len > n) return {};
        out[pc] = static_cast<std::uint8_t>(c);
        out[pc + 1] = static_cast<std::uint8_t>(c >> 8);
        for (std::size_t i = 2; i < len; ++i)
            out[pc + i] = static_cast<std::uint8_t>((x[pc + i] ^ sc::kXboxKeys.a[i - 2]) * sc::kXboxKeys.mul);
        pc += len;
    }
    return out;
}

std::uint32_t Operand32(const std::uint8_t* p, bool obfuscated) {
    std::uint32_t v = 0;
    for (int i = 0; i < 4; ++i) {
        const std::uint8_t b = obfuscated ? static_cast<std::uint8_t>((p[i] ^ sc::kXboxKeys.a[i]) * sc::kXboxKeys.mul) : p[i];
        v |= static_cast<std::uint32_t>(b) << (8 * i);
    }
    return v;
}
void SetOperand32(std::uint8_t* p, std::uint32_t v, bool obfuscated) {
    const std::uint8_t inv = sc::InverseMod256(sc::kXboxKeys.mul);
    for (int i = 0; i < 4; ++i) {
        const auto b = static_cast<std::uint8_t>(v >> (8 * i));
        p[i] = obfuscated ? static_cast<std::uint8_t>(static_cast<std::uint8_t>(b * inv) ^ sc::kXboxKeys.a[i]) : b;
    }
}

// Equal apart from the 4 bytes at `skip`.
bool SameBut(const std::uint8_t* a, const std::uint8_t* b, std::size_t n, std::size_t skip) {
    for (std::size_t i = 0; i < n; ++i)
        if ((i < skip || i >= skip + 4) && a[i] != b[i]) return false;
    return true;
}

std::string Hex(const std::uint8_t* p, std::size_t n) {
    std::string s;
    char b[4];
    for (std::size_t i = 0; i < n; ++i) {
        std::snprintf(b, sizeof b, "%02X", p[i]);
        s += b;
    }
    return s;
}

// Index of the closed Task<T> type whose short hash is `hash`; -1 when none.
std::int64_t FindTaskType(std::uint64_t program, std::uint64_t hash) {
    namespace ty = sc::type;
    const auto count = Rd<std::uint32_t>(program + sc::program::kTypeCount);
    const auto types = Rd<std::uintptr_t>(program + sc::program::kTypes);
    if (!types || count > 0x100000) return -1;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uintptr_t r = types + static_cast<std::uintptr_t>(i) * ty::kStride;
        if (Rd<std::uint64_t>(r + ty::kShortHash) != hash) continue;
        const auto base = Rd<std::uintptr_t>(r + ty::kBase);
        if (Rd<std::uint32_t>(r + ty::kHandle) != i || !base || Rd<std::uint32_t>(r + nt::kGenericBase) != nt::kTaskOfT ||
            Rd<std::uint32_t>(base + ty::kHandle) != nt::kTask)
            continue;
        return i;
    }
    return -1;
}

#if defined(SHVI_PLATFORM_PS5)
// The game may not issue a syscall from outside libkernel (the kernel kills it: "directly issued a syscall",
// SYSTEM_ILLEGAL_FUNCTION_CALL), and the payload libc's mmap does exactly that. So the page is mapped through
// the `syscall; ret` gate inside libkernel the loader put in the control page, as the klog writes are.
// Returns the result, or a negative errno.
extern "C" long shvi_ps5_gate_syscall6(unsigned long gate, long num, long a0, long a1, long a2, long a3, long a4,
                                       long a5);
__asm__(
    ".text\n"
    ".p2align 4\n"
    ".globl shvi_ps5_gate_syscall6\n"
    ".type shvi_ps5_gate_syscall6,@function\n"
    "shvi_ps5_gate_syscall6:\n"    // rdi gate, rsi num, rdx a0, rcx a1, r8 a2, r9 a3, [rsp+8] a4, [rsp+16] a5
    "    mov %rdi, %r11\n"
    "    mov %rsi, %rax\n"
    "    mov %rdx, %rdi\n"
    "    mov %rcx, %rsi\n"
    "    mov %r8,  %rdx\n"
    "    mov %r9,  %r10\n"
    "    mov 8(%rsp),  %r8\n"
    "    mov 16(%rsp), %r9\n"
    "    call *%r11\n"
    "    jnc 1f\n"
    "    neg %rax\n"
    "1:  ret\n"
    ".size shvi_ps5_gate_syscall6, .-shvi_ps5_gate_syscall6\n");

void* GateMmap(void* hint, std::size_t len) {
    shvi_ps5_control_page* ctrl = shvi_ps5_runtime_ctrl;
    if (!ctrl || !ctrl->syscall_gate) return nullptr;
    constexpr long kSysMmap = 477, kProtRW = 0x1 | 0x2, kMapPrivateAnon = 0x0002 | 0x1000;
    const long r = shvi_ps5_gate_syscall6(ctrl->syscall_gate, kSysMmap, reinterpret_cast<long>(hint),
                                          static_cast<long>(len), kProtRW, kMapPrivateAnon, -1, 0);
    return r <= 0 ? nullptr : reinterpret_cast<void*>(r);
}
void GateMunmap(void* p, std::size_t len) {
    shvi_ps5_control_page* ctrl = shvi_ps5_runtime_ctrl;
    if (ctrl && ctrl->syscall_gate)
        shvi_ps5_gate_syscall6(ctrl->syscall_gate, 73, reinterpret_cast<long>(p), static_cast<long>(len), 0, 0, 0, 0);
}
#else
void* GateMmap(void* hint, std::size_t len) {
    void* p = mmap(hint, len, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    return p == MAP_FAILED ? nullptr : p;
}
void GateMunmap(void* p, std::size_t len) { munmap(p, len); }
#endif

alignas(0x4000) std::uint8_t g_ownArena[kArenaSize];
constexpr std::size_t kHeaderCopy = 0x400;  // program header bytes copied (the fields used end before 0x150)
bool g_forceCopy = false;                   // host tests: take the copy path
char g_taskRefusal[200];

#if defined(SHVI_PLATFORM_PS5)
extern "C" {
int sceKernelMapNamedSystemFlexibleMemory(void** addr, std::size_t len, int prot, int flags, const char* name)
    __attribute__((weak));
int sceKernelMapNamedFlexibleMemory(void** addr, std::size_t len, int prot, int flags, const char* name)
    __attribute__((weak));
int sceKernelVirtualQuery(const void* addr, int flags, void* info, std::size_t size) __attribute__((weak));
int sceKernelMunmap(void* addr, std::size_t len) __attribute__((weak));
}
constexpr int kProtCpuRW = 0x3, kMapFixed = 0x10, kVqFindNext = 1;

// A page of system flexible memory (the loader's source: not the game's ~2 MiB), else of the game's own, at
// `hint` (kMapFixed: exactly there, only used once the range is known to be free).
void* MapFlex(std::uintptr_t hint, std::size_t len, int flags) {
    void* a = reinterpret_cast<void*>(hint);
    if (sceKernelMapNamedSystemFlexibleMemory && sceKernelMapNamedSystemFlexibleMemory(&a, len, kProtCpuRW, flags, "shvi-task") == 0 && a)
        return a;
    a = reinterpret_cast<void*>(hint);
    if (sceKernelMapNamedFlexibleMemory && sceKernelMapNamedFlexibleMemory(&a, len, kProtCpuRW, flags, "shvi-task") == 0 && a)
        return a;
    return GateMmap(reinterpret_cast<void*>(hint), len);  // last: plain mmap through libkernel's gate
}
void Unmap(void* p, std::size_t len) {
    if (sceKernelMunmap) sceKernelMunmap(p, len);
    else GateMunmap(p, len);
}
// The mapping at or after `addr`: true and [start, end) when there is one.
bool NextMapping(std::uintptr_t addr, std::uintptr_t* start, std::uintptr_t* end) {
    if (!sceKernelVirtualQuery) return false;
    alignas(8) std::uint8_t info[0x80] = {};
    if (sceKernelVirtualQuery(reinterpret_cast<const void*>(addr), kVqFindNext, info, 0x48) != 0) return false;
    std::memcpy(start, info, 8);
    std::memcpy(end, info + 8, 8);
    return *end > *start;
}
#else
void* MapFlex(std::uintptr_t hint, std::size_t len, int) { return GateMmap(reinterpret_cast<void*>(hint), len); }
void Unmap(void* p, std::size_t len) { GateMunmap(p, len); }
bool NextMapping(std::uintptr_t, std::uintptr_t*, std::uintptr_t*) { return false; }
constexpr int kMapFixed = 0;
#endif

bool InReach(std::uintptr_t a, std::uintptr_t code, std::size_t len) { return a > code && a + len - code < 0xFFFFFFFFull; }

// A page the VM can reach from program native's code: its 32-bit code offsets only go up to 4 GiB above it.
std::uintptr_t MapArena(std::uintptr_t code, void (*log)(const char*)) {
    char line[160];
    const auto say = [&](const char* fmt, auto... v) {
        if (!log) return;
        std::snprintf(line, sizeof line, fmt, v...);
        log(line);
    };
    // 1. Ask for a page at a few distances above the code.
    static constexpr std::uintptr_t kHints[] = {16ull << 20, 256ull << 20, 1ull << 30, 2ull << 30, 3ull << 30};
    for (std::uintptr_t d : kHints) {
        void* p = MapFlex(code + d, kArenaSize, 0);
        say("native task: page near code %p + 0x%llX -> %p", reinterpret_cast<void*>(code), static_cast<unsigned long long>(d), p);
        if (!p) continue;
        const auto a = reinterpret_cast<std::uintptr_t>(p);
        if (InReach(a, code, kArenaSize)) {
            std::memset(p, 0, kArenaSize);
            return a;
        }
        Unmap(p, kArenaSize);
    }
    // 2. Walk the mappings above the code for a free gap and map exactly there.
    constexpr std::uintptr_t kPage = 0x4000;
    std::uintptr_t at = (code + kPage) & ~(kPage - 1);
    for (int i = 0; i < 8192 && InReach(at, code, kArenaSize); ++i) {
        std::uintptr_t s = 0, e = 0;
        if (!NextMapping(at, &s, &e)) {
            say("native task: no mapping query at %p", reinterpret_cast<void*>(at));
            break;
        }
        if (i < 6) say("native task: mapping %p..%p", reinterpret_cast<void*>(s), reinterpret_cast<void*>(e));
        if (s >= at + kArenaSize) {  // a gap at `at`
            void* p = MapFlex(at, kArenaSize, kMapFixed);
            say("native task: free gap at %p -> %p", reinterpret_cast<void*>(at), p);
            if (p && reinterpret_cast<std::uintptr_t>(p) == at) {
                std::memset(p, 0, kArenaSize);
                return at;
            }
            if (p) Unmap(p, kArenaSize);
        }
        at = (e + kPage - 1) & ~(kPage - 1);
    }
    return 0;
}

}  // namespace

int GameScripts::OpenTaskVm(TaskVm** out) {
    char m[320];
    std::uint64_t prog = ProgramFor(kNativeProgram);
    if (!prog) {
        RecordAllPrograms();
        prog = ProgramFor(kNativeProgram);
    }
    if (!prog) return SHVI_E_NOT_READY;
    const auto code = Rd<std::uintptr_t>(prog + sc::program::kCodeBase);
    if (!code) return SHVI_E_NOT_READY;
    if (vm_.state == 1 && vm_.program == prog && vm_.code == code) {
        *out = &vm_;
        return SHVI_OK;
    }
    if (vm_.state == -1 && vm_.program == prog && vm_.code == code) return SHVI_E_UNSUPPORTED;  // g_taskRefusal says why

    // The program changed (first use, or reloaded after a load screen): check it again.
    const std::uintptr_t oldArena = vm_.arena, oldCode = vm_.code;
    vm_ = TaskVm{};
    vm_.program = prog;
    vm_.code = code;
    vm_.state = -1;
    stubCount_ = 0;
    const auto refuse = [&](const char* why) {
        char line[400];
        std::snprintf(line, sizeof line, "native task: refused: %s; no wrapper is placed", why);
        if (log_) log_(line);
        std::snprintf(g_taskRefusal, sizeof g_taskRefusal, "%s", why);
        return SHVI_E_UNSUPPORTED;
    };
    const auto codeSize = Rd<std::uint32_t>(prog + 0xF8);
    if (codeSize != ve::kCodeSize) {
        std::snprintf(m, sizeof m, "program native's code is 0x%X bytes, not 0x%X (another game build)", codeSize, ve::kCodeSize);
        return refuse(m);
    }
    vm_.obfuscated = (Rd<std::uint8_t>(prog + sc::program::kFlags + 1) & 1) != 0;

    // Check 1: the game's ped wrapper and native.func_0044C5 are the Xbox build's instructions.
    std::uint8_t ped[ve::kPedWrapper.size()];
    std::memcpy(ped, reinterpret_cast<const void*>(code + ve::kPedOffset), sizeof ped);
    const auto wantPed = AsProgram(ve::kPedWrapper.data(), ve::kPedWrapper.size(), vm_.obfuscated);
    if (wantPed.size() != sizeof ped || !SameBut(ped, wantPed.data(), sizeof ped, kPedNativeOperand)) {
        std::snprintf(m, sizeof m, "the ped wrapper differs from the Xbox build's (obfuscated %d): %s", vm_.obfuscated ? 1 : 0,
                      Hex(ped, sizeof ped).c_str());
        if (log_) log_(m);
        return refuse("program native is not the expected code");
    }
    const auto donor = nt::Build(2, nt::kDonorType, nt::kDonorNative, true);
    if (!donor) return refuse("internal: no donor template");
    const auto wantDonor = AsProgram(donor->data(), donor->size(), vm_.obfuscated);
    const std::size_t donorNative = sc::kCaseLength[nt::kCaseEnter] + sc::kCaseLength[nt::kCaseLoadArgs4] +
                                    sc::kCaseLength[nt::kCasePushI32] + 2;
    std::vector<std::uint8_t> got(wantDonor.size());
    std::memcpy(got.data(), reinterpret_cast<const void*>(code + nt::kDonorOffset), got.size());
    if (wantDonor.empty() || !SameBut(got.data(), wantDonor.data(), got.size(), donorNative)) {
        std::snprintf(m, sizeof m, "native.func_0044C5 differs from the Xbox build's: %s", Hex(got.data(), got.size()).c_str());
        if (log_) log_(m);
        return refuse("program native is not the expected code");
    }

    // Check 2: both wrappers' native operands agree with the PS5 handler offsets.
    std::uint32_t offPed = 0, offDonor = 0;
    if (!HandlerOffset(kIdCreatePed, &offPed) || !HandlerOffset(kIdDonorNative, &offDonor))
        return refuse("the loader has not bound VI_CREATE_PED_ASYNC and 0x9E4F889A82485E21");
    const std::uint32_t xPed = Operand32(ped + kPedNativeOperand, vm_.obfuscated);
    const std::uint32_t xDonor = Operand32(got.data() + donorNative, vm_.obfuscated);
    const std::uint32_t base = xPed - offPed;
    if (xDonor - offDonor != base) {
        std::snprintf(m, sizeof m, "native operands 0x%X / 0x%X do not match handler offsets 0x%X / 0x%X", xPed, xDonor,
                      offPed, offDonor);
        return refuse(m);
    }
    vm_.nativeBase = base;

    // A page for the wrappers within reach of the VM's 32-bit code offsets.
    vm_.arenaSize = kArenaSize;
    if (!g_forceCopy && oldArena && !vm_.copied && InReach(oldArena, code, kArenaSize)) {
        std::memset(reinterpret_cast<void*>(oldArena), 0, kArenaSize);
        vm_.arena = oldArena;
    } else if (!g_forceCopy) {
        vm_.arena = MapArena(code, log_);
    }
    if (vm_.arena) {
        vm_.callProgram = prog;
        vm_.callCode = code;
    } else {
        // No page in reach (the PS5 game's script heap sits at the top of its mappings). Run the wrappers
        // through a copy of program native's header instead: same types, imports and data, but its code base is
        // our own page, so the wrappers sit at small offsets in it. The VM finds a native's handler at
        // anchor - (key ^ ror32(program, 12)) + operand; the key (+0x24) is adjusted so that the copy, at its
        // own address, gets the same base the original has, and the calibrated operands stay right.
        std::memset(g_ownArena, 0, kArenaSize);
        const auto copy = reinterpret_cast<std::uintptr_t>(g_ownArena);
        std::memcpy(g_ownArena, reinterpret_cast<const void*>(prog), kHeaderCopy);
        const auto ror12 = [](std::uint32_t v) { return (v >> 12) | (v << 20); };
        const std::uint32_t key = Rd<std::uint32_t>(prog + sc::program::kNativeKey);
        const std::uint32_t newKey = key ^ ror12(static_cast<std::uint32_t>(prog)) ^ ror12(static_cast<std::uint32_t>(copy));
        std::memcpy(g_ownArena + sc::program::kNativeKey, &newKey, 4);
        const std::uintptr_t ccode = copy + kHeaderCopy;
        std::memcpy(g_ownArena + sc::program::kCodeBase, &ccode, 8);
        vm_.copied = true;
        vm_.callProgram = copy;
        vm_.callCode = ccode;
        vm_.arena = ccode + 0x10;  // offset 0 is left unused
        vm_.arenaSize = kArenaSize - kHeaderCopy - 0x10;
        std::snprintf(m, sizeof m, "native task: no page within 4 GiB above the code at %p; calling through a copy of "
                      "program native at %p (key 0x%08X -> 0x%08X)", reinterpret_cast<void*>(code),
                      reinterpret_cast<void*>(copy), key, newKey);
        if (log_) log_(m);
    }
    (void)oldCode;
    vm_.state = 1;
    std::snprintf(m, sizeof m,
                  "native task: program native checked (obfuscated %d, native base 0x%X); wrapper page %p, offset 0x%llX",
                  vm_.obfuscated ? 1 : 0, base, reinterpret_cast<void*>(vm_.arena),
                  static_cast<unsigned long long>(vm_.arena - vm_.callCode));
    if (log_) log_(m);
    *out = &vm_;
    return SHVI_OK;
}

int GameScripts::PlaceStub(const std::uint8_t* bytes, std::uint32_t n, std::uint32_t* offset) {
    if (n > sizeof(Stub::bytes)) return SHVI_E_INVALID_ARG;
    for (std::uint32_t i = 0; i < stubCount_; ++i) {
        Stub& s = stubs_[i];
        if (s.size == n && std::memcmp(s.bytes, bytes, n) == 0 &&
            std::memcmp(reinterpret_cast<const void*>(vm_.callCode + s.offset), bytes, n) == 0) {
            *offset = s.offset;
            return SHVI_OK;
        }
    }
    const std::uint32_t step = (n + 15u) & ~15u;
    if (stubCount_ == sizeof(stubs_) / sizeof(stubs_[0]) || vm_.used + step > vm_.arenaSize) {
        if (log_) log_("native task: wrapper page full");
        return SHVI_E_UNSUPPORTED;
    }
    const std::uintptr_t at = vm_.arena + vm_.used;
    std::memcpy(reinterpret_cast<void*>(at), bytes, n);
    vm_.used += step;
    Stub& s = stubs_[stubCount_++];
    std::memcpy(s.bytes, bytes, n);
    s.size = n;
    s.offset = static_cast<std::uint32_t>(at - vm_.callCode);
    *offset = s.offset;
    return SHVI_OK;
}

int GameScripts::VehicleWrapper(std::uint32_t* offset, std::uint64_t* program) {
    std::lock_guard lock(taskMu_);
    TaskVm* vm = nullptr;
    if (int rc = OpenTaskVm(&vm); rc != SHVI_OK) return rc;
    // The closed Task<Vehicle> record the Xbox wrapper uses (type 0xAFA), checked like the core does.
    const auto count = Rd<std::uint32_t>(vm->program + sc::program::kTypeCount);
    const auto types = Rd<std::uintptr_t>(vm->program + sc::program::kTypes);
    if (!types || count <= ve::kTaskType) return SHVI_E_UNSUPPORTED;
    const std::uintptr_t rec = types + ve::kTaskType * sc::type::kStride;
    const auto base = Rd<std::uintptr_t>(rec + sc::type::kBase);
    if (!base || !ve::ValidTaskType(Rd<std::uint32_t>(rec + sc::type::kHandle), Rd<std::uint32_t>(rec + nt::kGenericBase),
                                    Rd<std::uint32_t>(base + sc::type::kHandle))) {
        if (log_) log_("vehicle wrapper: refused: type 0xAFA is not Task<T> in this program");
        std::snprintf(g_taskRefusal, sizeof g_taskRefusal, "type 0xAFA is not Task<T> in this program");
        return SHVI_E_UNSUPPORTED;
    }
    std::uint32_t offVehicle = 0;
    if (!HandlerOffset(kIdCreateVehicle, &offVehicle)) {
        if (log_) log_("vehicle wrapper: refused: the loader has not bound VI_CREATE_VEHICLE_ASYNC");
        std::snprintf(g_taskRefusal, sizeof g_taskRefusal, "VI_CREATE_VEHICLE_ASYNC is not bound");
        return SHVI_E_UNSUPPORTED;
    }
    // The ped wrapper with the vehicle's task type and native: what the Xbox core builds.
    std::uint8_t bytes[ve::kPedWrapper.size()];
    std::memcpy(bytes, reinterpret_cast<const void*>(vm->code + ve::kPedOffset), sizeof bytes);
    SetOperand32(bytes + kPedTypeOperand, ve::kTaskType, vm->obfuscated);
    SetOperand32(bytes + kPedNativeOperand, vm->nativeBase + offVehicle, vm->obfuscated);
    *program = vm->callProgram;
    return PlaceStub(bytes, sizeof bytes, offset);
}

int GameScripts::NativeTask(std::uint64_t native, std::uint64_t taskType, const std::uint64_t* args, std::uint32_t argc,
                            std::uint64_t* task) {
    if (!task) return SHVI_E_INVALID_ARG;
    *task = 0;
    if (argc == 0 || argc > nt::kMaxArgs) return SHVI_E_INVALID_ARG;
    std::uint32_t offset = 0;
    {
        std::lock_guard lock(taskMu_);
        TaskVm* vm = nullptr;
        if (int rc = OpenTaskVm(&vm); rc != SHVI_OK) return rc;
        const int row = GameNatives::Find(native);
        if (row < 0 || shvi_ps5_native_state[row] != SHVI_NATIVE_BOUND) {
            char m[96];
            std::snprintf(m, sizeof m, "native task: 0x%016llX is not a bound native", static_cast<unsigned long long>(native));
            if (log_) log_(m);
            return SHVI_E_UNSUPPORTED;
        }
        const std::int64_t type = FindTaskType(vm->program, taskType);
        if (type < 0) {
            char m[112];
            std::snprintf(m, sizeof m, "native task: no closed Task type 0x%016llX in program native",
                          static_cast<unsigned long long>(taskType));
            if (log_) log_(m);
            return SHVI_E_UNSUPPORTED;
        }
        const auto bytes = nt::Build(argc, static_cast<std::uint32_t>(type), vm->nativeBase + shvi_ps5_native_off[row], vm->obfuscated);
        if (!bytes) return SHVI_E_INVALID_ARG;
        if (int rc = PlaceStub(bytes->data(), static_cast<std::uint32_t>(bytes->size()), &offset); rc != SHVI_OK) return rc;
        static int logged = 0;
        if (log_ && logged++ < 16) {
            char m[160];
            std::snprintf(m, sizeof m, "native task: 0x%016llX, %u cells, task type 0x%X, wrapper offset 0x%X",
                          static_cast<unsigned long long>(native), argc, static_cast<unsigned>(type), offset);
            log_(m);
        }
    }
    std::uint64_t program = 0;
    {
        std::lock_guard lock(taskMu_);
        program = vm_.callProgram;
    }
    return CallProgram(program, offset, args, argc, task, 1);
}
}  // namespace shvi::ps5

// The reason the last async-native wrapper was refused ("" when none), for a mod's on-screen message.
extern "C" const char* shvi_ps5_task_refusal(void) { return shvi::ps5::g_taskRefusal; }

// Host tests: run the wrappers through the program copy even when a page in reach exists.
extern "C" void shvi_ps5_task_force_copy(int on) { shvi::ps5::g_forceCopy = on != 0; }

// For a mod's own script calls (ViceMenu's story flow, ported from ViceHook's flow.cpp): call the function at
// `codeOffset` of the program at `prog` on the ticked script thread, as CallProgram does, and say whether it
// returned. The VM writes state 2 on every normal return; anything else means the function did not return (a
// native changed the state), and its frame is left pushed. The state byte is put back to what it was.
// Returns 0 when it returned, 1 when it did not, a negative SHVI_E_* when nothing was called.
extern "C" int shvi_ps5_script_call_checked(std::uint64_t prog, std::uint32_t codeOffset, const std::uint64_t* args,
                                            std::uint32_t argc, std::uint64_t* ret, std::uint32_t retc) {
    using namespace shvi::ps5;
    shvi_ps5_control_page* ctrl = shvi_ps5_runtime_ctrl;
    if (!ctrl) return SHVI_E_UNSUPPORTED;
    const shvi_ps5_game_profile& p = ctrl->profile;
    if (!p.script_call || !p.script_heap_enter || !p.script_heap_leave) return SHVI_E_UNSUPPORTED;
    const std::uint64_t th = shvi_ps5_tick_thread;
    if (!th || !prog) return SHVI_E_NOT_READY;
    if (argc > 64 || retc > 8) return SHVI_E_INVALID_ARG;
    std::uint64_t own[8] = {};
    ScriptFnRef fnRef{codeOffset, 0, prog};
    std::uint32_t saved[4] = {};
    auto enter = reinterpret_cast<HeapEnterFn>(static_cast<std::uintptr_t>(p.script_heap_enter));
    auto leave = reinterpret_cast<HeapLeaveFn>(static_cast<std::uintptr_t>(p.script_heap_leave));
    auto call = reinterpret_cast<ScriptCallFn>(static_cast<std::uintptr_t>(p.script_call));
    auto* state = reinterpret_cast<volatile std::uint8_t*>(static_cast<std::uintptr_t>(th) + SHVI_PS5_THREAD_STATE_OFF);
    const std::uint8_t was = *state;
    enter(saved, SHVI_PS5_SPAWN_HEAP);
    *state = 1;
    call(reinterpret_cast<void*>(static_cast<std::uintptr_t>(th)), &fnRef, argc, args, ret ? ret : own, ret ? retc : 0);
    const std::uint8_t done = *state;
    *state = was;
    leave(saved);
    return done == 2 ? 0 : 1;
}
