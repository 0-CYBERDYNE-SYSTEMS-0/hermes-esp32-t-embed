#include "t_embed_scenes.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static uint16_t verdict_color(uint8_t level) {
    return level >= THREAT_LEVEL_CONCERN ? VIZ_RED
         : level >= THREAT_LEVEL_WATCH ? VIZ_AMBER : VIZ_GREEN;
}

static const char *verdict_word(uint8_t level) {
    return level >= THREAT_LEVEL_CONCERN ? "CONCERN"
         : level >= THREAT_LEVEL_WATCH ? "WATCH" : "AMBIENT";
}

/* Body rows are y 22..163. The header (0..21) and page dots (164..167)
 * belong to scene_chrome(). */
static void clear_body(uint16_t *fb) {
    for (unsigned y = 22u; y < 164u; y++)
        for (unsigned x = 0; x < VIZ_W; x++) fb[y * VIZ_W + x] = VIZ_BG;
}

/* Pinned slot if it is live, else the strongest live track by peak code. */
static const threat_track_t *scene_target(const threat_state_t *h, int target_idx) {
    if (target_idx >= 0 && target_idx < (int)THREAT_TRACKED && h->track[target_idx].used)
        return &h->track[target_idx];
    const threat_track_t *best = NULL;
    for (unsigned i = 0; i < THREAT_TRACKED; i++) {
        const threat_track_t *t = &h->track[i];
        if (!t->used) continue;
        if (!best || t->code_max > best->code_max) best = t;
    }
    return best;
}

/* Same rule as the old draw_hunt_screen: once a baseline exists only NEW
 * tracks set the verdict, so known signals stop re-flagging every refresh. */
uint8_t scene_verdict(const threat_state_t *h, unsigned *new_n, unsigned *tracked_n) {
    unsigned nn = 0, tn = 0;
    uint8_t new_level = THREAT_LEVEL_AMBIENT;
    for (unsigned i = 0; i < THREAT_TRACKED; i++) {
        const threat_track_t *t = &h->track[i];
        if (!t->used) continue;
        tn++;
        if (!(t->reason & THREAT_REASON_NEW)) continue;
        nn++;
        if (t->level > new_level) new_level = t->level;
    }
    if (new_n) *new_n = nn;
    if (tracked_n) *tracked_n = tn;
    if (!h->baseline_valid) return h->verdict;
    return nn ? new_level : THREAT_LEVEL_AMBIENT;
}

