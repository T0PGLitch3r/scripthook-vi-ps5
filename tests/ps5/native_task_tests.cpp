// Host tests for the PS5 async-native wrappers (script_ps5.cpp, "Async natives"): a fake program "native" with
// the Xbox build's code and type records, and native rows bound at the Xbox build's handler offsets. Then the
// wrappers the PS5 places must be byte for byte the ones ScriptHook VI's Xbox core builds; and a program whose
// operands disagree with the handler offsets, or whose code differs, must be refused with nothing placed.
#define private public
#include "script_ps5.h"
#undef private
#include "natives_ps5.h"
#include "game_profile.h"
#include <shvi/shvi.hpp>
#include "games/gta6/vi_native_task.h"
#include "games/gta6/vi_vehicle_experiment.h"

#include <cstdio>
#include <cstring>
#include <vector>

extern "C" void shvi_ps5_task_force_copy(int on);
extern "C" {
shvi_ps5_control_page* shvi_ps5_runtime_ctrl = nullptr;
std::uint64_t shvi_ps5_tick_thread = 0;
}

namespace {
int g_fail = 0;
std::uint64_t prog_ = 0;
#define CHECK(c)                                                    \
    do {                                                            \
        if (!(c)) {                                                 \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            ++g_fail;                                               \
        }                                                           \
    } while (0)

namespace nt = shvi::gta6::native_task;
namespace ve = shvi::gta6::vehicle_experiment;
namespace sc = shvi::gta6::script;

std::vector<std::string> g_log;
void Log(const char* s) { g_log.emplace_back(s); std::printf("  log: %s\n", s); }

constexpr std::uint64_t kGiveTask = 0x8DD851918FCDCCA4ull;
constexpr std::uint32_t kGiveType = 0x100;

struct Fake {
    std::vector<std::uint8_t> program = std::vector<std::uint8_t>(0x400);
    std::vector<std::uint8_t> code = std::vector<std::uint8_t>(ve::kCodeSize + 0x100);
    std::vector<std::uint8_t> types = std::vector<std::uint8_t>((ve::kTaskType + 1) * sc::type::kStride);
    std::vector<std::uint8_t> taskBase = std::vector<std::uint8_t>(sc::type::kStride);
    template <class T> static void Put(std::vector<std::uint8_t>& v, std::size_t at, T x) { std::memcpy(v.data() + at, &x, sizeof x); }
    void TaskType(std::uint32_t i, std::uint64_t hash) {
        const std::size_t r = i * sc::type::kStride;
        Put<std::uint64_t>(types, r + sc::type::kShortHash, hash);
        Put<std::uint32_t>(types, r + sc::type::kHandle, i);
        Put<std::uint64_t>(types, r + sc::type::kBase, reinterpret_cast<std::uintptr_t>(taskBase.data()));
        Put<std::uint32_t>(types, r + nt::kGenericBase, nt::kTaskOfT);
    }
    explicit Fake(std::uint32_t pedNative = 0x04BC8CF0u) {
        Put<std::uint32_t>(program, 0x10, nt::kProgram);
        Put<std::uint32_t>(program, sc::program::kTypeCount, ve::kTaskType + 1);
        Put<std::uint64_t>(program, sc::program::kTypes, reinterpret_cast<std::uintptr_t>(types.data()));
        Put<std::uint64_t>(program, sc::program::kCodeBase, reinterpret_cast<std::uintptr_t>(code.data()));
        Put<std::uint32_t>(program, 0xF8, ve::kCodeSize);
        program[sc::program::kFlags + 1] = 1;
        Put<std::uint32_t>(taskBase, sc::type::kHandle, nt::kTask);
        TaskType(ve::kTaskType, 0x1111);
        TaskType(kGiveType, kGiveTask);
        std::memcpy(code.data() + ve::kPedOffset, ve::kPedWrapper.data(), ve::kPedWrapper.size());
        // A different ped native operand (another build's layout), re-encoded in place.
        const std::uint8_t inv = sc::InverseMod256(sc::kXboxKeys.mul);
        for (int i = 0; i < 4; ++i)
            code[ve::kPedOffset + 27 + i] = static_cast<std::uint8_t>(static_cast<std::uint8_t>((pedNative >> (8 * i)) * inv) ^ sc::kXboxKeys.a[i]);
        const auto donor = nt::Build(2, nt::kDonorType, nt::kDonorNative, true);
        std::memcpy(code.data() + nt::kDonorOffset, donor->data(), donor->size());
    }
    std::uint64_t Ptr() { return reinterpret_cast<std::uintptr_t>(program.data()); }
};

int Row(std::uint64_t id) {
    for (std::uint32_t i = 0; i < shvi_ps5_native_count; ++i)
        if (shvi_ps5_native_rows[i].id == id) return static_cast<int>(i);
    return -1;
}
void Bind(std::uint64_t id, std::uint32_t off) {
    const int r = Row(id);
    CHECK(r >= 0);
    if (r < 0) return;
    shvi_ps5_native_state[r] = SHVI_NATIVE_BOUND;
    shvi_ps5_native_off[r] = off;
}
constexpr std::uint64_t kIdPed = 0x84FAC91ED5FE7B56ull, kIdDonor = 0x9E4F889A82485E21ull,
                        kIdVehicle = 0xE964952958DEF7B3ull, kIdGive = 0xF6B90B9A3B4F8493ull;
// Handler offsets as the Xbox build has them (native base 0), and shifted by `d` (another base).
void BindAll(std::uint32_t d) {
    Bind(kIdPed, 0x04BC8CF0u - d);
    Bind(kIdDonor, 0x03E8F720u - d);
    Bind(kIdVehicle, 0x04A80260u - d);
    Bind(kIdGive, 0x04A87F20u - d);
}
bool Equal(std::uintptr_t at, const std::uint8_t* b, std::size_t n) { return std::memcmp(reinterpret_cast<void*>(at), b, n) == 0; }

void TestXboxLayout(std::uint32_t shift) {
    std::printf("layout with native base 0x%X\n", shift);
    Fake f;
    BindAll(shift);
    shvi::ps5::GameScripts s(&Log);
    s.RecordProgram(f.Ptr());
    std::uint32_t off = 0;
    CHECK(s.VehicleWrapper(&off, &prog_) == SHVI_OK);
    CHECK(s.vm_.nativeBase == shift);
    // The Xbox core's vehicle wrapper (vi_vehicle_experiment.h Build), when the handlers sit at the Xbox offsets.
    const auto want = ve::Build(ve::kPedWrapper.data(), ve::kPedWrapper.size());
    CHECK(want && Equal(s.vm_.code + off, want->data(), want->size()));
    CHECK(s.vm_.arena > s.vm_.code && s.vm_.arena - s.vm_.code < 0xFFFFFFFFull);
    // Same wrapper again: same place.
    std::uint32_t off2 = 0;
    CHECK(s.VehicleWrapper(&off2, &prog_) == SHVI_OK && off2 == off);
    // A native task: the Xbox core's Build with the Xbox handler address.
    std::uint64_t args[9] = {}, task = 0;
    const int rc = s.NativeTask(shvi::sdk::EngineHash("VI_GIVE_ITEM_TO_PED_ASYNC"), kGiveTask, args, 9, &task);
    CHECK(rc == SHVI_E_UNSUPPORTED);  // no game here: the call itself stops at CallFunction (no control page)
    const auto give = nt::Build(9, kGiveType, 0x04A87F20u, true);
    CHECK(s.stubCount_ == 2 && s.stubs_[1].size == give->size() && Equal(s.vm_.code + s.stubs_[1].offset, give->data(), give->size()));
    // An unknown Task type is refused without placing anything.
    const std::uint32_t before = s.stubCount_;
    CHECK(s.NativeTask(shvi::sdk::EngineHash("VI_GIVE_ITEM_TO_PED_ASYNC"), 0x42, args, 9, &task) == SHVI_E_UNSUPPORTED);
    CHECK(s.stubCount_ == before);
}

void TestRefusals() {
    std::printf("refusals\n");
    {   // operands that do not match the handler offsets
        Fake f(0x04BC8CF0u + 0x40);
        BindAll(0);
        shvi::ps5::GameScripts s(&Log);
        s.RecordProgram(f.Ptr());
        std::uint32_t off = 0;
        CHECK(s.VehicleWrapper(&off, &prog_) == SHVI_E_UNSUPPORTED);
        CHECK(s.vm_.arena == 0 && s.stubCount_ == 0);
        CHECK(s.VehicleWrapper(&off, &prog_) == SHVI_E_UNSUPPORTED);  // stays refused, no second check
    }
    {   // different code (one byte of the enter instruction)
        Fake f;
        f.code[ve::kPedOffset + 2] ^= 0x10;
        BindAll(0);
        shvi::ps5::GameScripts s(&Log);
        s.RecordProgram(f.Ptr());
        std::uint32_t off = 0;
        CHECK(s.VehicleWrapper(&off, &prog_) == SHVI_E_UNSUPPORTED && s.vm_.arena == 0);
    }
    {   // not obfuscated: plain instructions must also be recognised
        Fake f;
        f.program[sc::program::kFlags + 1] = 0;
        // Write the plain forms of both wrappers.
        const auto plainPed = [&] {
            std::vector<std::uint8_t> p(ve::kPedWrapper.begin(), ve::kPedWrapper.end());
            std::size_t pc = 0;
            while (pc < p.size()) {
                const std::uint16_t c = sc::OpcodeCase(static_cast<std::uint16_t>(p[pc] | p[pc + 1] << 8), sc::kXboxOpcodeMul);
                const std::size_t len = sc::kCaseLength[c];
                p[pc] = static_cast<std::uint8_t>(c), p[pc + 1] = static_cast<std::uint8_t>(c >> 8);
                for (std::size_t i = 2; i < len; ++i) p[pc + i] = static_cast<std::uint8_t>((p[pc + i] ^ sc::kXboxKeys.a[i - 2]) * sc::kXboxKeys.mul);
                pc += len;
            }
            return p;
        }();
        std::memcpy(f.code.data() + ve::kPedOffset, plainPed.data(), plainPed.size());
        const auto donor = nt::Build(2, nt::kDonorType, nt::kDonorNative, false);
        std::memcpy(f.code.data() + nt::kDonorOffset, donor->data(), donor->size());
        BindAll(0);
        shvi::ps5::GameScripts s(&Log);
        s.RecordProgram(f.Ptr());
        std::uint32_t off = 0;
        CHECK(s.VehicleWrapper(&off, &prog_) == SHVI_OK);
        // The vehicle wrapper, plain: type 0xAFA and the vehicle native in the ped wrapper's places.
        std::vector<std::uint8_t> want = plainPed;
        const std::uint32_t t = ve::kTaskType, n = 0x04A80260u;
        std::memcpy(want.data() + 21, &t, 4);
        std::memcpy(want.data() + 27, &n, 4);
        CHECK(Equal(s.vm_.code + off, want.data(), want.size()));
    }
}

void TestCopy() {
    std::printf("program copy (no page in reach)\n");
    Fake f;
    BindAll(0);
    shvi_ps5_task_force_copy(1);
    shvi::ps5::GameScripts s(&Log);
    s.RecordProgram(f.Ptr());
    std::uint32_t off = 0;
    std::uint64_t program = 0;
    CHECK(s.VehicleWrapper(&off, &program) == SHVI_OK);
    CHECK(s.vm_.copied && program == s.vm_.callProgram && program != f.Ptr());
    // The copy: the original's header, its code base our page, its key giving the same native base.
    std::uint64_t cb = 0;
    std::memcpy(&cb, reinterpret_cast<void*>(program + sc::program::kCodeBase), 8);
    CHECK(cb == s.vm_.callCode);
    CHECK(std::memcmp(reinterpret_cast<void*>(program + 0x10), f.program.data() + 0x10, 4) == 0);
    std::uint32_t k0 = 0, k1 = 0;
    std::memcpy(&k0, f.program.data() + sc::program::kNativeKey, 4);
    std::memcpy(&k1, reinterpret_cast<void*>(program + sc::program::kNativeKey), 4);
    const auto ror12 = [](std::uint32_t v) { return (v >> 12) | (v << 20); };
    CHECK((k0 ^ ror12(static_cast<std::uint32_t>(f.Ptr()))) == (k1 ^ ror12(static_cast<std::uint32_t>(program))));
    // The vehicle wrapper at a small offset in the copy's code.
    const auto want = ve::Build(ve::kPedWrapper.data(), ve::kPedWrapper.size());
    CHECK(off >= 0x10 && off < 0x4000 && want && Equal(cb + off, want->data(), want->size()));
    shvi_ps5_task_force_copy(0);
}
}  // namespace

int main() {
    TestXboxLayout(0);
    TestXboxLayout(0x01000000u);  // the PS5 VM's native base differs; offsets stay consistent
    TestRefusals();
    TestCopy();
    std::printf(g_fail ? "native_task_tests: %d FAILED\n" : "native_task_tests: all passed\n", g_fail);
    return g_fail ? 1 : 0;
}
