/* Small 5x7 bitmap font for the Vulkan FPS readout. */
#ifndef PS3_RSX_VK_FPS_HUD_H
#define PS3_RSX_VK_FPS_HUD_H

#include <stdint.h>

enum {
    RSX_VK_FPS_W = 12, RSX_VK_FPS_H = 16,
    RSX_VK_FPS_ADVANCE = RSX_VK_FPS_W + 2, RSX_VK_FPS_NGLYPHS = 14,
    RSX_VK_FPS_ATLAS_BYTES = RSX_VK_FPS_NGLYPHS * RSX_VK_FPS_W * RSX_VK_FPS_H * 4,
};

static inline int rsx_vk_fps_hud_glyph(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    switch (ch) {
        case 'F': return 10;
        case 'P': return 11;
        case 'S': return 12;
        case '-': return 13;
        default: return -1;
    }
}

/* PS3RECOMP_VK_FPS_COLOR: "RRGGBB", with or without '#'. Returns 0 and leaves
 * rgb alone for anything else. */
static inline int rsx_vk_fps_hud_color(const char* text, uint8_t rgb[3])
{
    uint32_t v = 0;
    int n = 0;
    if (!text) return 0;
    if (*text == '#') text++;
    for (; text[n]; n++) {
        const char c = text[n];
        const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0 || n == 6) return 0;
        v = v << 4 | (uint32_t)d;
    }
    if (n != 6) return 0;
    rgb[0] = (uint8_t)(v >> 16); rgb[1] = (uint8_t)(v >> 8); rgb[2] = (uint8_t)v;
    return 1;
}

/* 2x glyphs with a 1px eight-neighbor outline, and transparent untouched
 * pixels. Keep occupancy in ordinary memory for assembling copy regions;
 * the atlas itself can live in write-combined GPU-visible memory. `ink` is in
 * the image's own byte order. The outline is black, white around a dark ink. */
static inline void rsx_vk_fps_hud_atlas(
    uint8_t* atlas, uint16_t mask[RSX_VK_FPS_NGLYPHS][RSX_VK_FPS_H], const uint8_t ink_color[3])
{
    const uint8_t edge = ink_color[0] < 96 && ink_color[1] < 96 && ink_color[2] < 96 ? 255 : 0;
    static const uint8_t rows[RSX_VK_FPS_NGLYPHS][7] = {
        {14,17,19,21,25,17,14}, {4,12,4,4,4,4,14},   /* 0, 1 */
        {14,17,1,2,4,8,31},     {30,1,1,14,1,1,30},  /* 2, 3 */
        {2,6,10,18,31,2,2},     {31,16,16,30,1,1,30},/* 4, 5 */
        {14,16,16,30,17,17,14}, {31,1,2,4,8,8,8},    /* 6, 7 */
        {14,17,17,14,17,17,14}, {14,17,17,15,1,1,14}, /* 8, 9 */
        {31,16,16,30,16,16,16}, {30,17,17,30,16,16,16}, /* F, P */
        {15,16,16,14,1,1,30},   {0,0,0,31,0,0,0},      /* S, - */
    };

    for (unsigned g = 0; g < RSX_VK_FPS_NGLYPHS; g++) {
        unsigned ink[RSX_VK_FPS_H] = {0};
        for (unsigned y = 0; y < 7; y++)
            for (unsigned x = 0; x < 5; x++)
                if (rows[g][y] & (16u >> x)) {
                    const unsigned bits = 3u << (1 + 2 * x);
                    ink[1 + 2 * y] |= bits;
                    ink[2 + 2 * y] |= bits;
                }
        for (unsigned y = 0; y < RSX_VK_FPS_H; y++) {
            const unsigned core = ink[y];
            const unsigned thick = core |
                (y > 0 ? ink[y - 1] : 0) |
                (y + 1 < RSX_VK_FPS_H ? ink[y + 1] : 0);
            const unsigned occupied = (thick | (thick >> 1) | (thick << 1)) &
                                      ((1u << RSX_VK_FPS_W) - 1u);
            mask[g][y] = (uint16_t)occupied;
            for (unsigned x = 0; x < RSX_VK_FPS_W; x++) {
                uint8_t* pixel = atlas + (((g * RSX_VK_FPS_H + y) * RSX_VK_FPS_W + x) * 4);
                const int in = (core >> x) & 1u, on = (occupied >> x) & 1u;
                for (unsigned c = 0; c < 3; c++) pixel[c] = in ? ink_color[c] : on ? edge : 0;
                pixel[3] = on ? 255 : 0;
            }
        }
    }
}
#endif
