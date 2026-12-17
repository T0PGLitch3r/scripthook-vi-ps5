// ScriptHook VI PS5: the GPU overlay. The menu is drawn by the GAME's renderer, not by the CPU into the
// scan-out buffer.
//
//   tick (game script thread), after the engine frame:
//     draw::List().Front() --changed?--> CPU raster of its bounding box into OUR texture (RGBA8, linear,
//     straight alpha, double-buffered, in GPU-readable direct memory the loader mapped)
//     --every tick--> one 80-byte sprite item into the game's script-graphics list (GTA V's DRAW_SPRITE
//     queue, which GTA VI still renders each frame), under the native lock
//
// Our texture is a clone of a live game texture object (0x80 bytes: vtables, flags) with its view
// (+0x28 -> +0x60), self pointer (+0x68), pixels (+0x18) and GFX10 descriptor (+0x78) re-pointed at ours. The
// game's per-item draw binds item->texture->+0x28 into its resource table like any HUD texture.
//
// The layout facts (item fields, buffer stride, descriptor bits, texture object fields) were read from
// game_prospero_master.elf and the live game (docs/ps5/STATUS.md); every address comes from the signature
// set (payload/targets_ps5.c) through the profile. Pure C++ except for the Env the runtime fills in, so the
// whole flow is host-tested against fake game memory (tests/ps5/gpu_overlay_tests.cpp).
#pragma once
#include "engine/draw.h"

#include <cstddef>
#include <cstdint>

