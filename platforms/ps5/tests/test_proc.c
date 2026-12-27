/* Host-side unit tests for the injector's process-selection policy.
 * The host cc compiles and runs them, not prospero-clang. The policy is pure
 * and has no PS5 dependencies. See payload/proc_select.c.
 *
 * Review Focus #3: among several game-like processes, pick GTA VI. Here, that is
 * the one whose comm/tdname matches. Refuse rather than guess when the match is
 * ambiguous.
 */
#include "../payload/proc.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            printf("FAIL %s:%d: %s\n", __func__, __LINE__, #cond);          \
            g_failures++;                                                   \
        }                                                                   \
    } while (0)

static shvi_proc_ent ent_full(pid_t pid, const char *comm, const char *tdname,
                              const char *title) {
    shvi_proc_ent e;
    memset(&e, 0, sizeof(e));
    e.pid = pid;
    snprintf(e.comm, sizeof(e.comm), "%s", comm);
    snprintf(e.tdname, sizeof(e.tdname), "%s", tdname);
    snprintf(e.title, sizeof(e.title), "%s", title);
    return e;
}

static shvi_proc_ent ent(pid_t pid, const char *comm, const char *tdname) {
    return ent_full(pid, comm, tdname, "");
}

static void test_single_match_by_comm(void) {
    shvi_proc_ent list[] = {
        ent(100, "SceShellCore", "SceShellCore"),
        ent(101, "eboot.bin", "MainThread"),
        ent(102, "SceRedisServer", "SceRedisServer"),
    };
    int amb = 123;
    pid_t pid = shvi_select_game_pid(list, 3, "eboot.bin", 1, &amb);
    CHECK(pid == 101);
    CHECK(amb == 0);
}

static void test_match_by_tdname(void) {
    /* Some titles present their real name only on the main thread. */
    shvi_proc_ent list[] = {
        ent(200, "eboot.bin", "GTA6"),
        ent(201, "SceSysCore", "SceSysCore"),
    };
    int amb = 123;
    pid_t pid = shvi_select_game_pid(list, 2, "GTA6", 1, &amb);
    CHECK(pid == 200);
    CHECK(amb == 0);
}

static void test_skips_self(void) {
    /* The injector itself runs as eboot.bin-style homebrew. Never pick self. */
    shvi_proc_ent list[] = {
        ent(50, "eboot.bin", "payload"),  /* this is us (self_pid 50) */
        ent(101, "eboot.bin", "MainThread"),
    };
    int amb = 123;
    pid_t pid = shvi_select_game_pid(list, 2, "eboot.bin", 50, &amb);
    CHECK(pid == 101);
    CHECK(amb == 0);
}

static void test_no_match_returns_minus1(void) {
    shvi_proc_ent list[] = {
        ent(100, "SceShellCore", "SceShellCore"),
        ent(102, "SceRedisServer", "SceRedisServer"),
    };
    int amb = 123;
    pid_t pid = shvi_select_game_pid(list, 2, "eboot.bin", 1, &amb);
    CHECK(pid == -1);
    CHECK(amb == 0);
}

static void test_ambiguous_refuses(void) {
    /* Two distinct processes match -> unsafe to guess -> refuse. */
    shvi_proc_ent list[] = {
        ent(101, "eboot.bin", "AppA"),
        ent(202, "eboot.bin", "AppB"),
    };
    int amb = 0;
    pid_t pid = shvi_select_game_pid(list, 3 - 1, "eboot.bin", 1, &amb);
    CHECK(pid == -1);
    CHECK(amb == 1);
}

static void test_self_excluded_leaves_single_match(void) {
    /* Self also "matches" the name but is excluded, so the remaining single
     * match is NOT ambiguous. */
    shvi_proc_ent list[] = {
        ent(50, "eboot.bin", "payload"),
        ent(101, "eboot.bin", "MainThread"),
    };
    int amb = 123;
    pid_t pid = shvi_select_game_pid(list, 2, "eboot.bin", 50, &amb);
    CHECK(pid == 101);
    CHECK(amb == 0);
}

