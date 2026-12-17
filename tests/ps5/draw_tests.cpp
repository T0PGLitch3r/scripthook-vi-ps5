// Tests of the PS5 menu renderer (platforms/ps5/runtime/draw.h): the UI_* capture backend into the shared
// draw list (engine/draw.h), the pad claim, and the CPU rasterizer on every surface format. No console needed.
#include "draw.h"

#include <shvi/shvi.hpp>
#include <shvi/ui.hpp>
#include <shvi/vi_ui.hpp>

#include <algorithm>
#include <cstdio>
#include <vector>

using namespace shvi::ps5;
using DrawItem = shvi::draw::Item;
using shvi::draw::DrawList;
using shvi::draw::kFontBold;
using shvi::draw::kFontDisplay;
using shvi::draw::kFontRegular;

static int g_failures = 0;
#define CHECK(c)                                                              \
    do {                                                                      \
        if (!(c)) {                                                           \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);          \
            ++g_failures;                                                     \
        }                                                                     \
    } while (0)

struct Recorder final : shvi::engine::NativeBackend {
    std::vector<std::uint64_t> hashes, args;
    std::uint64_t ret[4] = {7, 0, 0, 0};
    void Begin(std::uint64_t h) override { hashes.push_back(h); }
    void Push(std::uint64_t v) override { args.push_back(v); }
    std::uint64_t* Call() override { return ret; }
    bool Exists(std::uint64_t h) override { return h == 42; }
};

struct Image {
    std::uint32_t w, h, pitch;
    std::vector<std::uint32_t> px;
    shvi_ps5_surface s;
    Image(std::uint32_t w_, std::uint32_t h_, std::uint32_t fmt = SHVI_PS5_FMT_B8G8R8A8, std::uint32_t pad = 0)
        : w(w_), h(h_), pitch(w_ + pad), px(std::size_t(pitch) * h_, 0xDEADBEEFu), s{px.data(), w_, h_, pitch, fmt} {
        Fill(s, 0x000000FF);
    }
    std::uint32_t At(std::uint32_t x, std::uint32_t y) const { return px[std::size_t(y) * pitch + x]; }
    // Ink: pixels that differ from the black fill.
    void InkBox(int& x0, int& x1, int& n) const {
        x0 = int(w), x1 = -1, n = 0;
        for (std::uint32_t y = 0; y < h; ++y)
            for (std::uint32_t x = 0; x < w; ++x)
                if ((At(x, y) & 0xFFFFFF) != 0) { x0 = std::min(x0, int(x)); x1 = std::max(x1, int(x)); ++n; }
    }
};

static DrawItem Rect(float x, float y, float w, float h, std::uint32_t rgba) {
    DrawItem it;
    it.x = x, it.y = y, it.w = w, it.h = h, it.rgba = rgba;
    return it;
}
static DrawItem Text(const char* s, float x, float y, float scale, int align, int font = kFontRegular) {
    DrawItem it;
    it.kind = DrawItem::Kind::Text;
    it.text = s, it.x = x, it.y = y, it.scale = scale, it.align = align, it.font = font, it.rgba = 0xFFFFFFFF;
    return it;
}

