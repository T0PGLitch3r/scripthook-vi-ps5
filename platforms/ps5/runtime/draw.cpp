// PS5 menu drawing (see draw.h).
#include "draw.h"

#include <shvi/shvi.hpp>

#include <algorithm>
#include <cmath>

namespace shvi::ps5 {
namespace {

struct BakedGlyph {
    std::uint32_t offset;  // into the face's pixel string
    std::uint8_t w, h;
    std::int8_t xoff, yoff;  // from the pen and the top of the line, baked pixels
    std::uint16_t advance;   // baked pixels x 16
};
#include "menu_font.inc"
constexpr float kBakePx = 32.0f;  // tools/fontbake was run with 32

struct Face {
    const BakedGlyph* glyphs;
    const char* pixels;
};
const Face kFaces[2] = {{kRegularGlyphs, kRegularPixels}, {kBoldGlyphs, kBoldPixels}};
const Face& FaceOf(int font) { return kFaces[font == draw::kFontBold || font == draw::kFontDisplay ? 1 : 0]; }

constexpr std::uint64_t kDrawRect = sdk::EngineHash("UI_DRAW_RECT");
constexpr std::uint64_t kDrawText = sdk::EngineHash("UI_DRAW_TEXT");
constexpr std::uint64_t kDisableControls = sdk::EngineHash("UI_DISABLE_MENU_CONTROLS");

// Calls fn(glyph) for each byte sequence of a UTF-8 string. It passes printable ASCII as itself. It passes
// any other character as '?'. It skips control bytes.
template <class Fn>
void ForEachGlyph(std::string_view s, const Face& f, Fn fn) {
    for (std::size_t i = 0; i < s.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c >= 0x80) {
            if (c < 0xC0) continue;  // continuation byte of a character already drawn
            c = '?';
        }
        if (c < 32 || c > 126) continue;
        fn(f.glyphs[c - 32]);
    }
}

// 0..15 coverage of a baked glyph pixel, 0 outside it.
inline int Coverage(const Face& f, const BakedGlyph& g, int x, int y) {
    if (x < 0 || y < 0 || x >= g.w || y >= g.h) return 0;
    char c = f.pixels[g.offset + static_cast<std::uint32_t>(y) * g.w + static_cast<std::uint32_t>(x)];
    return c <= '9' ? c - '0' : c - 'a' + 10;
}

float Sample(const Face& f, const BakedGlyph& g, float u, float v) {  // bilinear, 0..1
    int x0 = static_cast<int>(std::floor(u)), y0 = static_cast<int>(std::floor(v));
    float fx = u - static_cast<float>(x0), fy = v - static_cast<float>(y0);
    float a = static_cast<float>(Coverage(f, g, x0, y0)), b = static_cast<float>(Coverage(f, g, x0 + 1, y0));
    float c = static_cast<float>(Coverage(f, g, x0, y0 + 1)), d = static_cast<float>(Coverage(f, g, x0 + 1, y0 + 1));
    return ((a + (b - a) * fx) * (1 - fy) + (c + (d - c) * fx) * fy) / 15.0f;
}

// ---- pixels
struct Rgba {
    int r, g, b, a;
};
Rgba Unpack(std::uint32_t c) {
    return {int(c >> 24), int((c >> 16) & 0xFF), int((c >> 8) & 0xFF), int(c & 0xFF)};
}
inline int Mix(int dst, int src, int a) {  // a in 0..256
    return dst + (((src - dst) * a) >> 8);
}

// ---- HDR10
// ln, exp and pow without libm: the overlay runs on threads where only plain code is known to be safe, and
// it needs them once per item colour, not per pixel.
double Ln(double x) {  // x > 0
    constexpr double kLn2 = 0.69314718055994530942;
    int e = 0;
    while (x >= 2.0) x *= 0.5, ++e;
    while (x < 1.0) x *= 2.0, --e;
    const double y = (x - 1.0) / (x + 1.0), y2 = y * y;  // ln x = 2 atanh(y), y in [0, 1/3)
    double term = y, sum = 0.0;
    for (int k = 1; k < 60; k += 2) {
        sum += term / k;
        term *= y2;
    }
    return 2.0 * sum + e * kLn2;
}
double Exp(double x) {
    constexpr double kLn2 = 0.69314718055994530942;
    if (x < -700.0) return 0.0;
    int n = static_cast<int>(x / kLn2);
    if (x < n * kLn2) --n;
    const double r = x - n * kLn2;  // [0, ln 2)
    double term = 1.0, sum = 1.0;
    for (int k = 1; k < 30; ++k) {
        term *= r / k;
        sum += term;
    }
    for (; n > 0; --n) sum *= 2.0;
    for (; n < 0; ++n) sum *= 0.5;
    return sum;
}
double Pow(double a, double b) { return a <= 0.0 ? 0.0 : Exp(b * Ln(a)); }

double SrgbToLinear(int v8) {
    const double v = v8 / 255.0;
    return v <= 0.04045 ? v / 12.92 : Pow((v + 0.055) / 1.055, 2.4);
}
int PqCode(double nits) {  // SMPTE ST 2084 inverse EOTF, 10-bit full range
    constexpr double m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    const double y = nits <= 0.0 ? 0.0 : (nits >= 10000.0 ? 1.0 : nits / 10000.0);
    const double ym = Pow(y, m1);
    const double n = Pow((c1 + c2 * ym) / (1.0 + c3 * ym), m2);
    const int code = static_cast<int>(n * 1023.0 + 0.5);
    return code < 0 ? 0 : (code > 1023 ? 1023 : code);
}

// A colour as the surface stores it: 0..255 channels, or 0..1023 HDR10 code values on an HDR10 surface.
Rgba ForSurface(const Rgba& c, std::uint32_t format) {
    if (format != SHVI_PS5_FMT_R10G10B10A2_HDR10) return c;
    const Hdr10 h = ToHdr10(std::uint32_t(c.r) << 24 | std::uint32_t(c.g) << 16 | std::uint32_t(c.b) << 8 | 0xFFu);
    return {h.r, h.g, h.b, c.a};
}

// src-over of colour c with coverage a (0..256) onto one pixel.
inline void Blend(std::uint32_t* p, std::uint32_t format, const Rgba& c, int a) {
    if (a <= 0) return;
    std::uint32_t d = *p;
    switch (format) {
    case SHVI_PS5_FMT_R8G8B8A8_STRAIGHT: {  // bytes R, G, B, A; straight alpha, "over" onto a transparent canvas
        const int s = a >= 256 ? 255 : (a * 255 + 128) >> 8;
        const int da = int(d >> 24);
        const int keep = da * (255 - s);  // destination weight x255
        const int oa255 = s * 255 + keep; // out alpha x255
        if (oa255 <= 0) { *p = 0; return; }
        auto ch = [&](int src, int dst) { return (src * s * 255 + dst * keep + oa255 / 2) / oa255; };
        const int r = ch(c.r, int(d & 0xFF)), g = ch(c.g, int((d >> 8) & 0xFF)), b = ch(c.b, int((d >> 16) & 0xFF));
        *p = std::uint32_t((oa255 + 127) / 255) << 24 | std::uint32_t(b) << 16 | std::uint32_t(g) << 8 | std::uint32_t(r);
        return;
    }
    case SHVI_PS5_FMT_R8G8B8A8: {  // bytes R, G, B, A
        if (a >= 256) { *p = 0xFF000000u | std::uint32_t(c.b) << 16 | std::uint32_t(c.g) << 8 | std::uint32_t(c.r); return; }
        int r = Mix(int(d & 0xFF), c.r, a), g = Mix(int((d >> 8) & 0xFF), c.g, a);
        int b = Mix(int((d >> 16) & 0xFF), c.b, a), da = Mix(int(d >> 24), 255, a);
        *p = std::uint32_t(da) << 24 | std::uint32_t(b) << 16 | std::uint32_t(g) << 8 | std::uint32_t(r);
        return;
    }
    case SHVI_PS5_FMT_A2R10G10B10: {  // A in bits 30..31, R 20..29, G 10..19, B 0..9
        auto ten = [](int v8) { return (v8 << 2) | (v8 >> 6); };
        if (a >= 256) { *p = 3u << 30 | std::uint32_t(ten(c.r)) << 20 | std::uint32_t(ten(c.g)) << 10 | std::uint32_t(ten(c.b)); return; }
        int r = Mix(int((d >> 20) & 0x3FF), ten(c.r), a), g = Mix(int((d >> 10) & 0x3FF), ten(c.g), a);
        int b = Mix(int(d & 0x3FF), ten(c.b), a);
        *p = 3u << 30 | std::uint32_t(r) << 20 | std::uint32_t(g) << 10 | std::uint32_t(b);
        return;
    }
    case SHVI_PS5_FMT_R10G10B10A2_HDR10: {  // R 0..9, G 10..19, B 20..29, A 30..31; c holds code values
        // Blending the PQ codes, not linear light: PQ is close to perceptual, as sRGB is for SDR menus.
        if (a >= 256) { *p = 3u << 30 | std::uint32_t(c.b) << 20 | std::uint32_t(c.g) << 10 | std::uint32_t(c.r); return; }
        int r = Mix(int(d & 0x3FF), c.r, a), g = Mix(int((d >> 10) & 0x3FF), c.g, a);
        int b = Mix(int((d >> 20) & 0x3FF), c.b, a);
        *p = 3u << 30 | std::uint32_t(b) << 20 | std::uint32_t(g) << 10 | std::uint32_t(r);
        return;
    }
    default: {  // SHVI_PS5_FMT_B8G8R8A8: bytes B, G, R, A (A8R8G8B8 as a little-endian word)
        if (a >= 256) { *p = 0xFF000000u | std::uint32_t(c.r) << 16 | std::uint32_t(c.g) << 8 | std::uint32_t(c.b); return; }
        int b = Mix(int(d & 0xFF), c.b, a), g = Mix(int((d >> 8) & 0xFF), c.g, a);
        int r = Mix(int((d >> 16) & 0xFF), c.r, a), da = Mix(int(d >> 24), 255, a);
        *p = std::uint32_t(da) << 24 | std::uint32_t(r) << 16 | std::uint32_t(g) << 8 | std::uint32_t(b);
        return;
    }
    }
}

// ---- addressing
// GFX10 SW_64K_R_X, 16 pipes, 4 bytes per pixel (addrlib GFX10_SW_64K_R_X_1xaa_PATINFO). Each byte-address
// bit of a 64 KiB tile is an XOR of pixel coordinate bits. So a pixel's in-tile offset is kTileX[x] ^ kTileY[y].
//   b2 x0  b3 x1  b4 y0  b5 y1  b6 y2  b7 x2  b8 x3^y3  b9 x4^y4  b10 x6^y5  b11 x5^y6  b12 y3  b13 x4  b14 y6  b15 x6
constexpr std::uint32_t kXBits[7] = {1u << 2, 1u << 3, 1u << 7, 1u << 8, 1u << 9 | 1u << 13, 1u << 11, 1u << 10 | 1u << 15};
constexpr std::uint32_t kYBits[7] = {1u << 4, 1u << 5, 1u << 6, 1u << 8 | 1u << 12, 1u << 9, 1u << 10, 1u << 11 | 1u << 14};
struct TileTable {
    std::uint32_t v[128];
    constexpr explicit TileTable(const std::uint32_t (&bits)[7]) : v{} {
        for (int i = 0; i < 128; ++i)
            for (int b = 0; b < 7; ++b)
                if (i >> b & 1) v[i] ^= bits[b];
    }
};
constexpr TileTable kTileX(kXBits), kTileY(kYBits);
constexpr std::uint32_t kTileLog2 = 7, kTileMask = 127, kTileBytes = 65536;

// Where a surface's pixels live: linear rows or tiles.
struct Target {
    std::uint8_t* base;
    std::size_t rowPixels;   // linear: pitch
    std::size_t tilesPerRow; // tiled: tiles across the pitch
    bool tiled;
    explicit Target(const shvi_ps5_surface& s)
        : base(static_cast<std::uint8_t*>(s.pixels)), rowPixels(s.pitch),
          tilesPerRow((std::size_t(s.pitch) + kTileMask) >> kTileLog2), tiled(s.tiling == SHVI_PS5_TILE_GFX10_64K_R_X) {}
    std::uint32_t* At(int x, int y) const {
        const auto ux = static_cast<std::uint32_t>(x), uy = static_cast<std::uint32_t>(y);
        std::size_t off = tiled ? ((uy >> kTileLog2) * tilesPerRow + (ux >> kTileLog2)) * kTileBytes +
                                      (kTileX.v[ux & kTileMask] ^ kTileY.v[uy & kTileMask])
                                : (uy * rowPixels + ux) * 4;
        return reinterpret_cast<std::uint32_t*>(base + off);
    }
};

// The screen the normalised coordinates map to (W x H pixels), and where the surface sits in it: the surface
// holds the window [ox, ox + width) x [oy, oy + height). A plain surface is the whole screen (0, 0, w, h).
struct View {
    float W, H;
    int ox, oy;
};

bool DrawRect(const shvi_ps5_surface& s, const View& v, const draw::Item& it) {
    const float W = v.W, H = v.H;
    int x0 = static_cast<int>(std::lround(it.x * W)), x1 = static_cast<int>(std::lround((it.x + it.w) * W));
    int y0 = static_cast<int>(std::lround(it.y * H)), y1 = static_cast<int>(std::lround((it.y + it.h) * H));
    if (x1 == x0 && it.w > 0) ++x1;  // a hairline stays one pixel wide at any resolution
    if (y1 == y0 && it.h > 0) ++y1;
    x0 -= v.ox, x1 -= v.ox, y0 -= v.oy, y1 -= v.oy;
    x0 = std::max(x0, 0), y0 = std::max(y0, 0);
    x1 = std::min(x1, int(s.width)), y1 = std::min(y1, int(s.height));
    Rgba c = Unpack(it.rgba);
    if (x0 >= x1 || y0 >= y1 || c.a == 0) return false;
    c = ForSurface(c, s.format);
    const int a = c.a == 255 ? 256 : c.a;
    const Target t(s);
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) Blend(t.At(x, y), s.format, c, a);
    return true;
}

