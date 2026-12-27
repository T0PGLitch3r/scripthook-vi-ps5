/* What a mod asks of the loader (v15.7). A mod that wants any of it defines, with C linkage,
 *     shvi_ps5_mod_request_t shvi_ps5_mod_request = {SHVI_MOD_REQUEST_MAGIC, ...};
 * The loader finds it by name in the mapped image and fills in the second half before the first frame. An older
 * loader leaves it alone, so the mod sees zeros. */
#ifndef SHVI_PS5_MOD_REQUEST_H
#define SHVI_PS5_MOD_REQUEST_H
#include <stdint.h>
#define SHVI_MOD_REQUEST_MAGIC 0x315145525F444F4Dull /* "MOD_REQ1" */
typedef struct {
    uint64_t magic;
    uint64_t want[2];     /* bytes of memory for the CPU (read, write) and the GPU (read): the first size that can be had */
    uint64_t rva;         /* a piece of the game's read-only data to be made writable (0: none), inside one 16 KiB page */
    uint64_t len;         /* 1..32 */
    uint8_t expect[32];   /* only if this is what lies there */
    /* filled in by the loader */
    uint64_t mem, mem_size;
    uint64_t unlocked;    /* 1: rva can be written */
} shvi_ps5_mod_request_t;
#endif