static void TestCapture() {
    DrawList& list = shvi::draw::List();
    list.Clear();
    Recorder inner;
    DrawNatives n(inner);
    PadClaim claim;
    shvi::draw::SetPlatform(&claim);
    using shvi::sdk::EngineHash;
    // UI_DRAW_RECT(x, y, w, h, rgba): captured, not forwarded.
    n.Begin(EngineHash("UI_DRAW_RECT"));
    for (float v : {0.1f, 0.2f, 0.3f, 0.4f}) n.Push(shvi_f2u(v));
    n.Push(0x11223344u);
    CHECK(n.Call()[0] == 0);
    // UI_DRAW_TEXT(utf8, x, y, scale, font, rgba, align); the text is copied.
    char text[] = "Hello";
    n.Begin(EngineHash("UI_DRAW_TEXT"));
    for (std::uint64_t v : {shvi_p2u(text), shvi_f2u(0.5f), shvi_f2u(0.25f), shvi_f2u(0.4f), std::uint64_t(1),
                            std::uint64_t(0xFFFFFFFFu), std::uint64_t(2)})
        n.Push(v);
    n.Call();
    text[0] = 'J';
    // A text with a null pointer is dropped; everything else goes to the inner backend.
    n.Begin(EngineHash("UI_DRAW_TEXT"));
    for (int i = 0; i < 7; ++i) n.Push(0);
    n.Call();
    n.Begin(42);
    n.Push(9);
    CHECK(n.Call()[0] == 7);
    CHECK(inner.hashes.size() == 1 && inner.hashes[0] == 42 && inner.args.size() == 1 && inner.args[0] == 9);
    CHECK(n.Exists(EngineHash("UI_DRAW_RECT")) && n.Exists(EngineHash("UI_DISABLE_MENU_CONTROLS")) && n.Exists(42));
    CHECK(!n.Exists(43));

    CHECK(list.Pending() == 2);
    CHECK(list.Front()->empty());
    list.Publish();
    auto f = list.Front();
    CHECK(f->size() == 2 && list.Pending() == 0);
    const DrawItem& r = (*f)[0];
    CHECK(r.kind == DrawItem::Kind::Rect && r.x == 0.1f && r.h == 0.4f && r.rgba == 0x11223344u);
    const DrawItem& t = (*f)[1];
    CHECK(t.kind == DrawItem::Kind::Text && t.text == "Hello" && t.y == 0.25f && t.font == kFontBold && t.align == 2);
    list.Clear();
    CHECK(list.Front()->empty());
    CHECK(f->size() == 2);  // a frame the flip thread still holds stays intact

    // UI_DISABLE_MENU_CONTROLS holds for the frame it was called in and the next pad reads.
    CHECK(!claim.Claimed());
    n.Begin(EngineHash("UI_DISABLE_MENU_CONTROLS"));
    n.Call();
    CHECK(claim.Claimed());
    claim.EndFrame();
    CHECK(claim.Claimed());
    claim.EndFrame();
    CHECK(!claim.Claimed());
    shvi::draw::SetPlatform(nullptr);
}

static void TestRects() {
    Image im(100, 50);
    CHECK(Rasterize({Rect(0.1f, 0.2f, 0.5f, 0.4f, 0xFF0000FF)}, im.s) == 1);
    CHECK(im.At(30, 20) == 0xFFFF0000u);  // B8G8R8A8: opaque red
    CHECK(im.At(10, 10) == 0xFFFF0000u && im.At(59, 29) == 0xFFFF0000u);
    CHECK(im.At(9, 10) == 0xFF000000u && im.At(60, 29) == 0xFF000000u && im.At(30, 30) == 0xFF000000u);
    // Half-transparent blue over black.
    Rasterize({Rect(0, 0, 0.05f, 0.1f, 0x0000FF80)}, im.s);
    std::uint32_t b = im.At(1, 1) & 0xFF;
    CHECK(b >= 126 && b <= 130 && (im.At(1, 1) & 0x00FFFF00) == 0);
    // Off-surface and transparent items draw nothing and don't crash; hairlines keep one pixel.
    CHECK(Rasterize({Rect(-2, -2, 1, 1, 0xFFFFFFFF), Rect(1.5f, 0, 1, 1, 0xFFFFFFFF), Rect(0, 0, 1, 1, 0xFFFFFF00)}, im.s) == 0);
    CHECK(Rasterize({Rect(0.9f, 0.9f, 0.001f, 0.001f, 0x00FF00FF)}, im.s) == 1 && im.At(90, 45) == 0xFF00FF00u);
    // Bad surfaces.
    shvi_ps5_surface bad = im.s;
    bad.pitch = 10;
    CHECK(Rasterize({Rect(0, 0, 1, 1, 0xFFFFFFFF)}, bad) == 0);
    bad = im.s;
    bad.pixels = nullptr;
    CHECK(Rasterize({Rect(0, 0, 1, 1, 0xFFFFFFFF)}, bad) == 0);
}

