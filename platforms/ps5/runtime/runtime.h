/* ScriptHook VI PS5 runtime: the portable engine (src/engine) plus PS5 glue. The build links it with
 * ONE mod into a self-contained ELF (<mod>.elf). See platforms/ps5/README.md.
 *
 * Lifecycle. The in-game entry calls these once the loader has mapped the image. In standalone
 * "dry run" mode, runtime_main.cpp calls them:
 *   shvi_ps5_runtime_start()          create the host, call the mod's shvi_plugin_load
 *   shvi_ps5_runtime_frame()          once per game frame on the script thread (tick hook)
 *   shvi_ps5_runtime_frame_at(id)     the same, for a hook that fires several times per frame: runs
 *                                     only when `id` (the game's frame counter) changed
 *   shvi_ps5_runtime_pad(buttons)     the pad state each frame (mapped to SHVI key codes); returns the
 *                                     buttons the game should still see (the menu claims its own)
 *   shvi_ps5_runtime_draw(surface)    on the flip thread: draws the mod's menu onto the frame
 *   shvi_ps5_runtime_block(why)       online guard: stop the mod for the session
 *   shvi_ps5_runtime_stop()
 */
#ifndef SHVI_PS5_RUNTIME_H
#define SHVI_PS5_RUNTIME_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct shvi_ps5_runtime_config {
    const char* log_path;   /* default /data/shvi/shvi.log; NULL keeps the default */
    const char* game_name;  /* default "GTA VI (PS5)" */
    uint32_t game_build;    /* 0 until a PS5 profile reads it */
    int to_stdout;          /* also print log lines (host tests, dry run) */
} shvi_ps5_runtime_config;

/* Pixel layouts of a 32-bit linear surface. */
enum {
    SHVI_PS5_FMT_B8G8R8A8 = 0,    /* bytes B,G,R,A: video out A8R8G8B8 */
    SHVI_PS5_FMT_R8G8B8A8 = 1,    /* bytes R,G,B,A: video out A8B8G8R8 */
    SHVI_PS5_FMT_A2R10G10B10 = 2, /* A 31..30, R 29..20, G 19..10, B 9..0 */
    SHVI_PS5_FMT_R8G8B8A8_STRAIGHT = 3, /* bytes R,G,B,A with straight alpha: an offscreen texture that the
                                         * GPU alpha-blends later (the GPU overlay); starts transparent */
    SHVI_PS5_FMT_R10G10B10A2_HDR10 = 4  /* R 9..0, G 19..10, B 29..20, A 31..30, HDR10 signal: BT.2020
                                         * primaries, PQ (SMPTE ST 2084). GTA VI's scan-out on HDR output */
};

/* Memory layouts of a surface. */
enum {
    SHVI_PS5_TILE_LINEAR = 0,
    /* AMD GFX10 SW_64K_R_X, 16 pipes, 4 bytes per pixel, pipe/bank xor 0: 128x128-pixel 64 KiB tiles in
     * row-major order. These match GTA VI's flip buffers (3840x2160, R8G8B8A8), read on hardware. */
    SHVI_PS5_TILE_GFX10_64K_R_X = 1
};

/* A CPU-writable frame to draw on. `pitch` in pixels: the row length (linear) or the width the tiles
 * cover (tiled; rounded up to 128). */
typedef struct shvi_ps5_surface {
    void* pixels;
    uint32_t width, height, pitch;
    uint32_t format; /* SHVI_PS5_FMT_* */
    uint32_t tiling; /* SHVI_PS5_TILE_*; 0 = linear */
} shvi_ps5_surface;

int      shvi_ps5_runtime_start(const shvi_ps5_runtime_config* cfg);
void     shvi_ps5_runtime_frame(void);
void     shvi_ps5_runtime_frame_at(uint64_t frame_id);
/* The tick hook's entry (default): runs the engine frame on the calling game script thread, once per
 * new frame_id, with the game's natives callable. Re-entrant and concurrent calls pass through. */
void     shvi_ps5_runtime_tick(uint64_t frame_id);
/* Frame decoupling (PS5, SHVI_PS5_TICK_DECOUPLED builds): the tick hook publishes the current frame id
 * with _signal. The loader-created runtime thread (_thread) picks the id up. It runs the engine frame off
 * that thread with _pump (one frame per new id); natives then return zeros. _pump is also the host-test
 * entry for the loop body. The runtime thread always composites the menu overlay. */
void     shvi_ps5_runtime_signal(uint64_t frame_id);
int      shvi_ps5_runtime_pump(void);
void*    shvi_ps5_runtime_thread(void* arg);
uint32_t shvi_ps5_runtime_pad(uint32_t buttons);
/* Draws the newest menu frame, on any thread. Returns the number of items drawn (0: nothing open). */
int      shvi_ps5_runtime_draw(const shvi_ps5_surface* surface);
void     shvi_ps5_runtime_block(const char* why);
void     shvi_ps5_runtime_stop(void);
/* Scripts still able to run, and scripts that crashed (for the dry run report). */
unsigned shvi_ps5_runtime_live(void);
unsigned shvi_ps5_runtime_crashed(void);

#ifdef __cplusplus
}
#endif
#endif /* SHVI_PS5_RUNTIME_H */