void scene_chrome(uint16_t *fb, const scene_frame_t *f, const char *view_name,
                  unsigned view_index, unsigned view_count) {
    char buf[40], state[20];
    for (unsigned y = 0; y < 22u; y++)
        for (unsigned x = 0; x < VIZ_W; x++) fb[y * VIZ_W + x] = VIZ_PANEL;

    uint16_t chip = verdict_color(f->verdict);
    /* CONCERN pulses once a second so it reads at a glance. */
    if (f->verdict >= THREAT_LEVEL_CONCERN && ((f->now_ms / 500u) & 1u))
        chip = VIZ_GRID;
    for (int y = 4; y < 18; y++)
        for (int x = 6; x < 86; x++) viz_put(fb, x, y, chip);
    viz_text(fb, 10, 6, verdict_word(f->verdict), VIZ_PANEL, 1);

    snprintf(buf, sizeof(buf), "%lu", (unsigned long)(f->frequency_khz / 1000u));
    viz_text(fb, 96, 4, buf, VIZ_TEXT, 2);
    viz_text(fb, 96 + (int)strlen(buf) * 12 + 4, 9, "MHZ", VIZ_DIM, 1);

    /* Which view is this — same slot in every view so it never moves. The page
     * dots carry the position, so the name stands alone and cannot collide with
     * the freshness field. */
    viz_text(fb, 170, 7, view_name, VIZ_ACCENT, 1);

    /* D2/D3: freshness and link state, right-aligned, never hidden behind a menu.
     * Clamped to two digits so the field keeps its width on the glass. */
    unsigned age_s = (unsigned)(f->age_ms / 1000u);
    if (age_s > 99u) age_s = 99u;
    unsigned age_t = (unsigned)((f->age_ms % 1000u) / 100u);
    const char *word = f->link == SCENE_LINK_STALE ? "STALE"
                     : f->link == SCENE_LINK_PAUSED ? "PAUSED" : "LIVE";
    uint16_t sc = f->link == SCENE_LINK_STALE ? VIZ_RED
                : f->link == SCENE_LINK_PAUSED ? VIZ_AMBER : VIZ_ACCENT;
    snprintf(state, sizeof(state), "%s %u.%uS", word, age_s, age_t);
    {
        /* Boxed like every other state chip, so the field reads as chrome
         * rather than as another number. */
        int sw = (int)strlen(state) * 6;
        int x0 = (int)VIZ_W - sw - 14, x1 = (int)VIZ_W - 10;
        for (int x = x0; x <= x1; x++) {
            viz_put(fb, x, 4, sc);
            viz_put(fb, x, 17, sc);
        }
        for (int y = 4; y <= 17; y++) {
            viz_put(fb, x0, y, sc);
            viz_put(fb, x1, y, sc);
        }
        viz_text(fb, x0 + 4, 7, state, sc, 1);
    }

    /* Stale is a state, not a lie: name it across the top of the body and stop
     * pretending the last frame is current. */
    if (f->link == SCENE_LINK_STALE) {
        snprintf(buf, sizeof(buf), "NO FEED - LAST %u.%uS - FROZEN", age_s, age_t);
        for (unsigned y = 22u; y < 34u; y++)
            for (unsigned x = 0; x < VIZ_W; x++) viz_put(fb, (int)x, (int)y, VIZ_RED);
        viz_text(fb, 6, 24, buf, VIZ_PANEL, 1);
    }

    for (unsigned i = 0; i < view_count; i++) {
        uint16_t c = i == view_index ? VIZ_ACCENT : VIZ_GRID;
        for (unsigned x = 0; x < 8u; x++)
            for (unsigned y = 164u; y < 168u; y++)
                viz_put(fb, (int)(8u + i * 14u + x), (int)y, c);
    }
}

/* DIAL geometry: centre (100,110), arc radius 56..66, sweep -135..+135 deg.
 * 0 deg is straight up, clockwise positive. */
#define DIAL_CX 100
#define DIAL_CY 110

static void dial_polar(float deg, float r, int *x, int *y) {
    float rad = deg * 3.14159265f / 180.0f;
    *x = DIAL_CX + (int)lroundf(r * sinf(rad));
    *y = DIAL_CY - (int)lroundf(r * cosf(rad));
}