static void TestFormats() {
    Image rgba(8, 8, SHVI_PS5_FMT_R8G8B8A8);
    Rasterize({Rect(0, 0, 1, 1, 0xFF0000FF)}, rgba.s);
    CHECK(rgba.At(3, 3) == 0xFF0000FFu);  // bytes R,G,B,A
    Image ten(8, 8, SHVI_PS5_FMT_A2R10G10B10);
    CHECK(ten.At(0, 0) == 0xC0000000u);  // the black fill
    Rasterize({Rect(0, 0, 1, 1, 0xFFFFFFFF)}, ten.s);
    CHECK(ten.At(3, 3) == 0xFFFFFFFFu);
    Rasterize({Rect(0, 0, 1, 1, 0x00FF00FF)}, ten.s);
    CHECK(ten.At(3, 3) == (0xC0000000u | 0x3FFu << 10));
    // HDR10 (GTA VI's scan-out on HDR output): R in the low bits, code values are PQ of BT.2020 at the
    // 203-nit reference white. sRGB white -> PQ(203 nits) = 0.5806 -> code 594 on every channel.
    const Hdr10 white = ToHdr10(0xFFFFFFFF);
    CHECK(white.r == white.g && white.g == white.b && white.r >= 592 && white.r <= 596);
    const Hdr10 black = ToHdr10(0x000000FF);
    CHECK(black.r == 0 && black.g == 0 && black.b == 0);
    const Hdr10 red = ToHdr10(0xFF0000FF);  // BT.709 red is inside BT.2020: R high, G and B low but not 0
    CHECK(red.r > red.g && red.g > red.b && red.b > 0 && red.r < white.r);
    Image hdr(8, 8, SHVI_PS5_FMT_R10G10B10A2_HDR10);
    CHECK(hdr.At(0, 0) == 0xC0000000u);  // the black fill
    Rasterize({Rect(0, 0, 1, 1, 0xFF0000FF)}, hdr.s);
    CHECK(hdr.At(3, 3) == (0xC0000000u | std::uint32_t(red.b) << 20 | std::uint32_t(red.g) << 10 | std::uint32_t(red.r)));
    // Half-transparent white over black lands half-way in code values.
    Image half(8, 8, SHVI_PS5_FMT_R10G10B10A2_HDR10);
    Rasterize({Rect(0, 0, 1, 1, 0xFFFFFF80)}, half.s);
    const int mid = int(half.At(3, 3) & 0x3FF);
    CHECK(mid >= white.r / 2 - 3 && mid <= white.r / 2 + 3);
    // The pitch padding past the width is never written.
    Image padded(10, 4, SHVI_PS5_FMT_B8G8R8A8, 6);
    Rasterize({Rect(0, 0, 1, 1, 0xFFFFFFFF), Text("WWWWWWWW", 0, 0, 1.0f, 0)}, padded.s);
    bool untouched = true;
    for (std::uint32_t y = 0; y < 4; ++y)
        for (std::uint32_t x = 10; x < 16; ++x) untouched = untouched && padded.At(x, y) == 0xDEADBEEFu;
    CHECK(untouched);
}

