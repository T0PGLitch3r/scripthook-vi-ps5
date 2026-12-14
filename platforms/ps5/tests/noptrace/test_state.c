/* Host test for payload/state.c: the "already running" check must say yes only for the very game process
 * that still runs the hooks, and no after a game restart (new pid) or a reboot (same pid, slot unhooked). */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "state.h"

static uint64_t g_base = 0x400000;
static uint64_t g_slot_value; /* what the fake game's pad GOT slot holds */
static uint64_t g_ctrl_magic = SHVI_PS5_CTRL_MAGIC; /* what the fake game has at the control page */

uint64_t shvi_game_base(pid_t pid) { (void)pid; return g_base; }
int shvi_target_read(pid_t pid, uint64_t addr, void *buf, size_t len) {
    (void)pid;
    if (addr == 0x200ae0000) {
        if (!g_ctrl_magic) return -1; /* unmapped */
        memcpy(buf, &g_ctrl_magic, len < 8 ? len : 8);
        return 0;
    }
    if (addr != 0xa7ea780) return -1;
    memcpy(buf, &g_slot_value, len < 8 ? len : 8);
    return 0;
}

int main(void) {
    const char *path = "/tmp/shvi_state_test.bin";
    remove(path);
    shvi_hooks_state hk;
    memset(&hk, 0, sizeof hk);
    hk.game_base = 0x400000;
    hk.pad_slot = 0xa7ea780;
    hk.pad_thunk = 0x2001ccb00;
    hk.ctrl_addr = 0x200ae0000;
    shvi_mapped_image m;
    memset(&m, 0, sizeof m);
    m.base = 0x200160000;
    m.span = 0x170000;
    shvi_install_record r;

    /* no record yet */
    assert(!shvi_install_record_live(114, path, &r));
    assert(shvi_install_record_write(114, path, &hk, &m, "/data/shvi/mods/coop2p.elf") == 0);

    /* same game, still hooked -> already running */
    g_slot_value = 0x2001ccb00;
    assert(shvi_install_record_live(114, path, &r) == 1);
    assert(!strcmp(r.mod, "coop2p.elf") && r.ctrl_addr == 0x200ae0000);
    printf("same game, hooked: live (mod %s)\n", r.mod);

    /* game restarted: new pid -> not running */
    assert(!shvi_install_record_live(127, path, &r));
    printf("restarted game (pid 127): not live\n");

    /* PoorDS4 sent afterwards took the slot: same game, hook replaced -> 2 */
    g_slot_value = 0x2004a0010;
    assert(shvi_install_record_live(114, path, &r) == 2);
    printf("same game, slot taken by another payload: live, hook replaced\n");

    /* reboot: pid 114 again, no control page there any more -> not running */
    g_slot_value = 0x8009fb080;
    g_ctrl_magic = 0;
    assert(!shvi_install_record_live(114, path, &r));
    g_ctrl_magic = 0x1234; /* something else mapped there */
    assert(!shvi_install_record_live(114, path, &r));
    g_ctrl_magic = SHVI_PS5_CTRL_MAGIC;
    printf("rebooted (pid 114 reused, no control page): not live\n");

    /* same pid and slot but a different module base -> not running */
    g_slot_value = 0x2001ccb00;
    g_base = 0x800000;
    assert(!shvi_install_record_live(114, path, &r));
    g_base = 0x400000;

    /* a truncated / foreign file -> not running */
    FILE *f = fopen(path, "wb");
    fputs("junk", f);
    fclose(f);
    assert(!shvi_install_record_live(114, path, &r));
    remove(path);
    printf("ALL STATE TESTS PASSED\n");
    return 0;
}
