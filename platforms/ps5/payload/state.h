/* Install record: lets a second send recognise a game it already runs in.
 *
 * After a successful install the loader writes the record (STATE_PATH in main.c). On the next send it
 * compares the record with the live game: same pid, same main-module base, and the pad GOT slot still
 * holding the pad thunk the install put there. All three only hold while that very game process still runs
 * the hooks: a restarted game has a new pid, and after a reboot (which can reuse the pid) the slot holds
 * libScePad again. Reads only; nothing in the game is changed. */
#ifndef SHVI_PS5_STATE_H
#define SHVI_PS5_STATE_H

#include <stdint.h>
#include <sys/types.h>

#include "hooks.h"
#include "imgmap.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SHVI_STATE_MAGIC 0x35564853u /* "SHV5" */

typedef struct {
    uint32_t magic;
    uint32_t size;
    int32_t pid;
    uint32_t _pad;
    uint64_t game_base;
    uint64_t pad_slot;
    uint64_t pad_thunk;
    uint64_t ctrl_addr;
    uint64_t image_base;
    uint64_t image_span;
    int64_t time;
    char mod[96];
} shvi_install_record;

/* Write the record for a successful install (modpath: the mod image that was loaded). 0 or -1. */
int shvi_install_record_write(pid_t pid, const char *path, const shvi_hooks_state *hk, const shvi_mapped_image *m,
                              const char *modpath);

/* For the install the record describes: 1 = this very game process still runs it, with the pad hook in place;
 * 2 = it still runs, but something has since replaced its pad hook (another payload sent afterwards);
 * 0 = not this game process (restarted, rebooted, no record). Fills *out for 1 and 2. */
int shvi_install_record_live(pid_t pid, const char *path, shvi_install_record *out);

#ifdef __cplusplus
}
#endif
#endif /* SHVI_PS5_STATE_H */