static void TestText() {
    const float scale = 0.5f;  // 0.5 x 400 x 0.06 = 12 px lines
    int x0, x1, n;
    Image left(400, 400);
    CHECK(Rasterize({Text("Menu", 0.25f, 0.5f, scale, 0)}, left.s) == 1);
    left.InkBox(x0, x1, n);
    const float wpx = TextWidthPx("Menu", 12.0f, kFontRegular);
    CHECK(n > 20 && x0 >= 99 && x0 <= 103 && float(x1 - 100) <= wpx + 1);
    Image right(400, 400);
    Rasterize({Text("Menu", 0.75f, 0.5f, scale, 2)}, right.s);
    right.InkBox(x0, x1, n);
    CHECK(n > 20 && x1 <= 301 && x1 >= 295 && float(300 - x0) <= wpx + 1);
    Image centre(400, 400);
    Rasterize({Text("Menu", 0.5f, 0.5f, scale, 1)}, centre.s);
    centre.InkBox(x0, x1, n);
    CHECK(n > 20 && std::abs((x0 + x1) / 2 - 200) <= 2);
    // Bold is wider than regular; display draws with the bold face.
    CHECK(TextWidthPx("Settings", 20, kFontBold) > TextWidthPx("Settings", 20, kFontRegular));
    CHECK(TextWidthPx("Settings", 20, kFontDisplay) == TextWidthPx("Settings", 20, kFontBold));
    // Width scales with size; UTF-8 characters count as one glyph; control bytes as none.
    CHECK(TextWidthPx("ab", 40, 0) > 1.99f * TextWidthPx("ab", 20, 0));
    CHECK(TextWidthPx("\xC3\xA9", 20, 0) == TextWidthPx("?", 20, 0));
    CHECK(TextWidthPx("a\tb", 20, 0) == TextWidthPx("ab", 20, 0));
    // Too small, empty, transparent, or entirely off-surface: nothing drawn.
    Image im(100, 100);
    CHECK(Rasterize({Text("x", 0.5f, 0.5f, 0.1f, 0), Text("", 0.5f, 0.5f, 1, 0), Text("off", 2.0f, 0.5f, 1, 0)}, im.s) == 0);
    DrawItem clear = Text("x", 0.5f, 0.5f, 1, 0);
    clear.rgba = 0xFFFFFF00;
    CHECK(Rasterize({clear}, im.s) == 0);
    // Text running off the edges clips.
    CHECK(Rasterize({Text("Clipped text", -0.2f, -0.05f, 2.0f, 0), Text("Clipped", 0.9f, 0.95f, 2.0f, 0)}, im.s) == 2);
}

// ABI 1.11 draw_image items reach the PS5 renderer through the shared list; it has no textures, so they
// draw nothing (no garbage, no crash) and the items around them still draw.
static void TestImagesSkipped() {
    DrawList list;
    list.AddImage(3, 0.0f, 0.0f, 1.0f, 1.0f, 0xFFFFFFFFu);
    list.AddRect(0.5f, 0.5f, 0.5f, 0.5f, 0x00FF00FFu);
    list.AddImage(0, 0.0f, 0.0f, 1.0f, -1.0f, 0xFFFFFFFFu);  // id 0, aspect-keeping height: still skipped
    list.Publish();
    auto f = list.Front();
    CHECK(f->size() == 3 && (*f)[0].kind == DrawItem::Kind::Image && (*f)[0].texture == 3 && (*f)[2].h == -1.0f);
    Image im(40, 20);
    CHECK(Rasterize(*f, im.s) == 1);
    CHECK(im.At(5, 5) == 0xFF000000u);    // under the image: the black fill
    CHECK(im.At(30, 15) == 0xFF00FF00u);  // the rect after it
    Image only(8, 8);
    CHECK(Rasterize({(*f)[0]}, only.s) == 0);
    int x0, x1, ink;
    only.InkBox(x0, x1, ink);
    CHECK(ink == 0);
}

extern "C" int shvi_ps5_image_set(std::uint32_t id, const std::uint8_t* rgba, std::uint32_t w, std::uint32_t h);

