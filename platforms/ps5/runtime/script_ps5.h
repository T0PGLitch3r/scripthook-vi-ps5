// ScriptHook VI PS5: the async "script function" / object-pin ABI (spawn support) behind the engine's
// ScriptBackend. It calls the game's own script-VM wrappers (ped/object/vehicle creation, which return a
// Task) and pins the returned Task so the script runtime does not reclaim it.
//
// Everything runs on a genuine game script thread -- the frame ticks from a script_call entry detour, and
// the thunk captures that script_call's thread (shvi_ps5_tick_thread). Addresses come from the control
// page's profile (game_profile.h), resolved by the loader. This mirrors the Windows gta6_profile.cpp path
// (CallScriptFunction / PinScriptObject / UnpinScriptObject), minus SEH (PS5 has none): every address is
// null-checked, but a bad game pointer faults, as elsewhere in the runtime.
//
// Program lookup: the game patcher is detoured (loader) so shvi_ps5_record_program notes each linked
// program's name hash -> pointer; CallFunction finds the wrapper's program (0x48391B87) there.
#pragma once
#include "engine/host.h"

#include <cstdint>
#include <mutex>

namespace shvi::ps5 {

class GameScripts final : public engine::ScriptBackend {
public:
    using LogFn = void (*)(const char*);
    explicit GameScripts(LogFn log) : log_(log) {}

    int CallFunction(std::uint32_t programHash, std::uint32_t codeOffset, const std::uint64_t* args,
                     std::uint32_t argc, std::uint64_t* ret, std::uint32_t retc) override;
    int PinObject(std::uint64_t object, std::uint64_t* pin) override;
    int UnpinObject(std::uint64_t pin) override;

    bool SupportsPedCreate() const override;
    int PedCreateStart(std::uint64_t model, float x, float y, float z, float heading, std::uint64_t* task) override;
    int ReadCreationTask(std::uint64_t task, std::int32_t* status, std::uint64_t ref[2]) override;
    int TaskIsCompleted(std::uint64_t task, std::int32_t* done) override;
    // Async natives (VI_*_ASYNC) through a small script wrapper, as ScriptHook VI does on Xbox: placed in a page
    // next to program "native"'s code, checked against the game's own wrappers first (native_task_ps5).
    int NativeTask(std::uint64_t native, std::uint64_t taskType, const std::uint64_t* args, std::uint32_t argc,
                   std::uint64_t* task) override;
    int OwnerTick() override;

    // Called (via the extern "C" shvi_ps5_record_program) from the loader-installed link detour, on a game
    // thread, for every program the patcher finishes. Records the program's name hash -> pointer.
    void RecordProgram(std::uint64_t program);

    // Walk the whole ScriptStore and record every loaded program. The link detour only catches programs
    // that (re)link after injection; this picks up the ones that linked earlier (e.g. the "native" module
    // that holds the spawn wrappers). Must run on a game thread. Returns the number of programs recorded.
    std::uint32_t RecordAllPrograms();

    std::uint64_t ProgramFor(std::uint32_t hash) const;  // 0 if not recorded
    std::uint32_t ProgramCount() const;

private:
    static constexpr std::uint32_t kMaxPrograms = 512;
    static constexpr std::uint32_t kMaxPins = 128;

    struct Program { std::uint32_t hash; std::uint64_t ptr; };
    struct Holder { std::uint32_t w[4]; bool used; };

    LogFn log_;
    mutable std::mutex progMu_;
    Program programs_[kMaxPrograms] = {};
    std::uint32_t programCount_ = 0;

    std::mutex pinMu_;
    Holder pins_[kMaxPins] = {};

    // Wrapper byte check for ped_create (ABI 1.12): cached after the first check.
    mutable std::mutex wrapperCheckMu_;
    mutable int wrapperCheckStatus_ = 0;  // 0 = not checked, 1 = passed, -1 = failed

    bool CheckWrapperBytes() const;

    // Wrappers for async natives and the vehicle sentinel (see the "Async natives" section of script_ps5.cpp).
    struct TaskVm {
        std::uint64_t program = 0;
        std::uintptr_t code = 0;
        bool obfuscated = false;
        std::uint32_t nativeBase = 0;  // VM operand of a native = nativeBase + its handler's text offset
        std::uintptr_t arena = 0;      // our page, within 4 GiB above code
        std::uint32_t used = 0;
        std::uint32_t arenaSize = 0;
        // What the wrappers are run through: program native itself (callCode = its code, the page within
        // 4 GiB above it), or, when no page is in reach, a copy of its header whose code base is our page.
        std::uint64_t callProgram = 0;
        std::uintptr_t callCode = 0;
        bool copied = false;
        int state = 0;                 // 0 unchecked, 1 ready, -1 refused (logged once)
    };
    std::mutex taskMu_;
    TaskVm vm_;
    struct Stub { std::uint8_t bytes[48]; std::uint32_t size; std::uint32_t offset; };
    Stub stubs_[32] = {};
    std::uint32_t stubCount_ = 0;
    int OpenTaskVm(TaskVm** out);                                         // taskMu_ held
    int PlaceStub(const std::uint8_t* bytes, std::uint32_t n, std::uint32_t* offset);  // taskMu_ held
    int VehicleWrapper(std::uint32_t* offset, std::uint64_t* program);
    // script_call into `program` (a program pointer) at `codeOffset`; CallFunction looks the program up by hash.
    int CallProgram(std::uint64_t program, std::uint32_t codeOffset, const std::uint64_t* args, std::uint32_t argc,
                    std::uint64_t* ret, std::uint32_t retc);
};

}  // namespace shvi::ps5