// Images (draw_image): RGBA pixels a mod registered by id (shvi_ps5_image_set); the mod owns them and keeps them
// alive while registered. Drawn scaled (bilinear), tinted by the item's colour; h <= 0 keeps the image's aspect.
struct Image { const std::uint8_t* rgba = nullptr; std::uint32_t w = 0, h = 0; };
constexpr std::uint32_t kMaxImages = 4096;
Image g_images[kMaxImages];

bool DrawImage(const shvi_ps5_surface& s, const View& v, const draw::Item& it) {
    if (it.texture == 0 || it.texture >= kMaxImages) return false;
    const Image im = g_images[it.texture];
    if (!im.rgba || !im.w || !im.h || it.w <= 0) return false;
    const float W = v.W, H = v.H;
    const float wpx = it.w * W;
    const float hpx = it.h > 0 ? it.h * H : wpx * float(im.h) / float(im.w);
    const float fx0 = it.x * W - float(v.ox), fy0 = it.y * H - float(v.oy);
    int x0 = int(std::lround(fx0)), y0 = int(std::lround(fy0));
    int x1 = int(std::lround(fx0 + wpx)), y1 = int(std::lround(fy0 + hpx));
    const int cx0 = std::max(x0, 0), cy0 = std::max(y0, 0), cx1 = std::min(x1, int(s.width)), cy1 = std::min(y1, int(s.height));
    if (cx0 >= cx1 || cy0 >= cy1) return false;
    const Rgba tint = Unpack(it.rgba);
    const Target t(s);
    const float sx = float(im.w) / float(x1 - x0), sy = float(im.h) / float(y1 - y0);
    for (int y = cy0; y < cy1; ++y) {
        const float fy = (float(y - y0) + 0.5f) * sy - 0.5f;
        const int iy = std::clamp(int(fy), 0, int(im.h) - 1), iy2 = std::min(iy + 1, int(im.h) - 1);
        const int wy = std::clamp(int((fy - float(iy)) * 256.0f), 0, 256);
        for (int x = cx0; x < cx1; ++x) {
            const float fx = (float(x - x0) + 0.5f) * sx - 0.5f;
            const int ix = std::clamp(int(fx), 0, int(im.w) - 1), ix2 = std::min(ix + 1, int(im.w) - 1);
            const int wx = std::clamp(int((fx - float(ix)) * 256.0f), 0, 256);
            const std::uint8_t* p00 = im.rgba + (std::size_t(iy) * im.w + ix) * 4;
            const std::uint8_t* p01 = im.rgba + (std::size_t(iy) * im.w + ix2) * 4;
            const std::uint8_t* p10 = im.rgba + (std::size_t(iy2) * im.w + ix) * 4;
            const std::uint8_t* p11 = im.rgba + (std::size_t(iy2) * im.w + ix2) * 4;
            int ch[4];
            for (int k = 0; k < 4; ++k) {
                const int top = p00[k] + (((p01[k] - p00[k]) * wx) >> 8);
                const int bot = p10[k] + (((p11[k] - p10[k]) * wx) >> 8);
                ch[k] = top + (((bot - top) * wy) >> 8);
            }
            Rgba c{ch[0] * tint.r / 255, ch[1] * tint.g / 255, ch[2] * tint.b / 255, ch[3] * tint.a / 255};
            if (c.a <= 0) continue;
            c = ForSurface(c, s.format);
            Blend(t.At(x, y), s.format, c, c.a >= 255 ? 256 : c.a);
        }
    }
    return true;
}