namespace shvi::ps5::gpu {

// Our texture: a multiple of 64 texels wide, so its linear rows are 256-byte aligned (GFX10 linear pitch).
// Its height follows the block the loader got: (size - header) / 2 textures, up to kTexH.
inline constexpr std::uint32_t kTexW = 1024, kTexH = 1024, kMinTexH = 128;
inline constexpr std::uint64_t kTexBytes = std::uint64_t(kTexW) * kTexH * 4;
// The screen the normalised UI coordinates are laid out on for the raster (the game scales the sprite to
// the real output): text sizes follow its height exactly as on the flip-buffer path.
inline constexpr std::uint32_t kScreenW = 2560, kScreenH = 1440;
// The game's script-graphics list.
inline constexpr std::uint32_t kItemBytes = 80, kBufferStride = 0x7D08, kCountOffset = 0x7D00, kMaxItems = 400;
inline constexpr std::uint32_t kOrderAfterHud = 0x24;  // item+52: layer 4 (after the HUD) | 0x20
// The GPU memory block the loader maps: a header page (descriptors, texture objects), then the textures.
inline constexpr std::uint64_t kHeaderBytes = 0x10000, kBlockBytes = kHeaderBytes + 2 * kTexBytes;
inline constexpr std::uint64_t kMinBlockBytes = kHeaderBytes + 2ull * kTexW * kMinTexH * 4;
// Texture height for a block of `bytes`: two textures after the header, a multiple of 8 rows, <= kTexH.
inline std::uint32_t TexHeightFor(std::uint64_t bytes) {
    if (bytes < kMinBlockBytes) return 0;
    std::uint64_t h = (bytes - kHeaderBytes) / 2 / (std::uint64_t(kTexW) * 4);
    h = h > kTexH ? kTexH : h;
    return static_cast<std::uint32_t>(h & ~7ull);
}
inline constexpr std::uint32_t kDxgiRgba8 = 28;          // R8G8B8A8_UNORM, the texture object's format byte
inline constexpr std::uint32_t kGfx10Rgba8Unorm = 56;    // IMG_FORMAT 8_8_8_8_UNORM (calibrated on 23 textures)

// GFX10 image descriptor (T#) for a linear 2D R8G8B8A8_UNORM texture at `va`, w x h, one level. Dwords 4..7
// come from a live game descriptor `tmpl` (no metadata/compression is kept).
void BuildTSharp(const std::uint32_t tmpl[8], std::uint64_t va, std::uint32_t w, std::uint32_t h, std::uint32_t out[8]);
// The same with an explicit GFX10 swizzle mode (AddrSwizzleMode numbering: 0 linear, 5 SW_4KB_S as the
// game's own textures, 27 SW_64KB_R_X as the scan-out buffers).
inline constexpr std::uint32_t kSwLinear = 0, kSw64KbRX = 27;
void BuildTSharpEx(const std::uint32_t tmpl[8], std::uint64_t va, std::uint32_t w, std::uint32_t h, std::uint32_t swMode,
                   std::uint32_t out[8]);

// ---- Split screen (experimental) ------------------------------------------------------------------------
// The game renders one camera per frame. Hold each camera across several ticks, and retain the last
// presented halves while the temporal history settles. Markers describe which halves are valid and
// which layout produced them. The compositor cannot reset the game's temporal history. SDR only.
enum SplitMode : int { kSplitNone = 0, kSplitVertical = 1, kSplitHorizontal = 2 };
enum SplitStatus : int {
    kSplitOff = 0, kSplitRunning = 1, kSplitWaiting = 2,
    kSplitNoGpu = -1,     // the GPU overlay is not available (no GPU memory / unresolved list)
    kSplitHdr = -2,       // the output is HDR10 (10-bit scan-out): not supported
    kSplitNoFlip = -3,    // the scan-out buffers are unresolved or invalid
    kSplitNoSource = -4,  // no frame of the other camera was found for a while
};
struct SplitFrame {
    int mode = kSplitNone;
    int view = 0;  // the camera this frame renders: 0 = P1, 1 = P2
    bool settled = true;
    std::uint32_t width = 0, height = 0, format = 0, count = 0, current = 0;
    std::uint64_t buffers[8] = {};
};
struct NRect { float x1, y1, x2, y2; };
// The half of the screen that belongs to `view` (normalised).
NRect SplitHalf(int mode, int view);
// Marker carries a two-bit valid-half mask and the layout. -1 means no valid marker.
std::uint32_t MarkerRgba(int mode, int mask);
int ReadMarker(const volatile std::uint8_t* px, int mode);

// Patch a copy of a live 0x80-byte texture object (`obj`, at address `self`) to describe our texture.
void PatchTexture(std::uint8_t obj[0x80], std::uint64_t self, std::uint64_t pixels, std::uint64_t tsharp,
                  std::uint32_t w, std::uint32_t h);

// One script-graphics item: a textured quad (tex 0 = a solid colour), normalised screen corners, 0xRRGGBBAA.
void WriteItem(std::uint8_t item[kItemBytes], std::uint64_t tex, float x1, float y1, float x2, float y2,
               std::uint32_t rgba, float u1, float v1, float u2, float v2);

// Pixel bounding box of a frame on a w x h screen (text measured with the raster's own metrics), padded by
// `pad` and clamped to the screen. Empty when nothing is visible.
struct Box {
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    bool Empty() const { return x1 <= x0 || y1 <= y0; }
    int W() const { return x1 - x0; }
    int H() const { return y1 - y0; }
};
Box FrameBounds(const draw::Frame& f, std::uint32_t w, std::uint32_t h, int pad = 2);
// Identity of a frame's content: equal hashes = the same picture (re-raster skipped).
std::uint64_t FrameHash(const draw::Frame& f);

// What the overlay needs from the game. Addresses are absolute in this process; 0 = unavailable.
struct Env {
    std::uintptr_t gpuMem = 0;        // the loader's GPU-readable block (kBlockBytes)
    std::uint64_t gpuMemSize = 0;
    std::uintptr_t list = 0;          // profile.gfx_list
    std::uintptr_t listIndex = 0;     // profile.gfx_list_index (int32)
    std::uintptr_t lock = 0;          // profile.native_lock
    void (*acquire)(void*) = nullptr; // profile.native_lock_acquire
    void (*release)(void*) = nullptr; // profile.native_lock_release
    // The live texture to clone: profile.txd_lookup(txdHash, nameHash).
    std::uint64_t (*lookup)(std::uint64_t txd, std::uint32_t name) = nullptr;
    void (*log)(const char*) = nullptr;
};

// The global fallback dictionary's texture the clone starts from (always loaded; any live texture works).
inline constexpr std::uint64_t kTemplateTxd = 0xFEE7DFDA875924C4ull;
inline constexpr std::uint32_t kTemplateName = 0x82079169u;

class Overlay {
public:
    // Ready once Init succeeded. Init clones the template and builds both textures; call on a game script
    // thread (the lookup takes no lock but reads live store state).
    bool Init(const Env& env);
    bool Ready() const { return ready_; }
    // Per tick, on the game script thread: re-raster when `frame` changed, then queue its sprite. An empty
    // frame queues nothing. Returns true when an item was queued.
    bool Tick(const draw::Frame& frame);
    // Bring-up stages (the runtime exports a knob for it): which texture the pushed quad uses.
    enum Mode : int {
        kOff = 0,      // push nothing
        kSolid = 1,    // a translucent solid quad over the frame's box (no texture: the push/lock path alone)
        kGameTex = 2,  // the live game texture we cloned from, as is
        kMirror = 3,   // our copy of that texture object + descriptor (in our memory), still on the game's pixels
        kFull = 4,     // our texture: our pixels, the frame's raster
    };
    int mode = kFull;