void scene_dial(uint16_t *fb, const threat_state_t *h, const scene_frame_t *f) {
    char buf[16];
    clear_body(fb);
    const threat_track_t *t = scene_target(h, f->target_idx);
    uint8_t norm = t ? viz_norm((int)t->ema_code - h->floor_code) : 0;
    uint8_t peak = t ? viz_norm((int)t->code_max - h->floor_code) : 0;

    /* Arc: filled up to the needle, colour follows the palette along the sweep. */
    for (float deg = -135.0f; deg <= 135.0f; deg += 0.5f) {
        float frac = (deg + 135.0f) / 270.0f;
        bool filled = frac * 255.0f <= (float)norm;
        uint16_t c = filled ? viz_ramp((uint8_t)(frac * 255.0f)) : VIZ_PANEL;
        for (float r = 56.0f; r <= 66.0f; r += 1.0f) {
            int x, y;
            dial_polar(deg, r, &x, &y);
            viz_put(fb, x, y, c);
        }
    }

    /* Zone ticks at 50 % and 80 %. */
    static const float zones[] = { 0.5f, 0.8f };
    for (unsigned z = 0; z < 2u; z++) {
        float deg = -135.0f + 270.0f * zones[z];
        for (float r = 52.0f; r <= 68.0f; r += 1.0f) {
            int x, y;
            dial_polar(deg, r, &x, &y);
            viz_put(fb, x, y, VIZ_GRID);
        }
    }

    /* Peak ghost: where the strongest level reached. */
    float pdeg = -135.0f + 270.0f * (float)peak / 255.0f;
    for (float r = 56.0f; r <= 66.0f; r += 1.0f) {
        int x, y;
        dial_polar(pdeg, r, &x, &y);
        viz_put(fb, x, y, VIZ_TEXT);
    }

    /* Needle. */
    float ndeg = -135.0f + 270.0f * (float)norm / 255.0f;
    for (float r = 0.0f; r <= 54.0f; r += 0.5f) {
        int x, y;
        dial_polar(ndeg, r, &x, &y);
        viz_put(fb, x, y, VIZ_TEXT);
    }

    if (!t) {
        viz_text(fb, 180, 60, "NO SIGNALS", VIZ_DIM, 1);
        return;
    }
    snprintf(buf, sizeof(buf), "%u%%", viz_pct(norm));
    viz_text(fb, 180, 40, buf, VIZ_TEXT, 3);
    snprintf(buf, sizeof(buf), "%lu.%03lu", (unsigned long)(t->khz / 1000u),
             (unsigned long)(t->khz % 1000u));
    viz_text(fb, 180, 88, buf, VIZ_TEXT, 2);
    viz_text(fb, 180, 108, verdict_word(f->verdict), verdict_color(f->verdict), 2);
    if (t->trend > 0)
        viz_text(fb, 180, 130, "CLOSING IN", VIZ_RED, 1);
    else if (t->trend < 0)
        viz_text(fb, 180, 130, "PULLING AWAY", VIZ_GREEN, 1);
    else
        viz_text(fb, 180, 130, "STEADY", VIZ_DIM, 1);
}

/* Stubs replaced in Tasks 5-8 of the plan. */
/* RADAR: frequency is the angle across the band (0 deg up, clockwise), proximity
 * is the radius (strongest sits nearest the centre). Phosphor persistence: the
 * disc is dimmed each frame rather than cleared, so blips leave fading trails. */
#define RADAR_CX 88
#define RADAR_CY 92
#define RADAR_R 64
#define RADAR_PERIOD_MS 2400u

static void radar_polar(float deg, float r, int *x, int *y) {
    float rad = deg * 3.14159265f / 180.0f;
    *x = RADAR_CX + (int)lroundf(r * sinf(rad));
    *y = RADAR_CY - (int)lroundf(r * cosf(rad));
}

