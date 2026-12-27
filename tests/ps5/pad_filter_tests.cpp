// The pad filter a mod may borrow (runtime/pad_filter.h).
#include <cstdio>
#include <cstring>

#include "pad_filter.h"

static int g_failed = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAILED %s:%d %s\n", __FILE__, __LINE__, #x); ++g_failed; } } while (0)

int main() {
    shvi_ps5_pad_filter_t f;
    const unsigned char full[8] = {0, 0xC4, 0, 0, 255, 0, 10, 20};
    unsigned char d[8];

    // Not lent: the pad stays as it is.
    std::memcpy(d, full, 8);
    shvi_ps5_filter_pad(f, d);
    CHECK(!std::memcmp(d, full, 8));

    // Lent for two reads: the left stick leans less, the same way; the button is hidden; the right stick is left alone.
    f.most = 60;
    f.hide = 0x4000;
    f.reads = 2;
    shvi_ps5_filter_pad(f, d);
    const int x = d[4] - 128, y = d[5] - 128;
    CHECK(d[1] == 0x84);
    CHECK(x > 38 && x < 45 && y < -38 && y > -45);
    CHECK(d[6] == 10 && d[7] == 20);

    // A stick at rest hides nothing.
    unsigned char rest[8] = {0, 0x40, 0, 0, 130, 126, 0, 0};
    shvi_ps5_filter_pad(f, rest);
    CHECK(rest[1] == 0x40 && rest[4] == 130 && rest[5] == 126);

    // Used up: as it was.
    std::memcpy(d, full, 8);
    shvi_ps5_filter_pad(f, d);
    CHECK(!std::memcmp(d, full, 8));

    std::puts(g_failed ? "pad_filter: FAILED" : "pad_filter: ok");
    return g_failed ? 1 : 0;
}