    // Diagnostics.
    std::uint64_t Rasters() const { return rasters_; }
    std::uint64_t Pushes() const { return pushes_; }
    std::uint64_t Drops() const { return drops_; }
    std::uint64_t Replaced() const { return replaced_; }  // pushes that overwrote our item in the same buffer
    std::uint64_t Deferred() const { return deferred_; }  // re-rasters postponed while a texture was in flight
    // Ticks before a texture pushed last can be redrawn (the frames that sample it have been drawn).
    static constexpr std::uint64_t kReuseTicks = 4;
    std::uintptr_t Texture(int i) const { return obj_[i & 1]; }

    // Solid quads (crosshairs, lock-on markers, health-bar fills), drawn by the GPU every frame without a CPU
    // raster. Per tick, before Tick(); n = 0 keeps the reserved slots blank. Returns false if not queued.
    struct Quad { float x, y, w, h; std::uint32_t rgba; };
    static constexpr std::uint32_t kMaxQuads = 64;
    bool Quads(const Quad* q, std::uint32_t n);
    // Split screen draws the overlay opaque: the retained half already holds last frame's overlay, and a
    // translucent panel over it showed the old menu through the new one.
    void SetOpaque(bool on) {
        if (on != opaque_) { opaque_ = on; hash_ = 0; }
    }

    // Split screen, per tick, before Tick(): queue the other half's copy, the view marker and a divider.
    // Returns a SplitStatus.
    int Split(const SplitFrame& f);
    int SplitSource() const { return splitSrc_; }
    std::uintptr_t ScanTexture(int i) const { return scanObj_[i & 7]; }

private:
    void Log(const char* s) const {
        if (env_.log) env_.log(s);
    }
    enum { kRasterEmpty = 0, kRasterDone = 1, kRasterDeferred = 2 };
    int Raster(const draw::Frame& frame);
    bool Push();

    Env env_{};
    bool ready_ = false;
    std::uintptr_t obj_[2] = {}, pixels_[2] = {};
    std::uintptr_t tmpl_ = 0, mirror_ = 0;  // the live template texture; our verbatim copy of it (kMirror)
    std::uint32_t texH_ = 0;     // TexHeightFor(the block)
    std::uint64_t texBytes_ = 0; // kTexW x texH_ x 4
    int cur_ = -1;
    std::uint64_t hash_ = 0;
    float x1_ = 0, y1_ = 0, x2_ = 0, y2_ = 0, u2_ = 0, v2_ = 0;  // the current texture's quad and UVs
    std::uint64_t rasters_ = 0, pushes_ = 0, drops_ = 0, replaced_ = 0, deferred_ = 0;
    std::uint64_t ticks_ = 0, pushedAt_[2] = {};  // tick of the last push of each texture (0: never)
    bool opaque_ = false, quadsUsed_ = false;
    // A run of our own items in one list buffer. The game can run two script updates per rendered frame,
    // which pushes into the same buffer twice: the run is then overwritten in place (never appended again),
    // so the order split items < quads < menu holds and nothing stacks.
    struct OwnedRun {
        std::int32_t slot = -1;
        std::uint32_t n = 0;
        std::uint8_t first[80] = {};
    };
    OwnedRun splitRun_[2], quadRun_[2];
    std::uint32_t Reserve(OwnedRun& r, std::uint8_t* buf, volatile std::uint32_t* count, std::uint32_t need);
    // Split screen: a texture object + descriptor per scan-out buffer (header page +0x2000 / +0x1000).
    std::uint32_t tmplTs_[8] = {};
    std::uintptr_t scanObj_[8] = {};
    std::uint64_t scanVa_[8] = {};
    std::uint32_t scanW_ = 0, scanH_ = 0;
    int splitSrc_ = -1, splitMode_ = kSplitNone;
    unsigned splitWarmup_ = 0;
    std::uint32_t splitMisses_ = 0;
};

}  // namespace shvi::ps5::gpu