void scene_radar(uint16_t *fb, const threat_state_t *h, const scene_frame_t *f) {
    char buf[16];

    /* Phosphor: dim the disc area, keep the rest. */
    for (unsigned y = 24u; y < 161u; y++)
        for (unsigned x = 20u; x < 157u; x++)
            fb[y * VIZ_W + x] = viz_scale(fb[y * VIZ_W + x], 200u);

    /* Range rings and crosshair. */
    for (int rr = 16; rr <= RADAR_R; rr += 16)
        for (float deg = 0.0f; deg < 360.0f; deg += 1.0f) {
            int x, y;
            radar_polar(deg, (float)rr, &x, &y);
            viz_put(fb, x, y, VIZ_GRID);
        }
    for (int d = -RADAR_R; d <= RADAR_R; d++) {
        viz_put(fb, RADAR_CX, RADAR_CY + d, VIZ_GRID);
        viz_put(fb, RADAR_CX + d, RADAR_CY, VIZ_GRID);
    }

    /* Sweep wedge: 25 rays, brightest at the leading edge, fading behind. */
    float sweep = (float)(f->now_ms % RADAR_PERIOD_MS) * 360.0f / (float)RADAR_PERIOD_MS;
    for (unsigned k = 0; k < 25u; k++) {
        float deg = sweep - (float)k * 1.5f;
        unsigned bright = 255u * (24u - k) / 24u;
        uint16_t c = viz_scale(VIZ_GREEN, bright);
        for (float r = 0.0f; r <= (float)RADAR_R; r += 1.0f) {
            int x, y;
            radar_polar(deg, r, &x, &y);
            viz_put_add(fb, x, y, c);
        }
    }

    /* Blips: lit at full brightness while the sweep passes, dim otherwise. */
    for (unsigned i = 0; i < THREAT_TRACKED; i++) {
        const threat_track_t *t = &h->track[i];
        if (!t->used) continue;
        uint8_t norm = viz_norm((int)t->ema_code - h->floor_code);
        float theta = (float)viz_angle_deg(t->khz);
        float diff = fabsf(fmodf(theta - sweep + 540.0f, 360.0f) - 180.0f);
        unsigned bright = diff < 8.0f ? 255u : 102u;
        float r = (float)RADAR_R * (float)(255 - norm) / 255.0f;
        int x, y;
        radar_polar(theta, r, &x, &y);
        for (int dy = -7; dy <= 7; dy++)
            for (int dx = -7; dx <= 7; dx++) {
                uint8_t a = viz_falloff(dx * dx + dy * dy, 49);
                uint16_t c = viz_scale(viz_ramp(norm), (unsigned)a * bright / 255u);
                viz_put_add(fb, x + dx, y + dy, c);
            }
        for (int dy = -2; dy <= 2; dy++)
            for (int dx = -2; dx <= 2; dx++)
                if (dx * dx + dy * dy <= 4)
                    viz_put_add(fb, x + dx, y + dy, viz_scale(VIZ_TEXT, bright));
    }

    /* Readout: the four strongest tracks by peak code. */
    unsigned order[THREAT_TRACKED], n = 0;
    for (unsigned i = 0; i < THREAT_TRACKED; i++)
        if (h->track[i].used) order[n++] = i;
    for (unsigned a = 0; a + 1u < n; a++)
        for (unsigned b = a + 1u; b < n; b++)
            if (h->track[order[b]].code_max > h->track[order[a]].code_max) {
                unsigned tmp = order[a]; order[a] = order[b]; order[b] = tmp;
            }
    for (unsigned i = 0; i < n && i < 4u; i++) {
        const threat_track_t *t = &h->track[order[i]];
        unsigned top = 28u + i * 30u;
        uint8_t norm = viz_norm((int)t->ema_code - h->floor_code);
        snprintf(buf, sizeof(buf), "%lu.%03lu", (unsigned long)(t->khz / 1000u),
                 (unsigned long)(t->khz % 1000u));
        viz_text(fb, 184, (int)top, buf, verdict_color(t->level), 1);
        bool is_new = (t->reason & THREAT_REASON_NEW) != 0;
        viz_text(fb, 184, (int)top + 9, is_new ? "NEW" : "KNOWN",
                 is_new ? VIZ_RED : VIZ_DIM, 1);
        viz_text(fb, 226, (int)top + 9, verdict_word(t->level), verdict_color(t->level), 1);
        snprintf(buf, sizeof(buf), "%u%%", viz_pct(norm));
        viz_text(fb, 284, (int)top + 9, buf, VIZ_TEXT, 1);
        for (unsigned x = 0; x < 120u; x++)
            for (unsigned y = top + 18u; y < top + 22u; y++)
                viz_put(fb, (int)(184u + x), (int)y,
                        x < (unsigned)norm * 120u / 255u ? viz_ramp(norm) : VIZ_PANEL);
    }
}
/* LADDER: one vertical 15-segment meter per live track, sorted by frequency.
 * Lit segments follow the palette bottom (cold) to top (hot). A white cap marks
 * the peak held; an amber notch marks the baseline snapshot. */