bool DrawText(const shvi_ps5_surface& s, const View& v, const draw::Item& it) {
    const float px = it.scale * v.H * kTextScale;
    Rgba c = Unpack(it.rgba);
    if (!(px >= 1.0f) || it.text.empty() || c.a == 0) return false;
    c = ForSurface(c, s.format);
    const Face& face = FaceOf(it.font);
    const float k = px / kBakePx;
    float pen = it.x * v.W - static_cast<float>(v.ox);
    if (it.align == 1) pen -= TextWidthPx(it.text, px, it.font) * 0.5f;
    else if (it.align == 2) pen -= TextWidthPx(it.text, px, it.font);
    const float top = it.y * v.H - static_cast<float>(v.oy);
    // Shrinking: average 2x2 samples per pixel so thin strokes don't drop out.
    const int ss = k < 1.0f ? 2 : 1;
    const float step = 1.0f / static_cast<float>(ss), inv = 1.0f / k;
    bool touched = false;
    const Target t(s);
    ForEachGlyph(it.text, face, [&](const BakedGlyph& g) {
        if (g.w) {
            const float gx = pen + static_cast<float>(g.xoff) * k, gy = top + static_cast<float>(g.yoff) * k;
            int x0 = std::max(0, static_cast<int>(std::floor(gx))), y0 = std::max(0, static_cast<int>(std::floor(gy)));
            int x1 = std::min(int(s.width), static_cast<int>(std::ceil(gx + g.w * k)) + 1);
            int y1 = std::min(int(s.height), static_cast<int>(std::ceil(gy + g.h * k)) + 1);
            for (int y = y0; y < y1; ++y) {
                for (int x = x0; x < x1; ++x) {
                    float cov = 0;
                    for (int j = 0; j < ss; ++j)
                        for (int i = 0; i < ss; ++i) {
                            float dx = static_cast<float>(x) + (static_cast<float>(i) + 0.5f) * step - gx;
                            float dy = static_cast<float>(y) + (static_cast<float>(j) + 0.5f) * step - gy;
                            cov += Sample(face, g, dx * inv - 0.5f, dy * inv - 0.5f);
                        }
                    int a = static_cast<int>(cov / static_cast<float>(ss * ss) * static_cast<float>(c.a) * (256.0f / 255.0f) + 0.5f);
                    if (a > 0) {
                        Blend(t.At(x, y), s.format, c, std::min(a, 256));
                        touched = true;
                    }
                }
            }
        }
        pen += static_cast<float>(g.advance) / 16.0f * k;
    });
    return touched;
}

}  // namespace

