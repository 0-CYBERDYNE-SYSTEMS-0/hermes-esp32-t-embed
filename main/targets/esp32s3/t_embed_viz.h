#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VIZ_W 320u
#define VIZ_H 170u
#define VIZ_FULL_SCALE_CODES 80
#define VIZ_BAND_LO_KHZ 2196000u
#define VIZ_BAND_HI_KHZ 2806000u

#define VIZ_RGB(r, g, b) ((uint16_t)((((r) & 0xf8u) << 8) | (((g) & 0xfcu) << 3) | ((b) >> 3)))
#define VIZ_BG VIZ_RGB(6, 8, 12)
#define VIZ_PANEL VIZ_RGB(14, 17, 24)
#define VIZ_GRID VIZ_RGB(40, 46, 60)
#define VIZ_TEXT VIZ_RGB(230, 236, 244)
#define VIZ_DIM VIZ_RGB(110, 120, 140)
#define VIZ_ACCENT VIZ_RGB(90, 200, 255)
#define VIZ_GREEN VIZ_RGB(61, 220, 132)
#define VIZ_AMBER VIZ_RGB(255, 178, 36)
#define VIZ_RED VIZ_RGB(255, 77, 94)

uint16_t viz_rgb(unsigned r, unsigned g, unsigned b);
uint16_t viz_ramp(uint8_t v);
uint16_t viz_scale(uint16_t c, unsigned k256);
uint16_t viz_add(uint16_t a, uint16_t b);

uint8_t viz_norm(int over_floor_codes);
unsigned viz_pct(uint8_t v);
unsigned viz_angle_deg(uint32_t khz);
unsigned viz_band_x(uint32_t khz);
unsigned viz_ladder_lit(uint8_t v, unsigned segments);
uint8_t viz_falloff(int d2, int r2);

void viz_put(uint16_t *fb, int x, int y, uint16_t c);
void viz_put_add(uint16_t *fb, int x, int y, uint16_t c);
void viz_text(uint16_t *fb, int x, int y, const char *s, uint16_t color, unsigned scale);

#ifdef __cplusplus
}
#endif
