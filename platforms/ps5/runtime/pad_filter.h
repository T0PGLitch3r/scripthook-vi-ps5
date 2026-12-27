/* A mod may hold back the pad for a while (v15.7): what the game sees of the left stick and the buttons.
 * Lent, not given: each read of the pad uses up one of `reads`, so a mod that stops leaves the pad as it was. */
#ifndef SHVI_PS5_PAD_FILTER_H
#define SHVI_PS5_PAD_FILTER_H
#include <atomic>
#include <cstdint>
struct shvi_ps5_pad_filter_t {
    std::atomic<int> reads{0};
    std::atomic<int> most{127};              /* how far the left stick may lean, 0..127 */
    std::atomic<std::uint32_t> hide{0};      /* buttons hidden while the left stick leans */
};
extern shvi_ps5_pad_filter_t shvi_ps5_pad_filter;

/* data: ScePadData (u32 buttons, u8 left x, left y, right x, right y; 128 is the middle). */
inline void shvi_ps5_filter_pad(shvi_ps5_pad_filter_t& f, unsigned char* data) {
    const int left = f.reads.load(std::memory_order_acquire);
    if (left <= 0) return;
    f.reads.store(left - 1, std::memory_order_release);
    const int x = data[4] - 128, y = data[5] - 128, d2 = x * x + y * y, most = f.most.load(std::memory_order_relaxed);
    if (d2 < 24 * 24) return;
    std::uint32_t b = 0;
    for (int i = 0; i < 4; ++i) b |= std::uint32_t(data[i]) << (8 * i);
    b &= ~f.hide.load(std::memory_order_relaxed);
    for (int i = 0; i < 4; ++i) data[i] = static_cast<unsigned char>(b >> (8 * i));
    if (d2 <= most * most) return;
    int d = 1;
    while (d * d < d2) ++d;                  /* same way, less far */
    data[4] = static_cast<unsigned char>(128 + x * most / d);
    data[5] = static_cast<unsigned char>(128 + y * most / d);
}
#endif