static void test_hardware_media_core_shares_tdname(void) {
    /* The real GTA VI lineup (from the on-console probe). The game is pid 149
     * (comm AND tdname "eboot.bin"). But SceMediaCoreServer (pid 64) borrows
     * "eboot.bin" as its main-thread name. Equal weighting of comm and tdname
     * made this ambiguous, and the loader reported "game process not found".
     * The game must win, because comm is the stronger signal. */
    shvi_proc_ent list[] = {
        ent_full(64, "SceMediaCoreServer", "eboot.bin", "NPXS40039"),
        ent_full(149, "eboot.bin", "eboot.bin", "PPSA38500"),
    };
    int amb = 123;
    pid_t pid = shvi_select_game_pid(list, 2, "eboot.bin", 1, &amb);
    CHECK(pid == 149);
    CHECK(amb == 0);
}

static void test_title_id_selects_game(void) {
    /* Targeting by the app title id is unambiguous even when several processes
     * share a comm/tdname. It is the strongest signal, so it is tried first. */
    shvi_proc_ent list[] = {
        ent_full(64, "SceMediaCoreServer", "eboot.bin", "NPXS40039"),
        ent_full(149, "eboot.bin", "eboot.bin", "PPSA38500"),
    };
    int amb = 123;
    pid_t pid = shvi_select_game_pid(list, 2, "PPSA38500", 1, &amb);
    CHECK(pid == 149);
    CHECK(amb == 0);
}

static void test_tdname_still_matches_when_no_comm_match(void) {
    /* The fallback must survive: if nothing matches by title or comm, a unique
     * tdname match is still accepted. */
    shvi_proc_ent list[] = {
        ent_full(200, "eboot.bin", "GTA6", "PPSA38500"),
        ent_full(201, "SceSysCore", "SceSysCore", "NPXS40001"),
    };
    int amb = 123;
    pid_t pid = shvi_select_game_pid(list, 2, "GTA6", 1, &amb);
    CHECK(pid == 200);
    CHECK(amb == 0);
}

/* v15.6: only the game itself. The first line-up is the console's of 2026-12-26: a system app was taken. */
static void test_vi_only(void) {
    int amb = 0;
    shvi_proc_ent sys[] = {{65, "SceSpZeroConf", "eboot.bin", "NPXS40039"}, {70, "SceMediaCoreServer", "eboot.bin", ""}, {80, "eboot.bin", "eboot.bin", "NPXS40140"}};
    assert(shvi_select_game_pid(sys, 1, "eboot.bin", 999, &amb) == 65); /* what v15.5 did */
    assert(shvi_select_vi_pid(sys, 3, "eboot.bin", 999, &amb) == -1 && !amb);
    shvi_proc_ent all[] = {sys[0], sys[1], sys[2], {112, "eboot.bin", "eboot.bin", "PPSA38500"}, {120, "eboot.bin", "x", "PPSA01234"}};
    assert(shvi_select_vi_pid(all, 5, "eboot.bin", 999, &amb) == 112 && !amb);
    shvi_proc_ent odd[] = {sys[0], {112, "gta6", "main", "PPSA38500"}};
    assert(shvi_select_vi_pid(odd, 2, "eboot.bin", 999, &amb) == 112 && !amb);
    shvi_proc_ent region[] = {sys[0], {113, "eboot.bin", "eboot.bin", "PPSA38501"}};
    assert(shvi_select_vi_pid(region, 2, "eboot.bin", 999, &amb) == 113 && !amb);
    shvi_proc_ent two[] = {{1, "eboot.bin", "", "PPSA00001"}, {2, "eboot.bin", "", "PPSA00002"}};
    assert(shvi_select_vi_pid(two, 2, "eboot.bin", 999, &amb) == -1 && amb);
}

int main(void) {
    test_vi_only();
    test_single_match_by_comm();
    test_match_by_tdname();
    test_skips_self();
    test_no_match_returns_minus1();
    test_ambiguous_refuses();
    test_self_excluded_leaves_single_match();
    test_hardware_media_core_shares_tdname();
    test_title_id_selects_game();
    test_tdname_still_matches_when_no_comm_match();

    if (g_failures) {
        printf("%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("all proc-selection tests passed\n");
    return 0;
}
