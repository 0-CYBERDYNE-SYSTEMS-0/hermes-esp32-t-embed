#include "t_embed_viz.h"

#include "t_embed_font.h"

/* Same stops as the waterfall palette that used to live in t_embed_ui.c. */
static const struct { uint8_t level, r, g, b; } RAMP[] = {
    { 0, 13, 16, 30 },
    { 64, 39, 52, 94 },
    { 128, 106, 82, 170 },
    { 192, 58, 153, 186 },
    { 255, 238, 151, 98 },
};

uint16_t viz_rgb(unsigned r, unsigned g, unsigned b) {
    return (uint16_t)(((r & 0xf8u) << 8) | ((g & 0xfcu) << 3) | (b >> 3));
}

uint16_t viz_ramp(uint8_t v) {
    const unsigned stops = sizeof(RAMP) / sizeof(RAMP[0]);
    for (unsigned i = 0; i + 1u < stops; i++) {
        if (v > RAMP[i + 1u].level) continue;
        int width = (int)RAMP[i + 1u].level - RAMP[i].level;
        int off = (int)v - RAMP[i].level;
        int r = RAMP[i].r + ((int)RAMP[i + 1u].r - RAMP[i].r) * off / width;
        int g = RAMP[i].g + ((int)RAMP[i + 1u].g - RAMP[i].g) * off / width;
        int b = RAMP[i].b + ((int)RAMP[i + 1u].b - RAMP[i].b) * off / width;
        return viz_rgb((unsigned)r, (unsigned)g, (unsigned)b);
    }
    return viz_rgb(RAMP[4].r, RAMP[4].g, RAMP[4].b);
}

uint16_t viz_scale(uint16_t c, unsigned k256) {
    unsigned r = ((unsigned)c >> 11) & 31u;
    unsigned g = ((unsigned)c >> 5) & 63u;
    unsigned b = (unsigned)c & 31u;
    r = r * k256 / 256u;
    g = g * k256 / 256u;
    b = b * k256 / 256u;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

static unsigned sat(unsigned a, unsigned b, unsigned max) {
    unsigned s = a + b;
    return s > max ? max : s;
}

uint16_t viz_add(uint16_t a, uint16_t b) {
    unsigned r = sat(((unsigned)a >> 11) & 31u, ((unsigned)b >> 11) & 31u, 31u);
    unsigned g = sat(((unsigned)a >> 5) & 63u, ((unsigned)b >> 5) & 63u, 63u);
    unsigned bl = sat((unsigned)a & 31u, (unsigned)b & 31u, 31u);
    return (uint16_t)((r << 11) | (g << 5) | bl);
}

uint8_t viz_norm(int over) {
    if (over <= 0) return 0;
    if (over >= VIZ_FULL_SCALE_CODES) return 255;
    return (uint8_t)(over * 255 / VIZ_FULL_SCALE_CODES);
}

unsigned viz_pct(uint8_t v) {
    return (unsigned)v * 100u / 255u;
}

unsigned viz_angle_deg(uint32_t khz) {
    if (khz <= VIZ_BAND_LO_KHZ) return 0u;
    if (khz >= VIZ_BAND_HI_KHZ) return 359u;
    return (unsigned)((uint64_t)(khz - VIZ_BAND_LO_KHZ) * 360u /
                      (VIZ_BAND_HI_KHZ - VIZ_BAND_LO_KHZ));
}

unsigned viz_band_x(uint32_t khz) {
    if (khz <= VIZ_BAND_LO_KHZ) return 0u;
    if (khz >= VIZ_BAND_HI_KHZ) return VIZ_W - 1u;
    return (unsigned)((uint64_t)(khz - VIZ_BAND_LO_KHZ) * (VIZ_W - 1u) /
                      (VIZ_BAND_HI_KHZ - VIZ_BAND_LO_KHZ));
}

unsigned viz_ladder_lit(uint8_t v, unsigned segments) {
    unsigned lit = (unsigned)v * segments / 255u;
    return lit > segments ? segments : lit;
}

uint8_t viz_falloff(int d2, int r2) {
    if (r2 <= 0 || d2 >= r2) return 0;
    if (d2 < 0) d2 = 0;
    return (uint8_t)(255 - d2 * 255 / r2);
}

void viz_put(uint16_t *fb, int x, int y, uint16_t c) {
    if (!fb || x < 0 || y < 0 || x >= (int)VIZ_W || y >= (int)VIZ_H) return;
    fb[(unsigned)y * VIZ_W + (unsigned)x] = c;
}

void viz_put_add(uint16_t *fb, int x, int y, uint16_t c) {
    if (!fb || x < 0 || y < 0 || x >= (int)VIZ_W || y >= (int)VIZ_H) return;
    uint16_t *p = &fb[(unsigned)y * VIZ_W + (unsigned)x];
    *p = viz_add(*p, c);
}

void viz_text(uint16_t *fb, int x, int y, const char *s, uint16_t color, unsigned scale) {
    if (!s || !scale) return;
    for (; *s; s++) {
        uint8_t cols[5];
        font_glyph(*s, cols);
        for (unsigned c = 0; c < 5u; c++)
            for (unsigned r = 0; r < 7u; r++)
                if (cols[c] & (1u << r))
                    for (unsigned sy = 0; sy < scale; sy++)
                        for (unsigned sx = 0; sx < scale; sx++)
                            viz_put(fb, x + (int)(c * scale + sx),
                                    y + (int)(r * scale + sy), color);
        x += (int)(6u * scale);
    }
}