// ---- natives
void DrawNatives::Begin(std::uint64_t hash) {
    argc_ = 0;
    ret_[0] = ret_[1] = ret_[2] = ret_[3] = 0;
    op_ = hash == kDrawRect ? Op::Rect : hash == kDrawText ? Op::Text : hash == kDisableControls ? Op::Disable : Op::Forward;
    if (op_ == Op::Forward) inner_.Begin(hash);
}

void DrawNatives::Push(std::uint64_t value) {
    if (op_ == Op::Forward) inner_.Push(value);
    else if (argc_ < 8) args_[argc_++] = value;
}

std::uint64_t* DrawNatives::Call() {
    auto f = [this](int i) { return shvi_u2f(args_[i]); };
    auto i32 = [this](int i) { return static_cast<std::int32_t>(static_cast<std::uint32_t>(args_[i])); };
    switch (op_) {
    case Op::Forward: return inner_.Call();
    case Op::Rect:
        if (argc_ >= 5) draw::Rect(f(0), f(1), f(2), f(3), static_cast<std::uint32_t>(args_[4]));
        break;
    case Op::Text:
        if (argc_ >= 7)
            draw::Text(reinterpret_cast<const char*>(static_cast<std::uintptr_t>(args_[0])), f(1), f(2), f(3), i32(4),
                       static_cast<std::uint32_t>(args_[5]), i32(6));
        break;
    case Op::Disable: draw::DisableMenuControls(); break;
    }
    return ret_;
}

