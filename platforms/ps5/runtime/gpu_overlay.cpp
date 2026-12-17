// The GPU overlay. See gpu_overlay.h.
#include "gpu_overlay.h"

#include "draw.h"
#include "runtime.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

namespace shvi::ps5::gpu {
namespace {

template <class T>
void Put(std::uint8_t* p, std::size_t off, T v) {
    std::memcpy(p + off, &v, sizeof v);
}

// Log lines without snprintf: on game threads the image's libc dispatch pointers are not safe.
struct Line {
    char buf[200];
    std::size_t n = 0;
    Line& S(const char* s) {
        while (*s && n < sizeof buf - 1) buf[n++] = *s++;
        return *this;
    }
    Line& X(std::uint64_t v) {
        S("0x");
        int d = 15;
        while (d > 0 && !((v >> (4 * d)) & 0xF)) --d;
        for (; d >= 0 && n < sizeof buf - 1; --d) buf[n++] = "0123456789abcdef"[(v >> (4 * d)) & 0xF];
        return *this;
    }
    const char* C() {
        buf[n] = '\0';
        return buf;
    }
};

}  // namespace

void BuildTSharp(const std::uint32_t tmpl[8], std::uint64_t va, std::uint32_t w, std::uint32_t h, std::uint32_t out[8]) {
    BuildTSharpEx(tmpl, va, w, h, kSwLinear, out);
}

void BuildTSharpEx(const std::uint32_t tmpl[8], std::uint64_t va, std::uint32_t w, std::uint32_t h, std::uint32_t swMode,
                   std::uint32_t out[8]) {
    const std::uint32_t wm1 = w - 1, hm1 = h - 1;
    out[0] = static_cast<std::uint32_t>(va >> 8);                       // BASE_ADDRESS[39:8]
    out[1] = static_cast<std::uint32_t>((va >> 40) & 0xFF)              // BASE_ADDRESS_HI
             | (kGfx10Rgba8Unorm << 20)                                 // FORMAT, MIN_LOD 0
             | ((wm1 & 3u) << 30);                                      // WIDTH_LO
    out[2] = ((wm1 >> 2) & 0xFFFu)                                      // WIDTH_HI
             | ((hm1 & 0x3FFFu) << 14)                                  // HEIGHT
             | (tmpl[2] & 0x80000000u);                                 // RESOURCE_LEVEL as the game sets it
    out[3] = 0xFACu                                                     // DST_SEL X, Y, Z, W
             | (0u << 12) | (0u << 16)                                  // BASE_LEVEL 0, LAST_LEVEL 0
             | ((swMode & 0x1Fu) << 20)                                 // SW_MODE
             | (9u << 28);                                              // TYPE: 2D
    out[4] = 0;                                                         // depth 1, array 1
    out[5] = tmpl[5] & 0xFFFFFF00u;                                     // the game's tail bits, no mip fields
    out[6] = 0;                                                         // no metadata / compression
    out[7] = 0;
}

void PatchTexture(std::uint8_t obj[0x80], std::uint64_t self, std::uint64_t pixels, std::uint64_t tsharp,
                  std::uint32_t w, std::uint32_t h) {
    const std::uint32_t bytes = w * h * 4;
    Put<std::uint32_t>(obj, 0x08, bytes / 4);
    Put<std::uint16_t>(obj, 0x0C, 4);                    // bytes per element
    Put<std::uint64_t>(obj, 0x18, pixels);
    Put<std::uint64_t>(obj, 0x28, self + 0x60);          // the view the draw binds
    Put<std::uint16_t>(obj, 0x38, static_cast<std::uint16_t>(w));
    Put<std::uint16_t>(obj, 0x3A, static_cast<std::uint16_t>(h));
    Put<std::uint16_t>(obj, 0x3C, 1);                    // depth
    obj[0x3E] = 1;                                       // levels
    obj[0x3F] = static_cast<std::uint8_t>(kDxgiRgba8);
    obj[0x43] &= 0x7F;                                   // not sRGB
    Put<std::uint32_t>(obj, 0x54, bytes);
    Put<std::uint64_t>(obj, 0x68, self);                 // the view's texture
    Put<std::uint64_t>(obj, 0x78, tsharp);               // the view's descriptor
}

void WriteItem(std::uint8_t item[kItemBytes], std::uint64_t tex, float x1, float y1, float x2, float y2,
               std::uint32_t rgba, float u1, float v1, float u2, float v2) {
    std::memset(item, 0, kItemBytes);
    Put<std::uint64_t>(item, 0, tex);
    Put<std::int32_t>(item, 8, -1);
    Put<float>(item, 12, x1);
    Put<float>(item, 16, y1);
    Put<float>(item, 20, x2);
    Put<float>(item, 24, y2);
    Put<float>(item, 28, 0.0f);                          // rotation
    Put<std::uint32_t>(item, 32, 0);                     // render id 0: the screen
    Put<std::uint32_t>(item, 40, 2);
    // 0xRRGGBBAA -> bytes r, g, b, a
    Put<std::uint32_t>(item, 44, (rgba >> 24) | ((rgba >> 8) & 0xFF00u) | ((rgba << 8) & 0xFF0000u) | (rgba << 24));
    Put<std::int32_t>(item, 48, -1);                     // no world anchor
    Put<std::uint32_t>(item, 52, kOrderAfterHud);
    Put<std::uint16_t>(item, 56, 0x0104);                // sprite
    Put<float>(item, 64, u1);
    Put<float>(item, 68, v1);
    Put<float>(item, 72, u2);
    Put<float>(item, 76, v2);
}

extern "C" int shvi_ps5_image_size(std::uint32_t id, std::uint32_t* w, std::uint32_t* h);

Box FrameBounds(const draw::Frame& f, std::uint32_t w, std::uint32_t h, int pad) {
    const float W = static_cast<float>(w), H = static_cast<float>(h);
    float x0 = W, y0 = H, x1 = 0, y1 = 0;
    for (const draw::Item& it : f) {
        if ((it.rgba & 0xFF) == 0) continue;
        float a0, b0, a1, b1;
        if (it.kind == draw::Item::Kind::Image) {
            std::uint32_t iw = 0, ih = 0;
            if (it.w <= 0 || shvi_ps5_image_size(it.texture, &iw, &ih) != 0 || !iw) continue;
            const float hh = it.h > 0 ? it.h * H : it.w * W * float(ih) / float(iw);
            a0 = it.x * W, b0 = it.y * H, a1 = (it.x + it.w) * W, b1 = b0 + hh;
        } else if (it.kind == draw::Item::Kind::Rect) {
            if (it.w <= 0 || it.h <= 0) continue;
            a0 = it.x * W, b0 = it.y * H, a1 = (it.x + it.w) * W, b1 = (it.y + it.h) * H;
        } else {
            const float px = it.scale * H * kTextScale;
            if (!(px >= 1.0f) || it.text.empty()) continue;
            const float tw = TextWidthPx(it.text, px, it.font);
            a0 = it.x * W;
            if (it.align == 1) a0 -= tw * 0.5f;
            else if (it.align == 2) a0 -= tw;
            a1 = a0 + tw, b0 = it.y * H, b1 = b0 + px * 1.5f;
        }
        x0 = std::min(x0, a0), y0 = std::min(y0, b0), x1 = std::max(x1, a1), y1 = std::max(y1, b1);
    }
    Box b;
    if (x1 <= x0 || y1 <= y0) return b;
    b.x0 = std::max(0, static_cast<int>(std::floor(x0)) - pad);
    b.y0 = std::max(0, static_cast<int>(std::floor(y0)) - pad);
    b.x1 = std::min(static_cast<int>(w), static_cast<int>(std::ceil(x1)) + pad);
    b.y1 = std::min(static_cast<int>(h), static_cast<int>(std::ceil(y1)) + pad);
    if (b.Empty()) b = Box{};
    return b;
}

std::uint64_t FrameHash(const draw::Frame& f) {
    std::uint64_t hsh = 0xCBF29CE484222325ull;
    auto mix = [&](const void* p, std::size_t n) {
        const auto* c = static_cast<const std::uint8_t*>(p);
        for (std::size_t i = 0; i < n; ++i) hsh = (hsh ^ c[i]) * 0x100000001B3ull;
    };
    for (const draw::Item& it : f) {
        const std::uint8_t kind = static_cast<std::uint8_t>(it.kind);
        const float v[5] = {it.x, it.y, it.w, it.h, it.scale};
        const std::int32_t e[4] = {it.align, it.font, static_cast<std::int32_t>(it.text.size()),
                                   static_cast<std::int32_t>(it.texture)};
        mix(&kind, 1), mix(v, sizeof v), mix(&it.rgba, 4), mix(e, sizeof e), mix(it.text.data(), it.text.size());
    }
    return hsh ^ f.size();
}

bool Overlay::Init(const Env& env) {
    env_ = env;
    if (!env.gpuMem || env.gpuMemSize < kMinBlockBytes || !env.list || !env.listIndex || !env.lock || !env.acquire ||
        !env.release || !env.lookup) {
        Log("gpu-overlay: not available (no GPU memory or an unresolved list/lock/lookup); the flip overlay draws");
        return false;
    }
    const std::uint64_t tmpl = env.lookup(kTemplateTxd, kTemplateName);
    if (!tmpl) {
        Log("gpu-overlay: the template texture is not loaded yet");
        return false;
    }
    std::uint64_t tmplT = 0;
    std::memcpy(&tmplT, reinterpret_cast<const void*>(tmpl + 0x78), 8);
    if (!tmplT) {
        Log("gpu-overlay: the template texture has no descriptor");
        return false;
    }
    std::uint32_t tw[8];
    std::memcpy(tw, reinterpret_cast<const void*>(tmplT), sizeof tw);
    std::memcpy(tmplTs_, tw, sizeof tw);
    texH_ = TexHeightFor(env.gpuMemSize);
    texBytes_ = std::uint64_t(kTexW) * texH_ * 4;
    for (int i = 0; i < 2; ++i) {
        const std::uintptr_t tsharp = env.gpuMem + 0x100 * static_cast<std::uintptr_t>(i);
        obj_[i] = env.gpuMem + 0x400 + 0x80 * static_cast<std::uintptr_t>(i);
        pixels_[i] = env.gpuMem + kHeaderBytes + texBytes_ * static_cast<std::uintptr_t>(i);
        std::uint32_t t[8];
        BuildTSharp(tw, pixels_[i], kTexW, texH_, t);
        std::memcpy(reinterpret_cast<void*>(tsharp), t, sizeof t);
        auto* o = reinterpret_cast<std::uint8_t*>(obj_[i]);
        std::memcpy(o, reinterpret_cast<const void*>(tmpl), 0x80);
        PatchTexture(o, obj_[i], pixels_[i], tsharp, kTexW, texH_);
    }
    // The mirror (kMirror): the template's object and descriptor copied verbatim into our memory, re-pointed
    // only at themselves, still drawing the game's own pixels.
    tmpl_ = static_cast<std::uintptr_t>(tmpl);
    mirror_ = env.gpuMem + 0x600;
    {
        const std::uintptr_t mts = env.gpuMem + 0x200;
        std::memcpy(reinterpret_cast<void*>(mts), tw, sizeof tw);
        auto* m = reinterpret_cast<std::uint8_t*>(mirror_);
        std::memcpy(m, reinterpret_cast<const void*>(tmpl), 0x80);
        Put<std::uint64_t>(m, 0x28, mirror_ + 0x60);
        Put<std::uint64_t>(m, 0x68, mirror_);
        Put<std::uint64_t>(m, 0x78, mts);
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    ready_ = true;
    Log(Line().S("gpu-overlay: ready: textures ").X(obj_[0]).S(" / ").X(obj_[1]).S(" cloned from ").X(tmpl).C());
    return true;
}

int Overlay::Raster(const draw::Frame& frame) {
    std::uint32_t sw = kScreenW, sh = kScreenH;
    Box b = FrameBounds(frame, sw, sh);
    if (b.Empty()) return kRasterEmpty;
    // The GPU draws a frame a few ticks after its item was queued. Never redraw a texture an in-flight
    // frame may still sample: wait until its last push is kReuseTicks old, and keep showing the current one.
    const int next = cur_ < 0 ? 0 : cur_ ^ 1;
    if (pushedAt_[next] && ticks_ - pushedAt_[next] < kReuseTicks) {
        ++deferred_;
        return kRasterDeferred;
    }
    if (static_cast<std::uint32_t>(b.W()) > kTexW || static_cast<std::uint32_t>(b.H()) > texH_) {
        // Too big for the texture at this resolution: lay the screen out smaller (the GPU scales it back up).
        const double s = std::min(double(kTexW) / b.W(), double(texH_) / b.H());
        sw = static_cast<std::uint32_t>(sw * s), sh = static_cast<std::uint32_t>(sh * s);
        b = FrameBounds(frame, sw, sh);
        b.x1 = std::min(b.x1, b.x0 + static_cast<int>(kTexW));
        b.y1 = std::min(b.y1, b.y0 + static_cast<int>(texH_));
        if (b.Empty()) return kRasterEmpty;
    }
    auto* px = reinterpret_cast<std::uint8_t*>(pixels_[next]);
    for (int y = 0; y < b.H(); ++y) std::memset(px + std::size_t(y) * kTexW * 4, 0, std::size_t(b.W()) * 4);
    shvi_ps5_surface s{px, static_cast<std::uint32_t>(b.W()), static_cast<std::uint32_t>(b.H()), kTexW,
                       SHVI_PS5_FMT_R8G8B8A8_STRAIGHT, SHVI_PS5_TILE_LINEAR};
    RasterizeRegion(frame, s, b.x0, b.y0, sw, sh);
    if (opaque_) {  // split screen: every drawn pixel fully opaque
        for (int y = 0; y < b.H(); ++y) {
            std::uint8_t* row = px + std::size_t(y) * kTexW * 4;
            for (int x = 0; x < b.W(); ++x)
                if (row[x * 4 + 3]) row[x * 4 + 3] = 0xFF;
        }
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);  // the pixels land before the item that shows them
    x1_ = float(b.x0) / float(sw), y1_ = float(b.y0) / float(sh);
    x2_ = float(b.x1) / float(sw), y2_ = float(b.y1) / float(sh);
    u2_ = float(b.W()) / float(kTexW), v2_ = float(b.H()) / float(texH_);
    cur_ = next;
    ++rasters_;
    return kRasterDone;
}

bool Overlay::Push() {
    void* lock = reinterpret_cast<void*>(env_.lock);
    env_.acquire(lock);
    bool ok = false;
    const std::int32_t idx = *reinterpret_cast<volatile const std::int32_t*>(env_.listIndex);
    if (idx == 0 || idx == 1) {
        auto* buf = reinterpret_cast<std::uint8_t*>(env_.list + std::uintptr_t(idx) * kBufferStride);
        auto* count = reinterpret_cast<volatile std::uint32_t*>(buf + kCountOffset);
        std::uint32_t n = *count;
        // One menu item per list buffer: when the game runs more than one script update per rendered frame,
        // the tick pushes into the same buffer twice; a second (translucent) quad over the first shows the old
        // and the new menu at once. Overwrite our earlier item instead of appending another.
        std::uint32_t slot = n;
        for (std::uint32_t i = 0; i < n && i < kMaxItems; ++i) {
            std::uint64_t t = 0;
            std::memcpy(&t, buf + std::size_t(i) * kItemBytes, 8);
            if (t && (t == obj_[0] || t == obj_[1] || t == tmpl_ || t == mirror_)) { slot = i; break; }
        }
        if (slot < kMaxItems) {
            std::uint64_t tex = obj_[cur_];
            std::uint32_t rgba = 0xFFFFFFFFu;
            float u2 = u2_, v2 = v2_;
            if (mode == kSolid) tex = 0, rgba = 0xFF00FF80u;
            else if (mode == kGameTex) tex = tmpl_, u2 = v2 = 1.0f;
            else if (mode == kMirror) tex = mirror_, u2 = v2 = 1.0f;
            WriteItem(buf + std::size_t(slot) * kItemBytes, tex, x1_, y1_, x2_, y2_, rgba, 0.0f, 0.0f, u2, v2);
            if (slot == n) *count = n + 1;
            else ++replaced_;
            pushedAt_[cur_] = ticks_;
            ok = true;
        }
    }
    env_.release(lock);
    ok ? ++pushes_ : ++drops_;
    return ok;
}

bool Overlay::Tick(const draw::Frame& frame) {
    ++ticks_;
    if (!ready_ || mode == kOff) return false;
    if (frame.empty()) {
        hash_ = 0;
        return false;
    }
    const std::uint64_t h = FrameHash(frame);
    if (cur_ < 0 || h != hash_) {
        const int r = Raster(frame);
        if (r == kRasterEmpty) return false;
        if (r == kRasterDone) hash_ = h;
        // kRasterDeferred: keep showing the current texture this tick; the raster is retried next tick.
        if (cur_ < 0) return false;
    }
    return Push();
}

NRect SplitHalf(int mode, int view) {
    const bool second = view != 0;
    if (mode == kSplitHorizontal) return second ? NRect{0.0f, 0.5f, 1.0f, 1.0f} : NRect{0.0f, 0.0f, 1.0f, 0.5f};
    return second ? NRect{0.5f, 0.0f, 1.0f, 1.0f} : NRect{0.0f, 0.0f, 0.5f, 1.0f};
}

std::uint32_t MarkerRgba(int mode, int mask) {
    // Red and blue encode the valid halves; green distinguishes the two layouts.
    return ((mask & 1) ? 0x30000000u : 0u) | ((mask & 2) ? 0x00003000u : 0u) |
           (mode == kSplitHorizontal ? 0x00600000u : 0x00300000u) | 0xFFu;
}

int ReadMarker(const volatile std::uint8_t* px, int mode) {
    int got = -1;
    for (int i = 0; i < 3; ++i) {
        const int r = px[i * 4], g = px[i * 4 + 1], b = px[i * 4 + 2];
        const int green = mode == kSplitHorizontal ? 96 : 48;
        if (g < green - 10 || g > green + 10) return -1;
        if ((r >= 10 && (r < 38 || r > 58)) || (b >= 10 && (b < 38 || b > 58))) return -1;
        const int mask = (r >= 38 ? 1 : 0) | (b >= 38 ? 2 : 0);
        if (got >= 0 && got != mask) return -1;
        got = mask;
    }
    return got;
}

std::uint32_t Overlay::Reserve(OwnedRun& r, std::uint8_t* buf, volatile std::uint32_t* count, std::uint32_t need) {
    const std::uint32_t n = *count;
    bool ours = r.slot >= 0 && std::uint32_t(r.slot) + r.n <= n;
    if (ours) {  // our first item is still there, byte for byte (a plain loop: no new libc import)
        const std::uint8_t* it = buf + std::size_t(r.slot) * kItemBytes;
        for (std::size_t i = 0; i < kItemBytes && ours; ++i) ours = it[i] == r.first[i];
    }
    if (ours && r.n == need) return std::uint32_t(r.slot);  // same buffer, same frame: overwrite in place
    if (ours)                                                // the size changed: blank the old run
        for (std::uint32_t i = 0; i < r.n; ++i)
            WriteItem(buf + std::size_t(r.slot + i) * kItemBytes, 0, 0, 0, 0, 0, 0x00000000u, 0, 0, 1, 1);
    if (n + need > kMaxItems) { r.slot = -1; return ~0u; }
    r.slot = static_cast<std::int32_t>(n);
    r.n = need;
    *count = n + need;
    return n;
}

bool Overlay::Quads(const Quad* q, std::uint32_t n) {
    if (!ready_) return false;
    if (n) quadsUsed_ = true;
    if (!quadsUsed_) return true;  // nothing ever drawn: no slots reserved
    if (n > kMaxQuads) n = kMaxQuads;
    void* lock = reinterpret_cast<void*>(env_.lock);
    env_.acquire(lock);
    bool ok = false;
    const std::int32_t idx = *reinterpret_cast<volatile const std::int32_t*>(env_.listIndex);
    if (idx == 0 || idx == 1) {
        auto* buf = reinterpret_cast<std::uint8_t*>(env_.list + std::uintptr_t(idx) * kBufferStride);
        auto* count = reinterpret_cast<volatile std::uint32_t*>(buf + kCountOffset);
        // Always the full kMaxQuads slots, unused ones blank: a constant run never moves past the menu.
        OwnedRun& r = quadRun_[idx];
        const std::uint32_t slot = Reserve(r, buf, count, kMaxQuads);
        if (slot != ~0u) {
            for (std::uint32_t i = 0; i < kMaxQuads; ++i) {
                std::uint8_t* it = buf + std::size_t(slot + i) * kItemBytes;
                if (i < n) WriteItem(it, 0, q[i].x, q[i].y, q[i].x + q[i].w, q[i].y + q[i].h, q[i].rgba, 0, 0, 1, 1);
                else WriteItem(it, 0, 0, 0, 0, 0, 0x00000000u, 0, 0, 1, 1);
            }
            std::memcpy(r.first, buf + std::size_t(slot) * kItemBytes, kItemBytes);
            ok = true;
        }
    }
    env_.release(lock);
    return ok;
}

int Overlay::Split(const SplitFrame& f) {
    if (f.mode != kSplitVertical && f.mode != kSplitHorizontal) {
        splitMisses_ = 0;
        splitSrc_ = -1;
        splitMode_ = kSplitNone;
        return kSplitOff;
    }
    if (!ready_) return kSplitNoGpu;
    if (f.format != 28u) return kSplitHdr;
    if (f.count < 1 || f.count > 8 || f.current >= f.count || f.width < 64 || f.height < 64 || f.width > 7680 ||
        f.height > 4320)
        return kSplitNoFlip;

    if (splitMode_ != f.mode || f.width != scanW_ || f.height != scanH_) {
        splitMode_ = f.mode;
        splitWarmup_ = f.count;
        splitMisses_ = 0;
    }
    // Texture objects over the scan-out buffers (rebuilt only when a buffer or the size changes).
    if (f.width != scanW_ || f.height != scanH_) {
        for (auto& v : scanVa_) v = 0;
        scanW_ = f.width, scanH_ = f.height;
    }
    for (std::uint32_t i = 0; i < f.count; ++i) {
        const std::uint64_t va = f.buffers[i];
        if (!va) { scanVa_[i] = 0; continue; }
        if (va == scanVa_[i]) continue;
        const std::uintptr_t ts = env_.gpuMem + 0x1000 + 0x20 * static_cast<std::uintptr_t>(i);
        scanObj_[i] = env_.gpuMem + 0x2000 + 0x80 * static_cast<std::uintptr_t>(i);
        std::uint32_t t[8];
        BuildTSharpEx(tmplTs_, va, f.width, f.height, kSw64KbRX, t);
        // Scan-out alpha is not a sprite opacity channel. Force sampled alpha to ONE
        // (DST_SEL_W = 1) to avoid blending the retained view over the live camera.
        t[3] = (t[3] & ~(7u << 9)) | (1u << 9);
        std::memcpy(reinterpret_cast<void*>(ts), t, sizeof t);
        auto* o = reinterpret_cast<std::uint8_t*>(scanObj_[i]);
        std::memcpy(o, reinterpret_cast<const void*>(tmpl_), 0x80);
        PatchTexture(o, scanObj_[i], va, ts, f.width, f.height);
        scanVa_[i] = va;
        Log(Line().S("split: scan-out buffer texture ").X(scanObj_[i]).S(" -> ").X(va).C());
    }

    // Only reuse the currently presented buffer. Older ring entries can be in flight or
    // already overwritten. The marker certifies which halves of that composite can be reused.
    splitSrc_ = -1;
    int retained = 0;
    if (splitWarmup_) --splitWarmup_;
    else if (f.count > 1 && f.buffers[f.current] && f.buffers[f.current] == scanVa_[f.current]) {
        const int mask = ReadMarker(reinterpret_cast<const volatile std::uint8_t*>(
            static_cast<std::uintptr_t>(f.buffers[f.current])), f.mode);
        if (mask > 0) { retained = mask; splitSrc_ = static_cast<int>(f.current); }
    }
    const int fresh = f.settled ? (1 << (f.view & 1)) : 0;
    const int valid = fresh | retained;
    const float mw = 16.0f / static_cast<float>(f.width), mh = 16.0f / static_cast<float>(f.height);
    void* lock = reinterpret_cast<void*>(env_.lock);
    env_.acquire(lock);
    const std::int32_t idx = *reinterpret_cast<volatile const std::int32_t*>(env_.listIndex);
    bool pushed = false;
    if (idx == 0 || idx == 1) {
        auto* buf = reinterpret_cast<std::uint8_t*>(env_.list + std::uintptr_t(idx) * kBufferStride);
        auto* count = reinterpret_cast<volatile std::uint32_t*>(buf + kCountOffset);
        // A fixed run of 4: two halves (a fresh half's slot is left blank), the marker and the divider,
        // overwritten in place if this buffer already has it (see OwnedRun).
        OwnedRun& run = splitRun_[idx];
        const std::uint32_t slot = Reserve(run, buf, count, 4);
        if (slot != ~0u) {
            std::uint32_t n = slot;
            for (int v = 0; v < 2; ++v) {
                if (fresh & (1 << v)) {
                    WriteItem(buf + std::size_t(n++) * kItemBytes, 0, 0, 0, 0, 0, 0x00000000u, 0, 0, 1, 1);
                    continue;
                }
                const NRect h = SplitHalf(f.mode, v);
                const bool have = (retained & (1 << v)) != 0;
                // A missing half is black, not a misleading duplicate of the other player.
                WriteItem(buf + std::size_t(n++) * kItemBytes, have ? scanObj_[splitSrc_] : 0,
                          h.x1, h.y1, h.x2, h.y2, have ? 0xFFFFFFFFu : 0x000000FFu,
                          h.x1, h.y1, h.x2, h.y2);
            }
            WriteItem(buf + std::size_t(n++) * kItemBytes, 0, 0.0f, 0.0f, mw, mh, MarkerRgba(f.mode, valid), 0, 0, 1, 1);
            // the divider
            const float dx = 3.0f / static_cast<float>(f.width), dy = 3.0f / static_cast<float>(f.height);
            if (f.mode == kSplitVertical)
                WriteItem(buf + std::size_t(n++) * kItemBytes, 0, 0.5f - dx, 0.0f, 0.5f + dx, 1.0f, 0x000000FFu, 0, 0, 1, 1);
            else
                WriteItem(buf + std::size_t(n++) * kItemBytes, 0, 0.0f, 0.5f - dy, 1.0f, 0.5f + dy, 0x000000FFu, 0, 0, 1, 1);
            std::memcpy(run.first, buf + std::size_t(slot) * kItemBytes, kItemBytes);
            pushed = true;
        }
    }
    env_.release(lock);
    if (!pushed) ++drops_;
    if (pushed && valid == 3) {
        splitMisses_ = 0;
        return kSplitRunning;
    }
    return ++splitMisses_ > 90 ? kSplitNoSource : kSplitWaiting;
}

}  // namespace shvi::ps5::gpu