// A registered image is scaled into its box (h <= 0: the image's aspect), alpha-blended and tinted.
static void TestImagesDrawn() {
    // 2 x 1: opaque red | half-transparent blue
    static const std::uint8_t px[] = {255, 0, 0, 255, 0, 0, 255, 128};
    CHECK(shvi_ps5_image_set(9, px, 2, 1) == 0);
    CHECK(shvi_ps5_image_set(0, px, 2, 1) != 0 && shvi_ps5_image_set(5000, px, 2, 1) != 0);
    DrawList list;
    list.AddImage(9, 0.0f, 0.0f, 0.5f, 0.0f, 0xFFFFFFFFu);  // 40 px wide, keep aspect: 20 px high
    list.Publish();
    auto f = list.Front();
    Image im(80, 40, SHVI_PS5_FMT_R8G8B8A8);
    CHECK(Rasterize(*f, im.s) == 1);
    const auto ch = [&](std::uint32_t x, std::uint32_t y, int k) { return int((im.At(x, y) >> (8 * k)) & 0xFF); };
    CHECK(ch(2, 5, 0) == 255 && ch(2, 5, 2) == 0);                    // left: red
    CHECK(ch(38, 5, 0) == 0 && ch(38, 5, 2) >= 120 && ch(38, 5, 2) <= 136);  // right: half blue over black
    CHECK(ch(2, 25, 0) == 0 && ch(60, 5, 0) == 0);                    // nothing outside the box
    // Unregistering stops drawing.
    shvi_ps5_image_set(9, nullptr, 0, 0);
    Image none(8, 8);
    CHECK(Rasterize(*f, none.s) == 0);
}

// The SDK's menu, laid out by shvi::ui and drawn the way vi::EngineBackend hands it over.
static void TestMenuFrame() {
    shvi::ui::Menu menu("SCRIPTHOOK VI");
    bool flag = true;
    int n = 3;
    menu.Root().Section("PLAYER").Toggle("God mode", &flag).Int("Wanted", &n, 0, 5).Button("Heal", [] {});
    menu.SetOpen(true);
    shvi::ui::Style st;
    DrawList list;
    for (const auto& c : menu.Layout(st)) {
        int align = c.align == shvi::ui::Align::Left ? 0 : c.align == shvi::ui::Align::Center ? 1 : 2;
        if (c.kind == shvi::ui::DrawCmd::Rect) list.AddRect(c.x, c.y, c.w, c.h, shvi::vi::PackRgba(c.color));
        else list.AddText(c.text, c.x, c.y, c.scale, shvi::vi::PackRgba(c.color), align, c.font);
    }
    list.Publish();
    Image im(1280, 720);
    auto f = list.Front();
    CHECK(Rasterize(*f, im.s) == int(f->size()));
    // The accent stripe under the header, opaque pink.
    std::uint32_t sx = std::uint32_t((st.x + st.width * 0.5f) * 1280);
    std::uint32_t sy = std::uint32_t((st.y + st.headerHeight + st.accentHeight * 0.5f) * 720);
    CHECK(im.At(sx, sy) == (0xFF000000u | 236u << 16 | 72u << 8 | 153u));
    // Nothing left of the menu panel.
    int x0, x1, ink;
    im.InkBox(x0, x1, ink);
    CHECK(x0 >= int(st.x * 1280) - 1 && x1 <= int((st.x + st.width) * 1280) + 1);
}

