/* Host tests for shvi_ps5_flip_plan (platforms/ps5/runtime/flip.c): validating the game's video-out
 * globals and producing the surface(s) to composite the menu into. No console, no toolchain. */
#include "flip.h"

#include <stdio.h>

static int g_fail;
#define CHECK(c)                                                \
    do {                                                        \
        if (!(c)) {                                             \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            ++g_fail;                                           \
        }                                                       \
    } while (0)

/* Realistic 4K scan-out buffers: two, exactly one tiled 4K buffer (0x1FE0000) apart (the GTA VI layout). */
#define BUF0 0x10000000ull
#define BUF1 0x11FE0000ull /* BUF0 + 0x1FE0000 */

static void test_valid_both(void) {
    shvi_ps5_flip_raw raw = {.count = 2, .current = 1, .width = 3840, .height = 2160, .format = SHVI_PS5_GAME_FMT_R8G8B8A8,
                             .buffers = {BUF0, BUF1}};
    shvi_ps5_surface out[8];
    int n = shvi_ps5_flip_plan(&raw, 0, out, 8);
    CHECK(n == 2);
    CHECK(out[0].pixels == (void *)(uintptr_t)BUF0);
    CHECK(out[1].pixels == (void *)(uintptr_t)BUF1);
    CHECK(out[0].width == 3840 && out[0].height == 2160);
    CHECK(out[0].pitch == 3840);
    CHECK(out[0].format == SHVI_PS5_FMT_R8G8B8A8);
    CHECK(out[0].tiling == SHVI_PS5_TILE_GFX10_64K_R_X);
}

static void test_valid_front(void) {
    shvi_ps5_flip_raw raw = {.count = 2, .current = 1, .width = 3840, .height = 2160, .format = SHVI_PS5_GAME_FMT_R8G8B8A8,
                             .buffers = {BUF0, BUF1}};
    shvi_ps5_surface out[8];
    int n = shvi_ps5_flip_plan(&raw, 1, out, 8);
    CHECK(n == 1);
    CHECK(out[0].pixels == (void *)(uintptr_t)BUF1); /* the current (front) buffer */
}

/* Dims that imply a larger tiled buffer than the two VAs are actually spaced apart must be rejected: the
 * tiled rasterizer would compute offsets past the real buffer -> OOB write into game memory. (Guards
 * against a build/output change that shifts the dims global but not the buffer table.) */
static void test_reject_dims_over_span(void) {
    shvi_ps5_surface out[8];
    /* 7680x4320 -> tiled span 0x7F80000, but the buffers are only 0x1FE0000 apart. */
    shvi_ps5_flip_raw big = {.count = 2, .current = 0, .width = 7680, .height = 4320, .format = SHVI_PS5_GAME_FMT_R8G8B8A8,
                             .buffers = {BUF0, BUF1}};
    CHECK(shvi_ps5_flip_plan(&big, 0, out, 8) == 0);
    CHECK(shvi_ps5_flip_plan(&big, 1, out, 8) == 0);
    /* the real 4K dims against the real spacing stay accepted */
    shvi_ps5_flip_raw ok = {.count = 2, .current = 0, .width = 3840, .height = 2160, .format = SHVI_PS5_GAME_FMT_R8G8B8A8,
                            .buffers = {BUF0, BUF1}};
    CHECK(shvi_ps5_flip_plan(&ok, 0, out, 8) == 2);
}

static void test_reject(void) {
    shvi_ps5_surface out[8];
    shvi_ps5_flip_raw z = {.count = 0, .current = 0, .width = 3840, .height = 2160, .format = SHVI_PS5_GAME_FMT_R8G8B8A8, .buffers = {0xA000, 0xB000}};
    CHECK(shvi_ps5_flip_plan(&z, 0, out, 8) == 0); /* count 0 */
    shvi_ps5_flip_raw huge = {.count = 99, .current = 0, .width = 3840, .height = 2160, .format = SHVI_PS5_GAME_FMT_R8G8B8A8, .buffers = {0xA000}};
    CHECK(shvi_ps5_flip_plan(&huge, 0, out, 8) == 0); /* count beyond the array */
    shvi_ps5_flip_raw w0 = {.count = 2, .current = 0, .width = 0, .height = 2160, .format = SHVI_PS5_GAME_FMT_R8G8B8A8, .buffers = {0xA000, 0xB000}};
    CHECK(shvi_ps5_flip_plan(&w0, 0, out, 8) == 0); /* width 0 */
    shvi_ps5_flip_raw hbig = {.count = 2, .current = 0, .width = 3840, .height = 5000, .format = SHVI_PS5_GAME_FMT_R8G8B8A8, .buffers = {0xA000, 0xB000}};
    CHECK(shvi_ps5_flip_plan(&hbig, 0, out, 8) == 0); /* height out of range */
    shvi_ps5_flip_raw oob = {.count = 2, .current = 5, .width = 3840, .height = 2160, .format = SHVI_PS5_GAME_FMT_R8G8B8A8, .buffers = {0xA000, 0xB000}};
    CHECK(shvi_ps5_flip_plan(&oob, 1, out, 8) == 0); /* front-only, current index out of range */
}

static void test_pitch_round(void) {
    shvi_ps5_flip_raw raw = {.count = 1, .current = 0, .width = 1000, .height = 1000, .format = SHVI_PS5_GAME_FMT_R8G8B8A8, .buffers = {0xC000}};
    shvi_ps5_surface out[8];
    int n = shvi_ps5_flip_plan(&raw, 0, out, 8);
    CHECK(n == 1);
    CHECK(out[0].pitch == 1024); /* 1000 rounded up to a 128 multiple */
}

/* The surface format follows the game's scan-out format: 8-bit on SDR output, HDR10 on HDR output, and
 * nothing at all for a code we do not know (a guessed layout corrupts the picture). */
static void test_format(void) {
    shvi_ps5_surface out[8];
    shvi_ps5_flip_raw raw = {.count = 2, .current = 0, .width = 3840, .height = 2160,
                             .format = SHVI_PS5_GAME_FMT_R10G10B10A2, .buffers = {BUF0, BUF1}};
    CHECK(shvi_ps5_flip_plan(&raw, 1, out, 8) == 1);
    CHECK(out[0].format == SHVI_PS5_FMT_R10G10B10A2_HDR10);
    CHECK(out[0].tiling == SHVI_PS5_TILE_GFX10_64K_R_X);
    raw.format = SHVI_PS5_GAME_FMT_R8G8B8A8;
    CHECK(shvi_ps5_flip_plan(&raw, 1, out, 8) == 1);
    CHECK(out[0].format == SHVI_PS5_FMT_R8G8B8A8);
    raw.format = 0;
    CHECK(shvi_ps5_flip_plan(&raw, 1, out, 8) == 0);
    raw.format = 87; /* B8G8R8A8: a real format, but not one the game was seen to use */
    CHECK(shvi_ps5_flip_plan(&raw, 0, out, 8) == 0);
    CHECK(shvi_ps5_flip_format(SHVI_PS5_GAME_FMT_R10G10B10A2) == SHVI_PS5_FMT_R10G10B10A2_HDR10);
    CHECK(shvi_ps5_flip_format(12345) == -1);
}

int main(void) {
    test_format();
    test_valid_both();
    test_valid_front();
    test_reject();
    test_reject_dims_over_span();
    test_pitch_round();
    if (g_fail) {
        printf("%d flip test(s) FAILED\n", g_fail);
        return 1;
    }
    printf("all flip tests passed\n");
    return 0;
}
