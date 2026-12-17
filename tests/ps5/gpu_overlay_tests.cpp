// Host tests for the GPU overlay (platforms/ps5/runtime/gpu_overlay.h): the descriptor, texture object and
// list item builders against bytes read from the running game, the straight-alpha canvas raster, and the
// whole Init/Tick flow against fake game memory (list, lock, template texture, GPU block).
#include "gpu_overlay.h"

#include "draw.h"
#include "runtime.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace shvi::ps5;
using namespace shvi::ps5::gpu;

namespace {
int g_fail = 0;
#define CHECK(c)                                                    \
    do {                                                            \
        if (!(c)) {                                                 \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            ++g_fail;                                               \
        }                                                           \
    } while (0)

template <class T>
T Get(const std::uint8_t* p, std::size_t off) {
    T v;
    std::memcpy(&v, p + off, sizeof v);
    return v;
}

// The descriptor of a live 256x256 R8G8B8A8_UNORM texture (txd b8629fb6c04b2981, pixels 0x80611BAB000), and
// the 8x4 BC1 global-dictionary descriptor the overlay clones from (2026-12-02, ps5debug-NG).
const std::uint32_t kGameRgba8[8] = {0x0611bab0, 0xc3800008, 0x003fc03f, 0x90500fac, 0, 0x00700000, 0, 0};
const std::uint32_t kGameBc1[8] = {0x060014a0, 0xcaa00008, 0x0000c001, 0x90500fac, 0, 0x00700000, 0, 0};

void TestTSharp() {
    std::uint32_t t[8];
    BuildTSharp(kGameBc1, 0x80611BAB000ull, 256, 256, t);
    // Base, format, size: exactly what the game wrote for its own RGBA8 texture.
    CHECK(t[0] == kGameRgba8[0] && t[1] == kGameRgba8[1] && t[2] == kGameRgba8[2]);
    // Swizzle mode is the only difference: linear (0) for ours, SW_4KB_S (5) for the game's.
    CHECK((t[3] & ~(0x1Fu << 20)) == (kGameRgba8[3] & ~(0x1Fu << 20)));
    CHECK(((t[3] >> 20) & 0x1F) == 0 && ((kGameRgba8[3] >> 20) & 0x1F) == 5);
    CHECK(t[5] == kGameRgba8[5] && t[4] == 0 && t[6] == 0 && t[7] == 0);
    // our real size and a high base
    BuildTSharp(kGameBc1, 0x1234567800ull, kTexW, kTexH, t);
    CHECK(t[0] == 0x12345678u && (t[1] & 0xFF) == 0x00);
    CHECK((((t[2] & 0xFFF) << 2) | (t[1] >> 30)) + 1 == kTexW && ((t[2] >> 14) & 0x3FFF) + 1 == kTexH);
    CHECK(((t[1] >> 20) & 0x1FF) == 56 && (t[3] >> 28) == 9);
}

void TestPatchTexture() {
    // A live BC1 texture object (global dictionary), as dumped.
    const char* hex =
        "508c790a000000000002000008000800"  // +00 vtable, size/4, bytes per element
        "800900000000000000a0140006080000"  // +10 flags, pixels
        "00000000000000002024140006080000"  // +20 view*
        "a02714000608000008000400010001" "48"  // +30 ?, w 8, h 4, depth, levels, DXGI 72 (BC1 sRGB)
        "05000180000001000000000002000000"  // +40
        "00000000001000000000000000000000"  // +50 byte size at +54
        "e08d790a00000000c023140006080000"  // +60 view vtable, texture*
        "4102ffffffffffff80cc270410000000"; // +70 flags, descriptor*
    std::uint8_t o[0x80] = {};
    for (int i = 0; i < 0x80; ++i) {
        unsigned v = 0;
        std::sscanf(hex + 2 * i, "%2x", &v);
        o[i] = static_cast<std::uint8_t>(v);
    }
    const std::uint64_t self = 0x2000000400ull, pix = 0x2000010000ull, ts = 0x2000000000ull;
    PatchTexture(o, self, pix, ts, kTexW, kTexH);
    CHECK(Get<std::uint64_t>(o, 0x00) == 0x0a798c50ull);  // vtable kept
    CHECK(Get<std::uint64_t>(o, 0x60) == 0x0a798de0ull);  // view vtable kept
    CHECK(Get<std::uint64_t>(o, 0x18) == pix && Get<std::uint64_t>(o, 0x28) == self + 0x60);
    CHECK(Get<std::uint64_t>(o, 0x68) == self && Get<std::uint64_t>(o, 0x78) == ts);
    CHECK(Get<std::uint16_t>(o, 0x38) == kTexW && Get<std::uint16_t>(o, 0x3A) == kTexH && o[0x3F] == 28);
    CHECK(Get<std::uint32_t>(o, 0x54) == kTexW * kTexH * 4 && (o[0x43] & 0x80) == 0);
}

void TestWriteItem() {
    // The item the game's own sprite native queued for the probe (2026-12-02 klog), minus the floats.
    std::uint8_t it[kItemBytes];
    WriteItem(it, 0x80600142140ull, 0.15f, 0.4f, 0.35f, 0.6f, 0xFF00FFDCu, 0, 0, 1, 1);
    const std::uint8_t game[kItemBytes] = {
        0x40, 0x21, 0x14, 0x00, 0x06, 0x08, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0x9a, 0x99, 0x19, 0x3e,
        0xcd, 0xcc, 0xcc, 0x3e, 0x34, 0x33, 0xb3, 0x3e, 0x9a, 0x99, 0x19, 0x3f, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0xff, 0x00, 0xff, 0xdc,
        0xff, 0xff, 0xff, 0xff, 0x24, 0x00, 0x00, 0x00, 0x04, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x3f, 0x00, 0x00, 0x80, 0x3f};
    for (std::size_t i = 0; i < kItemBytes; ++i) {
        if (i >= 12 && i < 28) continue;  // corners: float rounding of the native's x - w/2
        CHECK(it[i] == game[i]);
    }
    for (std::size_t i = 12; i < 28; i += 4) CHECK(std::fabs(Get<float>(it, i) - Get<float>(game, i)) < 1e-6f);
}

shvi::draw::Item R(float x, float y, float w, float h, std::uint32_t c) {
    shvi::draw::Item it;
    it.kind = shvi::draw::Item::Kind::Rect;
    it.x = x, it.y = y, it.w = w, it.h = h, it.rgba = c;
    return it;
}
shvi::draw::Item T(const char* s, float x, float y, float scale, std::uint32_t c, int align = 0) {
    shvi::draw::Item it;
    it.kind = shvi::draw::Item::Kind::Text;
    it.x = x, it.y = y, it.scale = scale, it.rgba = c, it.align = align, it.text = s;
    return it;
}

void TestTexHeight() {
    CHECK(TexHeightFor(kBlockBytes) == kTexH);
    CHECK(TexHeightFor(kBlockBytes * 2) == kTexH);  // capped
    CHECK(TexHeightFor(kMinBlockBytes) == kMinTexH);
    CHECK(TexHeightFor(kMinBlockBytes - 1) == 0);
    CHECK(TexHeightFor(kHeaderBytes + 2ull * kTexW * 300 * 4) == 296);  // a multiple of 8 rows
}

void TestBoundsAndHash() {
    Box b = FrameBounds({R(0.1f, 0.2f, 0.3f, 0.4f, 0xFFFFFFFF)}, 1000, 500, 0);
    CHECK(b.x0 == 100 && b.y0 == 100 && b.x1 == 400 && b.y1 == 300);
    CHECK(FrameBounds({R(0.1f, 0.2f, 0.3f, 0.4f, 0xFFFFFF00)}, 1000, 500).Empty());  // invisible
    CHECK(FrameBounds({}, 1000, 500).Empty());
    Box t = FrameBounds({T("Menu", 0.5f, 0.5f, 0.5f, 0xFFFFFFFF, 1)}, 2560, 1440, 0);
    CHECK(!t.Empty() && t.x0 < 1280 && t.x1 > 1280 && t.y0 == 720);  // centred text straddles x = 0.5
    CHECK(FrameBounds({R(-1, -1, 3, 3, 0xFFFFFFFF)}, 100, 100).W() == 100);  // clamped to the screen
    shvi::draw::Item img = R(0.0f, 0.0f, 1.0f, 1.0f, 0xFFFFFFFF);
    img.kind = shvi::draw::Item::Kind::Image;  // ABI 1.11 draw_image: not drawn on the PS5, so no bounds
    img.texture = 1;
    CHECK(FrameBounds({img}, 1000, 500).Empty());
    Box withImage = FrameBounds({R(0.1f, 0.2f, 0.3f, 0.4f, 0xFFFFFFFF), img}, 1000, 500, 0);
    CHECK(withImage.x0 == 100 && withImage.y0 == 100 && withImage.x1 == 400 && withImage.y1 == 300);
    shvi::draw::Frame a{R(0.1f, 0.1f, 0.2f, 0.2f, 0x112233FF), T("x", 0.1f, 0.1f, 0.3f, 0xFFFFFFFF)};
    shvi::draw::Frame c = a;
    CHECK(FrameHash(a) == FrameHash(c));
    c[1].text = "y";
    CHECK(FrameHash(a) != FrameHash(c));
}

void TestStraightAlpha() {
    std::vector<std::uint32_t> px(16 * 16, 0);
    shvi_ps5_surface s{px.data(), 16, 16, 16, SHVI_PS5_FMT_R8G8B8A8_STRAIGHT, SHVI_PS5_TILE_LINEAR};
    // 50% red over a transparent canvas keeps its colour; alpha carries the transparency.
    RasterizeRegion({R(0, 0, 1, 1, 0xFF000080)}, s, 0, 0, 16, 16);
    CHECK((px[0] & 0xFF) == 255 && ((px[0] >> 8) & 0xFF) == 0 && (px[0] >> 24) >= 127 && (px[0] >> 24) <= 129);
    // 50% blue over that: the colours mix by weight, alpha rises to ~75%.
    RasterizeRegion({R(0, 0, 1, 1, 0x0000FF80)}, s, 0, 0, 16, 16);
    const int a = int(px[0] >> 24), r = int(px[0] & 0xFF), b = int((px[0] >> 16) & 0xFF);
    CHECK(a >= 189 && a <= 193 && r >= 82 && r <= 88 && b >= 167 && b <= 173);
    // A region: the surface is the [8, 16) x [8, 16) window of a 16x16 screen.
    std::vector<std::uint32_t> win(8 * 8, 0);
    shvi_ps5_surface w{win.data(), 8, 8, 8, SHVI_PS5_FMT_R8G8B8A8_STRAIGHT, SHVI_PS5_TILE_LINEAR};
    CHECK(RasterizeRegion({R(0.5f, 0.5f, 0.25f, 0.25f, 0x00FF00FF)}, w, 8, 8, 16, 16) == 1);
    CHECK(win[0] == 0xFF00FF00u && win[3 * 8 + 3] == 0xFF00FF00u && win[4 * 8 + 4] == 0);
}

// ---- the whole flow on fake game memory ----
struct Fake {
    std::vector<std::uint8_t> gpu, list;
    std::int32_t index = 1;
    std::int32_t lock = 0;
    std::uint8_t tmpl[0x80] = {};
    std::uint32_t tsharp[8] = {};
};
Fake* g_fake = nullptr;
int g_acq = 0, g_rel = 0;
void Acquire(void* p) { CHECK(p == &g_fake->lock && g_acq == g_rel); ++g_acq; }
void Release(void* p) { CHECK(p == &g_fake->lock && g_acq == g_rel + 1); ++g_rel; }
std::uint64_t Lookup(std::uint64_t txd, std::uint32_t name) {
    return txd == kTemplateTxd && name == kTemplateName ? reinterpret_cast<std::uintptr_t>(g_fake->tmpl) : 0;
}
int g_logs = 0;
void Log(const char*) { ++g_logs; }

void TestOverlayFlow() {
    Fake f;
    g_fake = &f;
    f.gpu.resize(kBlockBytes + 0x10000);
    f.list.resize(2 * kBufferStride);
    std::memcpy(f.tsharp, kGameBc1, sizeof f.tsharp);
    const std::uint64_t tp = reinterpret_cast<std::uintptr_t>(f.tsharp);
    std::memcpy(f.tmpl + 0x78, &tp, 8);
    const std::uint64_t vt = 0x0a798c50ull;
    std::memcpy(f.tmpl, &vt, 8);
    Env env;
    env.gpuMem = (reinterpret_cast<std::uintptr_t>(f.gpu.data()) + 0xFFFF) & ~std::uintptr_t(0xFFFF);
    env.gpuMemSize = kBlockBytes;
    env.list = reinterpret_cast<std::uintptr_t>(f.list.data());
    env.listIndex = reinterpret_cast<std::uintptr_t>(&f.index);
    env.lock = reinterpret_cast<std::uintptr_t>(&f.lock);
    env.acquire = &Acquire;
    env.release = &Release;
    env.lookup = &Lookup;
    env.log = &Log;

    Overlay o;
    Env missing = env;
    missing.gpuMem = 0;
    CHECK(!o.Init(missing) && !o.Ready());
    CHECK(o.Init(env) && o.Ready());
    const auto* obj0 = reinterpret_cast<const std::uint8_t*>(o.Texture(0));
    CHECK(Get<std::uint64_t>(obj0, 0) == vt && Get<std::uint64_t>(obj0, 0x68) == o.Texture(0));
    const std::uint64_t t0 = Get<std::uint64_t>(obj0, 0x78);
    const auto* ts0 = reinterpret_cast<const std::uint32_t*>(t0);
    CHECK(((ts0[1] >> 20) & 0x1FF) == 56 && (std::uint64_t(ts0[0]) << 8 | std::uint64_t(ts0[1] & 0xFF) << 40) ==
                                                  Get<std::uint64_t>(obj0, 0x18));

    std::uint8_t* buf = f.list.data() + kBufferStride;  // index 1
    auto count = [&] { return Get<std::uint32_t>(buf, kCountOffset); };
    shvi::draw::Frame menu{R(0.6f, 0.2f, 0.3f, 0.5f, 0x101820E0), T("Trainer", 0.62f, 0.22f, 0.5f, 0xFFFFFFFF)};
    CHECK(o.Tick(menu) && count() == 1 && o.Rasters() == 1);
    const std::uint8_t* it = buf;
    CHECK(Get<std::uint64_t>(it, 0) == o.Texture(0) && Get<std::uint32_t>(it, 44) == 0xFFFFFFFFu);
    CHECK(std::fabs(Get<float>(it, 12) - 0.6f) < 0.002f && std::fabs(Get<float>(it, 20) - 0.9f) < 0.002f);
    CHECK(Get<float>(it, 72) > 0 && Get<float>(it, 72) <= 1 && Get<float>(it, 76) > 0 && Get<float>(it, 76) <= 1);
    // the texture holds the panel colour where the panel is (straight alpha, ~0xE0)
    const auto* px = reinterpret_cast<const std::uint32_t*>(Get<std::uint64_t>(obj0, 0x18));
    CHECK((px[kTexW * 20 + 20] >> 24) >= 0xDF && (px[kTexW * 20 + 20] & 0xFF) == 0x10);
    // same frame, same list buffer (two script updates in one rendered frame): no new raster, and our item
    // is overwritten in place, never stacked (a second translucent quad showed old + new menus at once)
    CHECK(o.Tick(menu) && count() == 1 && o.Rasters() == 1 && o.Replaced() == 1);
    // changed frame: raster into the other texture (never pushed yet, so free), still one item
    menu[1].text = "Trainer!";
    CHECK(o.Tick(menu) && count() == 1 && o.Rasters() == 2);
    CHECK(Get<std::uint64_t>(buf, 0) == o.Texture(1));
    // the game's own items before ours stay; ours is found among them
    {
        std::uint8_t* other = buf;  // put a game item in front, ours after it
        std::uint8_t ours[kItemBytes];
        std::memcpy(ours, other, kItemBytes);
        WriteItem(other, 0x1234, 0, 0, 1, 1, 0xFFFFFFFFu, 0, 0, 1, 1);
        std::memcpy(other + kItemBytes, ours, kItemBytes);
        std::uint32_t two = 2;
        std::memcpy(buf + kCountOffset, &two, 4);
        CHECK(o.Tick(menu) && count() == 2 && Get<std::uint64_t>(buf, 0) == 0x1234 &&
              Get<std::uint64_t>(buf + kItemBytes, 0) == o.Texture(1));
    }
    // an empty frame queues nothing; the other buffer index is honoured; a full list drops
    CHECK(!o.Tick({}) && count() == 2);
    f.index = 0;
    CHECK(o.Tick(menu) && Get<std::uint32_t>(f.list.data(), kCountOffset) == 1);
    std::memset(f.list.data(), 0, kItemBytes);  // the game drew and recycled this buffer
    std::uint32_t full = kMaxItems;
    std::memcpy(f.list.data() + kCountOffset, &full, 4);
    CHECK(!o.Tick(menu) && o.Drops() == 1);
    f.index = 7;  // garbage index: refused, nothing written
    CHECK(!o.Tick(menu) && o.Drops() == 2);
    CHECK(g_acq == g_rel && g_acq == 7);  // every push attempt locked and unlocked once (not the empty frame)
    g_fake = nullptr;
}
// A texture an in-flight frame may still sample is never redrawn: fast menu changes wait (showing the
// current texture) until the other texture's last push is kReuseTicks old.
void TestRasterReuse() {
    Fake f;
    g_fake = &f;
    g_acq = g_rel = 0;
    f.gpu.resize(kBlockBytes + 0x10000);
    f.list.resize(2 * kBufferStride);
    std::memcpy(f.tsharp, kGameBc1, sizeof f.tsharp);
    const std::uint64_t tp = reinterpret_cast<std::uintptr_t>(f.tsharp);
    std::memcpy(f.tmpl + 0x78, &tp, 8);
    Env env;
    env.gpuMem = (reinterpret_cast<std::uintptr_t>(f.gpu.data()) + 0xFFFF) & ~std::uintptr_t(0xFFFF);
    env.gpuMemSize = kBlockBytes;
    env.list = reinterpret_cast<std::uintptr_t>(f.list.data());
    env.listIndex = reinterpret_cast<std::uintptr_t>(&f.index);
    env.lock = reinterpret_cast<std::uintptr_t>(&f.lock);
    env.acquire = &Acquire;
    env.release = &Release;
    env.lookup = &Lookup;
    env.log = &Log;
    Overlay o;
    CHECK(o.Init(env));
    auto frameN = [](int n) {
        char t[16];
        std::snprintf(t, sizeof t, "Item %d", n);
        return shvi::draw::Frame{R(0.6f, 0.2f, 0.3f, 0.5f, 0x101820E0), T(t, 0.62f, 0.22f, 0.5f, 0xFFFFFFFF)};
    };
    auto shown = [&] { return Get<std::uint64_t>(f.list.data() + std::size_t(f.index) * kBufferStride, 0); };
    // The game alternates list buffers every frame and resets the one it is about to fill.
    int tick = 0;
    auto step = [&](const shvi::draw::Frame& fr) {
        f.index = tick++ & 1;
        std::uint8_t* b = f.list.data() + std::size_t(f.index) * kBufferStride;
        std::memset(b, 0, kItemBytes);
        std::uint32_t z = 0;
        std::memcpy(b + kCountOffset, &z, 4);
        return o.Tick(fr);
    };
    CHECK(step(frameN(1)) && shown() == o.Texture(0));  // tick 1: tex0
    CHECK(step(frameN(2)) && shown() == o.Texture(1));  // tick 2: tex1 (never pushed: free)
    // tick 3: a third menu state at once: tex0 was pushed at tick 1 (2 ticks ago): deferred, tex1 stays
    CHECK(step(frameN(3)) && shown() == o.Texture(1) && o.Deferred() == 1 && o.Rasters() == 2);
    CHECK(step(frameN(3)) && shown() == o.Texture(1) && o.Rasters() == 2);  // tick 4: still waiting
    CHECK(step(frameN(3)) && shown() == o.Texture(0) && o.Rasters() == 3);  // tick 5: tex0 4 ticks old: drawn
    // every tick showed exactly one item: no frame without the menu (that would flicker too)
    CHECK(step(frameN(3)) && shown() == o.Texture(0) && o.Rasters() == 3);
    CHECK(g_acq == g_rel);
    g_acq = g_rel = 0;
    g_fake = nullptr;
}

// Split items, quads and the menu pushed twice into the same list buffer (two script updates in one
// rendered frame): every run is overwritten in place, nothing stacks, and the menu stays on top (last).
void TestSameBufferOrder() {
    Fake f;
    g_fake = &f;
    g_acq = g_rel = 0;
    f.gpu.resize(kBlockBytes + 0x10000);
    f.list.resize(2 * kBufferStride);
    std::memcpy(f.tsharp, kGameBc1, sizeof f.tsharp);
    const std::uint64_t tp = reinterpret_cast<std::uintptr_t>(f.tsharp);
    std::memcpy(f.tmpl + 0x78, &tp, 8);
    Env env;
    env.gpuMem = (reinterpret_cast<std::uintptr_t>(f.gpu.data()) + 0xFFFF) & ~std::uintptr_t(0xFFFF);
    env.gpuMemSize = kBlockBytes;
    env.list = reinterpret_cast<std::uintptr_t>(f.list.data());
    env.listIndex = reinterpret_cast<std::uintptr_t>(&f.index);
    env.lock = reinterpret_cast<std::uintptr_t>(&f.lock);
    env.acquire = &Acquire;
    env.release = &Release;
    env.lookup = &Lookup;
    env.log = &Log;
    Overlay o;
    Overlay::Quad q0[1] = {{0.1f, 0.2f, 0.05f, 0.01f, 0x2DFF23FFu}};
    CHECK(!o.Quads(q0, 1));  // not ready yet: the caller must draw them itself
    CHECK(o.Init(env));
    f.index = 0;
    std::uint8_t* buf = f.list.data();
    auto count = [&] { return Get<std::uint32_t>(buf, kCountOffset); };
    const std::uint32_t W = 256, H = 128;
    std::vector<std::vector<std::uint8_t>> scan(3, std::vector<std::uint8_t>(W * H * 4, 0xC0));
    SplitFrame sf;
    sf.mode = kSplitVertical, sf.width = W, sf.height = H, sf.format = 28, sf.count = 3, sf.current = 0, sf.settled = true;
    for (int i = 0; i < 3; ++i) sf.buffers[i] = reinterpret_cast<std::uintptr_t>(scan[i].data());
    const shvi::draw::Frame menu{R(0.6f, 0.2f, 0.3f, 0.5f, 0x101820E0), T("Trainer", 0.62f, 0.22f, 0.5f, 0xFFFFFFFF)};
    // a game item already in the buffer stays first
    WriteItem(buf, 0x1234, 0, 0, 1, 1, 0xFFFFFFFFu, 0, 0, 1, 1);
    std::uint32_t one = 1;
    std::memcpy(buf + kCountOffset, &one, 4);
    for (int update = 0; update < 3; ++update) {  // three updates, same buffer, no reset in between
        o.Split(sf);
        Overlay::Quad q[2] = {{0.1f, 0.2f, 0.05f, 0.01f, 0x2DFF23FFu}, {0.3f, 0.4f, 0.02f, 0.03f, 0xFFFFFFFFu}};
        CHECK(o.Quads(q, update == 2 ? 1 : 2));
        CHECK(o.Tick(menu));
        CHECK(count() == 1 + 4 + Overlay::kMaxQuads + 1);
        CHECK(Get<std::uint64_t>(buf, 0) == 0x1234);  // the game's item
        // quads after the split run: values, then blank slots
        const std::uint8_t* q1 = buf + std::size_t(1 + 4) * kItemBytes;
        CHECK(Get<std::uint64_t>(q1, 0) == 0 && Get<float>(q1, 12) == 0.1f && Get<float>(q1, 20) == 0.1f + 0.05f);
        const std::uint8_t* q2 = q1 + kItemBytes;
        if (update == 2) CHECK(Get<std::uint32_t>(q2, 44) == 0 && Get<float>(q2, 20) == Get<float>(q2, 12));
        else CHECK(Get<float>(q2, 12) == 0.3f);
        // the menu is the very last item
        const std::uint8_t* last = buf + std::size_t(count() - 1) * kItemBytes;
        CHECK(Get<std::uint64_t>(last, 0) == o.Texture(0) || Get<std::uint64_t>(last, 0) == o.Texture(1));
    }
    // A fresh buffer (the game reset it): everything appended again, in order.
    std::uint32_t z = 0;
    std::memcpy(buf + kCountOffset, &z, 4);
    o.Split(sf);
    Overlay::Quad q[1] = {{0.5f, 0.5f, 0.01f, 0.01f, 0xFF0000FFu}};
    o.Quads(q, 1);
    o.Tick(menu);
    CHECK(count() == 4 + Overlay::kMaxQuads + 1);
    CHECK(Get<float>(buf + std::size_t(4) * kItemBytes, 12) == 0.5f);
    // Opaque (split screen): the translucent panel's pixels come out fully opaque.
    o.SetOpaque(true);
    for (int i = 0; i < 6; ++i) {  // past the texture reuse wait
        std::memcpy(buf + kCountOffset, &z, 4);
        o.Tick(menu);
    }
    const auto* px = reinterpret_cast<const std::uint8_t*>(env.gpuMem + kHeaderBytes);
    // One texture is the earlier translucent raster, the other the opaque one: it has panel pixels, all 0xFF.
    bool sawTranslucentTex = false, sawOpaqueTex = false;
    for (int t = 0; t < 2; ++t) {
        int translucent = 0, opaque = 0;
        for (std::size_t i = 0; i < std::size_t(kTexW) * 64; ++i) {
            const std::uint8_t a = px[std::size_t(t) * kTexW * TexHeightFor(env.gpuMemSize) * 4 + i * 4 + 3];
            if (a == 0xFF) ++opaque; else if (a) ++translucent;
        }
        if (translucent > 1000) sawTranslucentTex = true;
        if (translucent == 0 && opaque > 1000) sawOpaqueTex = true;
    }
    CHECK(sawTranslucentTex && sawOpaqueTex);
    CHECK(g_acq == g_rel);
    g_acq = g_rel = 0;
    g_fake = nullptr;
}

// ---- split screen ----
void TestSplitHelpers() {
    const NRect l = SplitHalf(kSplitVertical, 0), r = SplitHalf(kSplitVertical, 1);
    CHECK(l.x1 == 0 && l.x2 == 0.5f && l.y2 == 1 && r.x1 == 0.5f && r.x2 == 1);
    const NRect tp = SplitHalf(kSplitHorizontal, 0), bt = SplitHalf(kSplitHorizontal, 1);
    CHECK(tp.y1 == 0 && tp.y2 == 0.5f && tp.x2 == 1 && bt.y1 == 0.5f && bt.y2 == 1);
    std::uint8_t px[12];
    auto fill = [&](std::uint8_t r_, std::uint8_t g_, std::uint8_t b_) {
        for (int i = 0; i < 3; ++i) px[i * 4] = r_, px[i * 4 + 1] = g_, px[i * 4 + 2] = b_, px[i * 4 + 3] = 255;
    };
    for (int mode : {kSplitVertical, kSplitHorizontal}) {
        for (int mask = 0; mask < 4; ++mask) {
            const auto rgba = MarkerRgba(mode, mask);
            fill(rgba >> 24, rgba >> 16, rgba >> 8);
            CHECK(ReadMarker(px, mode) == mask);
            CHECK(ReadMarker(px, mode == kSplitVertical ? kSplitHorizontal : kSplitVertical) == -1);
        }
    }
    fill(0, 0, 0); CHECK(ReadMarker(px, kSplitVertical) == -1);
    fill(200, 48, 10); CHECK(ReadMarker(px, kSplitVertical) == -1);
    fill(48, 48, 0); px[8] = 0;
    CHECK(ReadMarker(px, kSplitVertical) == -1);
    std::uint32_t t[8];
    BuildTSharpEx(kGameBc1, 0x2000000000ull, 3840, 2160, kSw64KbRX, t);
    CHECK(((t[3] >> 20) & 0x1F) == 27 && ((t[1] >> 20) & 0x1FF) == 56 && t[0] == 0x20000000u);
    CHECK((((t[2] & 0xFFF) << 2) | (t[1] >> 30)) + 1 == 3840 && ((t[2] >> 14) & 0x3FFF) + 1 == 2160);
}

void TestSplitFlow() {
    Fake f;
    g_fake = &f;
    g_acq = g_rel = 0;
    f.gpu.resize(kBlockBytes + 0x10000);
    f.list.resize(2 * kBufferStride);
    std::memcpy(f.tsharp, kGameBc1, sizeof f.tsharp);
    const std::uint64_t tp = reinterpret_cast<std::uintptr_t>(f.tsharp);
    std::memcpy(f.tmpl + 0x78, &tp, 8);
    Env env;
    env.gpuMem = (reinterpret_cast<std::uintptr_t>(f.gpu.data()) + 0xFFFF) & ~std::uintptr_t(0xFFFF);
    env.gpuMemSize = kBlockBytes;
    env.list = reinterpret_cast<std::uintptr_t>(f.list.data());
    env.listIndex = reinterpret_cast<std::uintptr_t>(&f.index);
    env.lock = reinterpret_cast<std::uintptr_t>(&f.lock);
    env.acquire = &Acquire;
    env.release = &Release;
    env.lookup = &Lookup;
    env.log = &Log;

    Overlay o;
    SplitFrame sf;
    sf.mode = kSplitVertical;
    CHECK(o.Split(sf) == kSplitNoGpu);
    CHECK(o.Init(env));
    f.index = 0;
    std::uint8_t* buf = f.list.data();
    auto count = [&] { return Get<std::uint32_t>(buf, kCountOffset); };
    auto reset = [&] { std::uint32_t z = 0; std::memcpy(buf + kCountOffset, &z, 4); };

    // Three scan-out buffers (256 x 128, RGBA8). Every pixel starts as a bright scene.
    const std::uint32_t W = 256, H = 128;
    std::vector<std::vector<std::uint8_t>> scan(3, std::vector<std::uint8_t>(W * H * 4, 0xC0));
    sf.width = W, sf.height = H, sf.format = 28, sf.count = 3, sf.current = 0;
    for (int i = 0; i < 3; ++i) sf.buffers[i] = reinterpret_cast<std::uintptr_t>(scan[i].data());

    SplitFrame bad = sf;
    bad.mode = kSplitNone;
    CHECK(o.Split(bad) == kSplitOff && count() == 0);
    bad = sf, bad.format = 24;
    CHECK(o.Split(bad) == kSplitHdr && count() == 0);
    bad = sf, bad.current = 3;
    CHECK(o.Split(bad) == kSplitNoFlip && count() == 0);

    // Simulate two render latencies and both layouts. A retained half must come only from
    // the presented buffer, and after warm-up neither half may be missing during camera cuts.
    for (int mode : {kSplitVertical, kSplitHorizontal}) {
        for (int lag : {1, 2}) {
            for (auto& b : scan) std::memset(b.data(), 0xC0, 64);
            bad = sf; bad.mode = kSplitNone; reset(); CHECK(o.Split(bad) == kSplitOff);
            sf.mode = mode;
            int running = 0;
            for (int k = 0; k < 64; ++k) {
                sf.view = (k / 4) & 1;
                sf.settled = (k % 4) >= 2;
                sf.current = static_cast<std::uint32_t>((k + 3 - lag) % 3);
                const int previous = ReadMarker(scan[sf.current].data(), mode);
                const int retained = k >= 3 && previous > 0 ? previous : 0;
                const int fresh = sf.settled ? 1 << sf.view : 0;
                const int mask = retained | fresh;
                reset();
                const int st = o.Split(sf);
                CHECK(st == (mask == 3 ? kSplitRunning : kSplitWaiting));
                if (k >= 16) CHECK(st == kSplitRunning);
                if (st == kSplitRunning) ++running;
                CHECK(count() == 4u);  // a fixed run: half, half, marker, divider (a fresh half's slot is blank)
                const std::uint8_t* items = buf;
                for (int v = 0; v < 2; ++v) {
                    if (fresh & (1 << v)) {
                        CHECK(Get<std::uint64_t>(items, 0) == 0 && Get<std::uint32_t>(items, 44) == 0 &&
                              Get<float>(items, 20) == Get<float>(items, 12));  // blank: zero area, transparent
                        items += kItemBytes;
                        continue;
                    }
                    const NRect h = SplitHalf(mode, v);
                    const bool have = (retained & (1 << v)) != 0;
                    CHECK(Get<std::uint64_t>(items, 0) == (have ? o.ScanTexture(sf.current) : 0));
                    CHECK(Get<std::uint32_t>(items, 44) == (have ? 0xFFFFFFFFu : 0xFF000000u));
                    CHECK(Get<float>(items, 12) == h.x1 && Get<float>(items, 16) == h.y1 &&
                          Get<float>(items, 20) == h.x2 && Get<float>(items, 24) == h.y2 &&
                          Get<float>(items, 64) == h.x1 && Get<float>(items, 68) == h.y1);
                    if (have) {
                        CHECK(o.SplitSource() == static_cast<int>(sf.current));
                        const auto* obj = reinterpret_cast<const std::uint8_t*>(o.ScanTexture(sf.current));
                        CHECK(Get<std::uint64_t>(obj, 0x18) == sf.buffers[sf.current]);
                        const auto* ts = reinterpret_cast<const std::uint32_t*>(Get<std::uint64_t>(obj, 0x78));
                        CHECK(((ts[3] >> 20) & 0x1F) == kSw64KbRX);
                        CHECK(((ts[3] >> 9) & 7) == 1);  // sampled alpha is opaque
                    }
                    items += kItemBytes;
                }
                const std::uint32_t rgba = MarkerRgba(mode, mask);
                const std::uint32_t bytes = Get<std::uint32_t>(items, 44);
                CHECK(bytes == ((rgba >> 24) | ((rgba >> 8) & 0xFF00u) | ((rgba << 8) & 0xFF0000u) | (rgba << 24)));
                CHECK(Get<std::uint32_t>(items + kItemBytes, 44) == 0xFF000000u);
                auto& dst = scan[k % 3];
                for (int p = 0; p < 4; ++p) std::memcpy(&dst[p * 4], &bytes, 4);
            }
            CHECK(running >= 48);
        }
    }
    // No presented marker: stale/unavailable sources must not be sampled.
    for (auto& b : scan) std::memset(b.data(), 0xC0, 64);
    sf.settled = false;
    int st = 0;
    for (int k = 0; k < 95; ++k) { reset(); st = o.Split(sf); }
    CHECK(st == kSplitNoSource && o.SplitSource() == -1 && count() == 4);
    // A full list: nothing written, counted as a drop.
    std::uint32_t full = kMaxItems - 1;
    std::memcpy(buf + kCountOffset, &full, 4);
    o.Split(sf);
    CHECK(count() == kMaxItems - 1);
    CHECK(g_acq == g_rel);
    g_acq = g_rel = 0;
    g_fake = nullptr;
}
}  // namespace

int main() {
    TestRasterReuse();
    TestSameBufferOrder();
    TestSplitHelpers();
    TestSplitFlow();
    TestTSharp();
    TestPatchTexture();
    TestWriteItem();
    TestTexHeight();
    TestBoundsAndHash();
    TestStraightAlpha();
    TestOverlayFlow();
    if (g_fail) {
        std::printf("%d gpu-overlay test(s) FAILED\n", g_fail);
        return 1;
    }
    std::printf("all gpu-overlay tests passed\n");
    return 0;
}
