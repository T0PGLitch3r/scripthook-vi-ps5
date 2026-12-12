/* See flip.h. It is pure buffer selection and surface-descriptor build. It does no I/O and no game calls. */
#include "flip.h"

static uint32_t round_up_128(uint32_t x) {
    return (x + 127u) & ~127u;
}

/* The bytes a GFX10 SW_64K_R_X surface of these dims occupies. The tiles are 128x128-pixel, 64 KiB each.
 * Round the width and height up to whole tiles. (3840x2160 -> 30*17*0x10000 = 0x1FE0000, GTA VI's 4K
 * buffer.) */
static uint64_t tiled_bytes(uint32_t w, uint32_t h) {
    uint64_t tw = round_up_128(w) / 128u;
    uint64_t th = round_up_128(h) / 128u;
    return tw * th * 0x10000ull;
}

int shvi_ps5_flip_format(uint32_t game_format) {
    switch (game_format) {
    case SHVI_PS5_GAME_FMT_R8G8B8A8: return SHVI_PS5_FMT_R8G8B8A8;
    case SHVI_PS5_GAME_FMT_R10G10B10A2: return SHVI_PS5_FMT_R10G10B10A2_HDR10;
    default: return -1;
    }
}

static void fill_surface(shvi_ps5_surface* s, uint64_t va, uint32_t w, uint32_t h, uint32_t pitch, uint32_t fmt) {
    s->pixels = (void*)(uintptr_t)va;
    s->width = w;
    s->height = h;
    s->pitch = pitch;
    s->format = fmt;
    s->tiling = SHVI_PS5_TILE_GFX10_64K_R_X;
}

int shvi_ps5_flip_plan(const shvi_ps5_flip_raw* raw, int front_only,
                       shvi_ps5_surface* out, int maxOut) {
    if (!raw || !out || maxOut <= 0) return 0;
    /* Reject obviously-wrong video-out state rather than write a mis-strided buffer. The raw buffers[]
     * array bounds count. An 8K frame bounds the dims. */
    if (raw->count < 1 || raw->count > 8) return 0;
    if (raw->width < 1 || raw->width > 7680) return 0;
    if (raw->height < 1 || raw->height > 4320) return 0;
    const int fmt = shvi_ps5_flip_format(raw->format);
    if (fmt < 0) return 0;

    /* Tie the dims to the real allocation. A tiled surface of these dims must fit inside the gap between
     * two scan-out buffers. The game allocates them one buffer-size apart. This rejects a stale or
     * mismatched dims global, such as an output-mode change not reflected in the buffer table. Without the
     * check, the tiled rasterizer could compute an offset past the real buffer and write out of bounds
     * into game memory. This is checkable only with >= 2 buffers. With one buffer, the dimension ceiling
     * above is the only bound. */
    if (raw->count >= 2 && raw->buffers[0] && raw->buffers[1]) {
        uint64_t a = raw->buffers[0], b = raw->buffers[1];
        uint64_t span = a > b ? a - b : b - a;
        if (span && tiled_bytes(raw->width, raw->height) > span) return 0;
    }

    const uint32_t pitch = round_up_128(raw->width);
    int n = 0;

    if (front_only) {
        if (raw->current >= raw->count) return 0;
        if (!raw->buffers[raw->current]) return 0;
        fill_surface(&out[n++], raw->buffers[raw->current], raw->width, raw->height, pitch, (uint32_t)fmt);
        return n;
    }

    for (uint32_t i = 0; i < raw->count && n < maxOut; ++i) {
        if (!raw->buffers[i]) continue;
        fill_surface(&out[n++], raw->buffers[i], raw->width, raw->height, pitch, (uint32_t)fmt);
    }
    return n;
}
