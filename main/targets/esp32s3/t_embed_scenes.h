#pragma once

#include <stdint.h>

#include "t_embed_viz.h"
#include "threat.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t frequency_khz;   /* tuned centre, kHz */
    uint8_t verdict;          /* THREAT_LEVEL_*, result of scene_verdict() */
    uint8_t baseline_valid;
    unsigned new_n;
    unsigned tracked_n;
    uint32_t now_ms;          /* esp_timer ms, drives sweeps and pulses */
    uint32_t now_s;           /* seconds, same origin as threat_log_t.ev[].t_s */
    int target_idx;           /* pinned slot, -1 = strongest */
} scene_frame_t;

uint8_t scene_verdict(const threat_state_t *h, unsigned *new_n, unsigned *tracked_n);
void scene_chrome(uint16_t *fb, const scene_frame_t *f, const char *view_name,
                  unsigned view_index, unsigned view_count);
void scene_dial(uint16_t *fb, const threat_state_t *h, const scene_frame_t *f);
void scene_radar(uint16_t *fb, const threat_state_t *h, const scene_frame_t *f);
void scene_ladder(uint16_t *fb, const threat_state_t *h, const scene_frame_t *f);
void scene_bloom(uint16_t *fb, const threat_state_t *h, const scene_frame_t *f);
void scene_timeline(uint16_t *fb, const threat_log_t *log, const scene_frame_t *f);
void scene_info(uint16_t *fb, const char *const *rows, unsigned n);

#ifdef __cplusplus
}
#endif
