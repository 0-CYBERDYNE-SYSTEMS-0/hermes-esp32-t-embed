#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Five columns, seven rows. Bit r of out[c] is the pixel at row r, column c. */
void font_glyph(char c, uint8_t out[5]);

#ifdef __cplusplus
}
#endif