// The game's flip buffers are GFX10 SW_64K_R_X tiled (16 pipes, 4 bytes per pixel, pipe/bank xor 0): recovered
// from a framebuffer dump of GTA VI on hardware (platforms/ps5/README.md, "Drawing").
static void TestTiledAddress() {
    // Byte-address bits of the addrlib pattern, x/y in pixels:
    // b2 x0, b3 x1, b4 y0, b5 y1, b6 y2, b7 x2, b8 x3^y3, b9 x4^y4, b10 x6^y5, b11 x5^y6, b12 y3, b13 x4, b14 y6, b15 x6.
    auto ref = [](std::uint32_t x, std::uint32_t y) {
        auto b = [](std::uint32_t v, int i) { return (v >> i) & 1u; };
        std::uint32_t a = b(x, 0) << 2 | b(x, 1) << 3 | b(y, 0) << 4 | b(y, 1) << 5 | b(y, 2) << 6 | b(x, 2) << 7 |
                          (b(x, 3) ^ b(y, 3)) << 8 | (b(x, 4) ^ b(y, 4)) << 9 | (b(x, 6) ^ b(y, 5)) << 10 |
                          (b(x, 5) ^ b(y, 6)) << 11 | b(y, 3) << 12 | b(x, 4) << 13 | b(y, 6) << 14 | b(x, 6) << 15;
        return a;
    };
    // Inside one tile: matches the pattern, and every pixel gets its own 4-byte slot.
    std::vector<int> seen(16384, 0);
    bool match = true;
    for (std::uint32_t y = 0; y < 128; ++y)
        for (std::uint32_t x = 0; x < 128; ++x) {
            std::size_t off = TiledOffset(x, y, 3840);
            match = match && off == ref(x, y);
            if (off % 4 == 0 && off < 65536) ++seen[off / 4];
        }
    CHECK(match);
    CHECK(std::count(seen.begin(), seen.end(), 1) == 16384);
    // Tiles are 64 KiB, row-major, the row as wide as the pitch rounded up to 128 pixels.
    CHECK(TiledOffset(128, 0, 3840) == 65536);
    CHECK(TiledOffset(0, 128, 3840) == 30u * 65536);
    CHECK(TiledOffset(0, 128, 1000) == 8u * 65536);
    CHECK(TiledOffset(3839, 2159, 3840) == (16u * 30 + 29) * 65536 + ref(127, 2159 % 128));
}

// Drawing into a tiled surface puts every pixel where the linear renderer puts it.
static void TestTiledRaster() {
    const std::uint32_t W = 300, H = 200, P = 384;  // 3 x 2 tiles
    DrawList list;
    list.AddRect(0.1f, 0.15f, 0.5f, 0.4f, 0xEC4899C0u);
    list.AddRect(0.6f, 0.6f, 0.001f, 0.3f, 0xFFFFFFFFu);  // hairline
    list.AddText("Tiled 123", 0.12f, 0.2f, 0.6f, 0xF8FAFCFFu, 0, kFontBold);
    list.Publish();
    auto f = list.Front();

    Image lin(W, H, SHVI_PS5_FMT_R8G8B8A8);
    CHECK(Rasterize(*f, lin.s) == 3);

    std::vector<std::uint32_t> tiled(std::size_t(TiledOffset(P - 1, 255, P)) / 4 + 1, 0xDEADBEEFu);
    shvi_ps5_surface ts{tiled.data(), W, H, P, SHVI_PS5_FMT_R8G8B8A8, SHVI_PS5_TILE_GFX10_64K_R_X};
    Fill(ts, 0x000000FF);
    CHECK(Rasterize(*f, ts) == 3);
    int diff = 0;
    for (std::uint32_t y = 0; y < H; ++y)
        for (std::uint32_t x = 0; x < W; ++x)
            diff += tiled[TiledOffset(x, y, P) / 4] != lin.At(x, y);
    CHECK(diff == 0);
    // Padding past width x height is never touched.
    CHECK(tiled[TiledOffset(W, 0, P) / 4] == 0xDEADBEEFu);
    CHECK(tiled[TiledOffset(0, H, P) / 4] == 0xDEADBEEFu);
}

int main() {
    TestCapture();
    TestRects();
    TestFormats();
    TestText();
    TestImagesSkipped();
    TestImagesDrawn();
    TestMenuFrame();
    TestTiledAddress();
    TestTiledRaster();
    if (g_failures) {
        std::printf("%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("ps5 draw tests passed\n");
    return 0;
}