bool DrawNatives::Exists(std::uint64_t hash) {
    return hash == kDrawRect || hash == kDrawText || hash == kDisableControls || inner_.Exists(hash);
}

// ---- raster
std::size_t TiledOffset(std::uint32_t x, std::uint32_t y, std::uint32_t pitch) {
    shvi_ps5_surface s{nullptr, pitch, 1, pitch, SHVI_PS5_FMT_R8G8B8A8, SHVI_PS5_TILE_GFX10_64K_R_X};
    return reinterpret_cast<std::uintptr_t>(Target(s).At(int(x), int(y)));
}

Hdr10 ToHdr10(std::uint32_t rgba) {
    const double r = SrgbToLinear(int(rgba >> 24)), g = SrgbToLinear(int((rgba >> 16) & 0xFF));
    const double b = SrgbToLinear(int((rgba >> 8) & 0xFF));
    // BT.709 -> BT.2020 primaries, linear light (ITU-R BT.2087)
    const double r2 = 0.6274 * r + 0.3293 * g + 0.0433 * b;
    const double g2 = 0.0691 * r + 0.9195 * g + 0.0114 * b;
    const double b2 = 0.0164 * r + 0.0880 * g + 0.8956 * b;
    return {PqCode(r2 * kHdrReferenceWhiteNits), PqCode(g2 * kHdrReferenceWhiteNits),
            PqCode(b2 * kHdrReferenceWhiteNits)};
}