#define LADDER_SEGS 15u
#define LADDER_BOTTOM_Y 146u
#define LADDER_PITCH 8u
#define LADDER_COLS 8u
#define LADDER_COL_W 26u
#define LADDER_COL_PITCH 38u

void scene_ladder(uint16_t *fb, const threat_state_t *h, const scene_frame_t *f) {
    (void)f;
    char buf[8];
    clear_body(fb);

    unsigned order[THREAT_TRACKED], n = 0;
    for (unsigned i = 0; i < THREAT_TRACKED; i++)
        if (h->track[i].used) order[n++] = i;
    for (unsigned a = 0; a + 1u < n; a++)
        for (unsigned b = a + 1u; b < n; b++)
            if (h->track[order[b]].khz < h->track[order[a]].khz) {
                unsigned tmp = order[a]; order[a] = order[b]; order[b] = tmp;
            }

    for (unsigned i = 0; i < n && i < LADDER_COLS; i++) {
        const threat_track_t *t = &h->track[order[i]];
        unsigned x0 = 8u + i * LADDER_COL_PITCH;
        unsigned lit = viz_ladder_lit(viz_norm((int)t->ema_code - h->floor_code), LADDER_SEGS);
        unsigned peak = viz_ladder_lit(viz_norm((int)t->code_max - h->floor_code), LADDER_SEGS);

        for (unsigned k = 0; k < LADDER_SEGS; k++) {
            unsigned y0 = LADDER_BOTTOM_Y - k * LADDER_PITCH;
            /* Lit ramp starts at palette stop 64, not 0: the navy at 0 quantises to the
             * same RGB565 as VIZ_PANEL, so the coldest lit segment would look unlit. */
            uint16_t c = k < lit ? viz_ramp((uint8_t)(64u + k * 191u / (LADDER_SEGS - 1u)))
                                 : VIZ_PANEL;
            for (unsigned y = y0; y < y0 + 6u; y++)
                for (unsigned x = x0; x < x0 + LADDER_COL_W; x++)
                    fb[y * VIZ_W + x] = c;
        }

        if (peak > 0u) {
            unsigned y0 = LADDER_BOTTOM_Y - (peak - 1u) * LADDER_PITCH;
            for (unsigned y = y0; y < y0 + 2u; y++)
                for (unsigned x = x0; x < x0 + LADDER_COL_W; x++)
                    fb[y * VIZ_W + x] = VIZ_TEXT;
        }

        if (t->baseline_code != INT16_MIN) {
            unsigned bs = viz_ladder_lit(
                viz_norm((int)t->baseline_code - h->floor_code), LADDER_SEGS);
            if (bs > 0u) {
                unsigned y0 = LADDER_BOTTOM_Y - (bs - 1u) * LADDER_PITCH;
                for (unsigned y = y0 + 4u; y < y0 + 6u; y++)
                    for (unsigned x = x0; x < x0 + LADDER_COL_W; x++)
                        fb[y * VIZ_W + x] = VIZ_AMBER;
            }
        }

        snprintf(buf, sizeof(buf), "%lu", (unsigned long)(t->khz / 1000u));
        viz_text(fb, (int)x0, 153, buf, VIZ_DIM, 1);
    }
}
/* BLOOM: each live track is a glowing blob. x is its frequency across the band,
 * height is proximity (strong = high), glow radius and brightness follow strength.
 * Glows add together, so crowded signals brighten where they overlap. */
#define BLOOM_R 34
#define BLOOM_BASE_Y 146
#define BLOOM_RISE 116

