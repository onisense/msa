/* A screen wider than 16:9 (PS3RECOMP_ASPECT, read by the renderer). While a race runs the scene's camera sees more on both sides;
 * the vertical field stays. The game goes on believing in 16:9: its cameras, layouts and corrections for 4:3 use that. Menus and all
 * that is drawn over the scene stay 16:9 in the middle (rsx_vulkan_backend.c, VK_CANVAS).
 *
 * Where to do it, how the game tells that a race is on and the shape of the split screen's cameras come from nynjardin's port,
 * https://github.com/nynjardin/motorstorm-apocalypse-recomp (port/aspect.cpp, MIT, see THIRD_PARTY.md). */
#include "ppu_recomp.h"
#if (defined(__linux__) || defined(PS3_MINGW))
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

extern "C" double rsx_vk_wide(void);
extern "C" void rsx_vk_wide_scene(int on);
extern "C" void __real__Z13func_006628E0P11ppu_context(ppu_context*);

/* 1: a race, also while it loads or stands still; 0: menus; -1: too early to say. The game's state: IsRaceConfig of its GameConfig. */
extern "C" int msa_race_on(void)
{
    uint32_t p = 0x012ECE5Cu;
    for (const uint32_t at : { 0u, 0x298u, 0xE8u }) { p = vm_read32(p + at); if (p < 0x10000u || p >= 0xC0000000u) return -1; }
    return vm_read8(p + 0x14 + 0x116C) != 0;
}
/* The camera of a scene: f1 the vertical field, f2 width to height, f5 and f6 the near and the far plane. */
extern "C" void __wrap__Z13func_006628E0P11ppu_context(ppu_context* ctx)
{
    static const double wide = rsx_vk_wide();
    if (wide > 1.0) {
        static std::atomic<int> last{-2};
        const int race = msa_race_on() > 0;
        if (last.exchange(race) != race) { rsx_vk_wide_scene(race); fprintf(stderr, "[wide] %s\n", race ? "a race: the scene fills the width" : "no race: all in the middle"); }
        const double fov = ctx->fpr[1], shape = ctx->fpr[2] / (16.0 / 9.0);
        const bool whole = std::fabs(shape - 1.0) < 0.03, half = std::fabs(shape / std::sqrt(2.0) - 1.0) < 0.01,      /* two players: 1/sqrt 2 of the width, half the height */
                   beside = std::fabs(shape / 0.5 - 1.0) < 0.03;            /* two players side by side: half the width, the whole height (0.499) */
        if (race && fov > 0.01 && fov < 3.0 && (whole || half || beside)) ctx->fpr[2] = (double)(float)(ctx->fpr[2] * wide);
    }
    __real__Z13func_006628E0P11ppu_context(ctx);
}
#endif
