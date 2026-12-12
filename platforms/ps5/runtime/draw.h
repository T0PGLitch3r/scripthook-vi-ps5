// PS5 menu drawing. It stands in for the GTA V script draw natives a PS4 menu calls
// (DRAW_RECT, SET_TEXT_* + END_TEXT_COMMAND_DISPLAY_TEXT). GTA VI's scripts have no draw natives. So
// the runtime answers the SDK's three engine names itself. It draws on the CPU into the frame the game
// is about to flip:
//
//   script thread                         flip thread (video-out hook)
//   vi::EngineBackend -> UI_DRAW_RECT ─┐
//                        UI_DRAW_TEXT ─┼─> DrawNatives -> draw::List() (back) ── FinishTick ──> Front -> Rasterize
//   UI_DISABLE_MENU_CONTROLS ──────────┘   -> draw::DisableMenuControls -> PadClaim (read by the pad hook)
//
// The draw list and the UI_* handling are the shared ones (src/engine/draw.h, also used on Windows). This
// file holds what only the PS5 does: it catches the three names in the native backend, the pad claim, and
// the CPU rasterizer with its baked fonts (display draws with the bold face).
//
// Coordinates are normalised (0..1, origin top-left). Colours are 0xRRGGBBAA, the vi_ui.hpp contract.
// Text height in pixels = scale x surface height x kTextScale. This is the same size rule as the Windows
// overlay. So a menu laid out by shvi::ui::Menu::Layout looks the same on both platforms.
//
// Pure C++ with no PS5 headers. It builds and tests on the desktop (tests/ps5/draw_tests.cpp).
#pragma once
#include "engine/draw.h"
#include "engine/host.h"
#include "runtime.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace shvi::ps5 {

inline constexpr float kTextScale = 0.06f;

// The runtime's native backend. It answers UI_DRAW_RECT, UI_DRAW_TEXT, and UI_DISABLE_MENU_CONTROLS
// through the shared draw layer. It passes every other hash to `inner` (NullNatives until a PS5 native
// table exists).
class DrawNatives final : public engine::NativeBackend {
public:
    explicit DrawNatives(engine::NativeBackend& inner) : inner_(inner) {}
    void Begin(std::uint64_t hash) override;
    void Push(std::uint64_t value) override;
    std::uint64_t* Call() override;
    bool Exists(std::uint64_t hash) override;

private:
    enum class Op { Forward, Rect, Text, Disable } op_ = Op::Forward;
    engine::NativeBackend& inner_;
    std::uint64_t args_[8] = {};
    int argc_ = 0;
    std::uint64_t ret_[4] = {};
};

// The PS5's draw::Platform. UI_DISABLE_MENU_CONTROLS claims the menu buttons. A claim holds for the frame
// it was made in, and up to the next EndFrame after that. So the pad hook (another thread) never misses it.
class PadClaim final : public draw::Platform {
public:
    void DisableMenuControls() override { claimNext_ = true; claimed_ = true; }
    bool Claimed() const { return claimed_; }
    void EndFrame() { claimed_ = claimNext_.exchange(false); }

private:
    std::atomic<bool> claimed_{false};  // read by the pad hook
    std::atomic<bool> claimNext_{false};
};

// Byte offset of pixel (x, y) in a SHVI_PS5_TILE_GFX10_64K_R_X surface `pitch` pixels wide.
std::size_t TiledOffset(std::uint32_t x, std::uint32_t y, std::uint32_t pitch);

// Width of `text` in pixels when drawn at `px` line height in `font`.
float TextWidthPx(std::string_view text, float px, int font);
// Draws `frame` onto `s` (src-over blending). Returns the number of items that touched the surface.
int Rasterize(const draw::Frame& frame, const shvi_ps5_surface& s);
// Draws the part of `frame` that falls in a window of a screenW x screenH screen onto `s`: the surface holds
// screen pixels [ox, ox + s.width) x [oy, oy + s.height). Sizes (text height) follow the screen, not the
// surface, so a region looks exactly like that part of the full-screen draw. Rasterize = the whole screen.
int RasterizeRegion(const draw::Frame& frame, const shvi_ps5_surface& s, int ox, int oy, std::uint32_t screenW,
                    std::uint32_t screenH);
// HDR10 output: menu colours are sRGB, shown at the SDR reference white of BT.2408 (203 nits), converted
// to BT.2020 primaries and PQ-encoded. ToHdr10 gives the 10-bit code values of 0xRRGGBBAA (alpha ignored).
inline constexpr double kHdrReferenceWhiteNits = 203.0;
struct Hdr10 {
    int r, g, b;
};
Hdr10 ToHdr10(std::uint32_t rgba);
// Fills `s` with one colour (0xRRGGBBAA): dry-run backdrops and tests.
void Fill(const shvi_ps5_surface& s, std::uint32_t rgba);

}  // namespace shvi::ps5
