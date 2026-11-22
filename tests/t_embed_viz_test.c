#include <assert.h>
#include <stdint.h>

#include "t_embed_font.h"
#include "t_embed_viz.h"

int main(void) {
    /* strength normalisation: 0..80 codes -> 0..255, clamped */
    assert(viz_norm(-3) == 0);
    assert(viz_norm(40) == 127);
    assert(viz_norm(80) == 255);
    assert(viz_norm(999) == 255);
    assert(viz_pct(255) == 100u);
    assert(viz_pct(128) == 50u);

    /* colour */
    assert(viz_rgb(255, 255, 255) == 0xFFFFu);
    assert(viz_ramp(0) == viz_rgb(13, 16, 30));
    assert(viz_ramp(64) == viz_rgb(39, 52, 94));
    assert(viz_ramp(255) == viz_rgb(238, 151, 98));
    assert(viz_scale(0xFFFFu, 128) == 0x7BEFu);
    assert(viz_add(0x001Fu, 0x001Fu) == 0x001Fu);
    assert(viz_add(0x0800u, 0xF800u) == 0xF800u);

    /* band geometry */
    assert(viz_angle_deg(2196000u) == 0u);
    assert(viz_angle_deg(2501000u) == 180u);
    assert(viz_angle_deg(2806000u) == 359u);
    assert(viz_band_x(2196000u) == 0u);
    assert(viz_band_x(2806000u) == 319u);

    /* ladders and falloff */
    assert(viz_ladder_lit(0, 15) == 0u);
    assert(viz_ladder_lit(255, 15) == 15u);
    assert(viz_ladder_lit(128, 15) == 7u);
    assert(viz_falloff(0, 100) == 255);
    assert(viz_falloff(25, 100) == 192);
    assert(viz_falloff(100, 100) == 0);

    /* font: the two glyphs that used to be blank */
    uint8_t g[5] = {0};
    font_glyph('%', g);
    assert((g[0] | g[1] | g[2] | g[3] | g[4]) != 0);
    font_glyph('+', g);
    assert((g[0] | g[1] | g[2] | g[3] | g[4]) != 0);
    font_glyph('0', g);
    assert(g[0] == 0x3e);

    return 0;
}