void scene_bloom(uint16_t *fb, const threat_state_t *h, const scene_frame_t *f) {
    (void)f;
    char buf[8];
    clear_body(fb);
    unsigned label_i = 0;
    for (unsigned i = 0; i < THREAT_TRACKED; i++) {
        const threat_track_t *t = &h->track[i];
        if (!t->used) continue;
        uint8_t norm = viz_norm((int)t->ema_code - h->floor_code);
        int x = (int)viz_band_x(t->khz);
        int y = BLOOM_BASE_Y - (int)((unsigned)norm * BLOOM_RISE / 255u);
        uint16_t tint = viz_ramp(norm);
        for (int dy = -BLOOM_R; dy <= BLOOM_R; dy++)
            for (int dx = -BLOOM_R; dx <= BLOOM_R; dx++) {
                uint8_t a = viz_falloff(dx * dx + dy * dy, BLOOM_R * BLOOM_R);
                if (a) viz_put_add(fb, x + dx, y + dy, viz_scale(tint, a));
            }
        for (int dy = -3; dy <= 3; dy++)
            for (int dx = -3; dx <= 3; dx++) {
                uint8_t a = viz_falloff(dx * dx + dy * dy, 9);
                if (a) viz_put_add(fb, x + dx, y + dy, viz_scale(VIZ_TEXT, a));
            }

        snprintf(buf, sizeof(buf), "%lu", (unsigned long)(t->khz / 1000u));
        int lx = x - 22;
        if (lx < 0) lx = 0;
        if (lx > 296) lx = 296;
        viz_text(fb, lx, 26 + (int)label_i * 9, buf, VIZ_TEXT, 1);
        label_i++;
    }
}
/* TIMELINE: flags from the last 30 s as colour ticks on a time axis, newest on
 * the right, plus the four most recent flags as text. */
#define TIMELINE_WINDOW_S 30u
#define TIMELINE_AXIS_Y 112
#define TIMELINE_X0 12
#define TIMELINE_X1 308

void scene_timeline(uint16_t *fb, const threat_log_t *log, const scene_frame_t *f) {
    char buf[40];
    clear_body(fb);

    for (int x = TIMELINE_X0; x <= TIMELINE_X1; x++)
        viz_put(fb, x, TIMELINE_AXIS_Y, VIZ_GRID);
    viz_text(fb, 8, 120, "-30S", VIZ_DIM, 1);
    viz_text(fb, 292, 120, "NOW", VIZ_DIM, 1);

    if (!log->n) {
        viz_text(fb, 8, 60, "NO FLAGS YET", VIZ_DIM, 1);
        return;
    }

    for (unsigned i = 0; i < log->n; i++) {
        const threat_log_event_t *e = &log->ev[i];
        if (e->t_s > f->now_s) continue;
        uint32_t age = f->now_s - e->t_s;
        if (age > TIMELINE_WINDOW_S) continue;
        int x = TIMELINE_X1 - (int)(age * (TIMELINE_X1 - TIMELINE_X0) / TIMELINE_WINDOW_S);
        uint16_t c = verdict_color(e->level);
        for (int y = 100; y < 125; y++) {
            viz_put(fb, x, y, c);
            viz_put(fb, x + 1, y, c);
        }
    }

    unsigned shown = 0;
    for (unsigned j = log->n; j-- > 0u && shown < 4u; shown++) {
        const threat_log_event_t *e = &log->ev[j];
        snprintf(buf, sizeof(buf), "T%lu %lu.%03lu %s", (unsigned long)e->t_s,
                 (unsigned long)(e->khz / 1000u), (unsigned long)(e->khz % 1000u),
                 verdict_word(e->level));
        viz_text(fb, 8, 128 + (int)shown * 8, buf, verdict_color(e->level), 1);
    }
}

/* INFO: telemetry rows supplied by the caller, one per line from y 28. */
#define INFO_ROW_Y0 28
#define INFO_ROW_PITCH 12
#define INFO_MAX_ROWS 11u

void scene_info(uint16_t *fb, const char *const *rows, unsigned n) {
    clear_body(fb);
    if (n > INFO_MAX_ROWS) n = INFO_MAX_ROWS;
    for (unsigned i = 0; i < n; i++)
        viz_text(fb, 8, INFO_ROW_Y0 + (int)i * INFO_ROW_PITCH, rows[i],
                 i == 0 ? VIZ_ACCENT : VIZ_TEXT, 1);
}