float TextWidthPx(std::string_view text, float px, int font) {
    std::uint32_t sum = 0;
    ForEachGlyph(text, FaceOf(font), [&](const BakedGlyph& g) { sum += g.advance; });
    return static_cast<float>(sum) / 16.0f * px / kBakePx;
}

int Rasterize(const draw::Frame& frame, const shvi_ps5_surface& s) {
    return RasterizeRegion(frame, s, 0, 0, s.width, s.height);
}

int RasterizeRegion(const draw::Frame& frame, const shvi_ps5_surface& s, int ox, int oy, std::uint32_t screenW,
                    std::uint32_t screenH) {
    if (!s.pixels || !s.width || !s.height || s.pitch < s.width || !screenW || !screenH) return 0;
    const View v{static_cast<float>(screenW), static_cast<float>(screenH), ox, oy};
    int n = 0;
    for (const draw::Item& it : frame) {
        if (it.kind == draw::Item::Kind::Image) {
            n += DrawImage(s, v, it) ? 1 : 0;
            continue;
        }
        n += (it.kind == draw::Item::Kind::Rect ? DrawRect(s, v, it) : DrawText(s, v, it)) ? 1 : 0;
    }
    return n;
}

void Fill(const shvi_ps5_surface& s, std::uint32_t rgba) {
    if (!s.pixels || s.pitch < s.width) return;
    Rgba c = Unpack(rgba);
    c.a = 255;
    c = ForSurface(c, s.format);
    const Target t(s);
    for (int y = 0; y < int(s.height); ++y)
        for (int x = 0; x < int(s.width); ++x) Blend(t.At(x, y), s.format, c, 256);
}

}  // namespace shvi::ps5

// A mod's image for draw_image, by id (1..4095): rgba = w x h straight-alpha RGBA bytes, kept alive by the mod until
// it registers null for that id. The image's size for an item with h <= 0 (keep aspect) comes from here too.
extern "C" int shvi_ps5_image_set(std::uint32_t id, const std::uint8_t* rgba, std::uint32_t w, std::uint32_t h) {
    if (id == 0 || id >= shvi::ps5::kMaxImages) return -1;
    shvi::ps5::g_images[id] = shvi::ps5::Image{rgba, rgba ? w : 0, rgba ? h : 0};
    return 0;
}
extern "C" int shvi_ps5_image_size(std::uint32_t id, std::uint32_t* w, std::uint32_t* h) {
    if (id == 0 || id >= shvi::ps5::kMaxImages || !shvi::ps5::g_images[id].rgba) return -1;
    *w = shvi::ps5::g_images[id].w, *h = shvi::ps5::g_images[id].h;
    return 0;
}
// draw_image for a mod: an image item in this tick's frame.
extern "C" void shvi_ps5_draw_image(std::uint32_t id, float x, float y, float w, float h, std::uint32_t rgba) {
    shvi::draw::List().AddImage(id, x, y, w, h, rgba);
}
