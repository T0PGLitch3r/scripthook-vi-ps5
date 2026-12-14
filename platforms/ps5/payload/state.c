#include "state.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "target.h"

int
shvi_install_record_write(pid_t pid, const char *path, const shvi_hooks_state *hk, const shvi_mapped_image *m,
                          const char *modpath) {
    shvi_install_record r;
    memset(&r, 0, sizeof r);
    r.magic = SHVI_STATE_MAGIC;
    r.size = sizeof r;
    r.pid = pid;
    r.game_base = hk->game_base ? hk->game_base : shvi_game_base(pid);
    r.pad_slot = hk->pad_slot;
    r.pad_thunk = hk->pad_thunk;
    r.ctrl_addr = hk->ctrl_addr;
    r.image_base = (uint64_t)m->base;
    r.image_span = (uint64_t)m->span;
    r.time = (int64_t)time(NULL);
    const char *name = modpath;
    for (const char *p = modpath; *p; ++p) {
        if (*p == '/') name = p + 1;
    }
    snprintf(r.mod, sizeof r.mod, "%s", name);
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    const unsigned char *b = (const unsigned char *)&r;
    int err = 0;
    for (size_t i = 0; i < sizeof r && !err; ++i) err = fputc(b[i], f) == EOF;
    fclose(f);
    return err ? -1 : 0;
}

int
shvi_install_record_live(pid_t pid, const char *path, shvi_install_record *out) {
    shvi_install_record r;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    size_t n = fread(&r, 1, sizeof r, f);
    fclose(f);
    if (n != sizeof r || r.magic != SHVI_STATE_MAGIC || r.size != sizeof r || r.pid != pid || !r.pad_slot ||
        !r.pad_thunk || !r.ctrl_addr) {
        return 0;
    }
    if (r.game_base != shvi_game_base(pid)) return 0;
    /* The same game process still has this install's control page: a restarted game has a new pid, and a
     * rebooted console that reuses the pid has no such page at that address. */
    uint64_t magic = 0;
    if (shvi_target_read(pid, r.ctrl_addr, &magic, 8) || magic != SHVI_PS5_CTRL_MAGIC) return 0;
    if (out) *out = r;
    uint64_t slot = 0;
    if (shvi_target_read(pid, r.pad_slot, &slot, 8) || slot != r.pad_thunk) return 2; /* hook replaced since */
    return 1;
}
