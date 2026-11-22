#include <assert.h>
#include <stdint.h>
#include <string.h>

#include "t_embed_scenes.h"
#include "t_embed_viz.h"

static uint16_t fb[VIZ_W * VIZ_H];

static void clear_fb(void) { memset(fb, 0, sizeof(fb)); }

/* Brightness proxy: RGB565 integers do not order by brightness. */
static unsigned lum(uint16_t c) {
    return ((c >> 11) & 31u) + ((c >> 5) & 63u) + (c & 31u);
}

static void reset_track(threat_state_t *h, unsigned slot) {
    h->track[slot].used = 1;
    h->track[slot].baseline_code = INT16_MIN;
}

int main(void) {
    threat_state_t h;
    memset(&h, 0, sizeof(h));
    for (unsigned i = 0; i < THREAT_TRACKED; i++) h.track[i].baseline_code = INT16_MIN;

    /* verdict: no baseline falls back to the raw verdict */
    h.verdict = THREAT_LEVEL_WATCH;
    unsigned new_n = 9, tracked_n = 9;
    assert(scene_verdict(&h, &new_n, &tracked_n) == THREAT_LEVEL_WATCH);
    assert(new_n == 0u && tracked_n == 0u);

    /* verdict: with a baseline only NEW tracks count */
    h.baseline_valid = 1;
    h.track[0].used = 1;
    h.track[0].reason = THREAT_REASON_NEW;
    h.track[0].level = THREAT_LEVEL_CONCERN;
    h.track[1].used = 1;
    h.track[1].reason = THREAT_REASON_STEADY;
    h.track[1].level = THREAT_LEVEL_CONCERN;
    assert(scene_verdict(&h, &new_n, &tracked_n) == THREAT_LEVEL_CONCERN);
    assert(new_n == 1u && tracked_n == 2u);
    h.track[0].reason = THREAT_REASON_STEADY;
    assert(scene_verdict(&h, &new_n, &tracked_n) == THREAT_LEVEL_AMBIENT);
    assert(new_n == 0u);

    /* chrome: chip is filled with the verdict colour, body is untouched */
    scene_frame_t f = { .frequency_khz = 2437000u, .verdict = THREAT_LEVEL_CONCERN,
                        .baseline_valid = 1, .new_n = 1, .tracked_n = 2,
                        .now_ms = 0, .now_s = 0, .target_idx = -1,
                        .age_ms = 300u, .link = SCENE_LINK_LIVE };
    clear_fb();
    scene_chrome(fb, &f, "DIAL", 0u, 7u);
    assert(fb[10 * VIZ_W + 8] == VIZ_RED);
    assert(fb[100 * VIZ_W + 8] == 0u);

    /* D2/D3: a live frame leaves the body alone; a stale frame names itself. */
    assert(fb[26 * VIZ_W + 8] == 0u);
    f.link = SCENE_LINK_STALE;
    f.age_ms = 12400u;
    clear_fb();
    scene_chrome(fb, &f, "DIAL", 0u, 7u);
    assert(fb[26 * VIZ_W + 8] == VIZ_RED);       /* banner over the body */
    assert(fb[30 * VIZ_W + 300] == VIZ_RED);     /* full width, not a chip */
    /* the state word is drawn in red in the header, right of the view name */
    unsigned red_header = 0;
    for (unsigned y = 4; y < 18; y++)
        for (unsigned x = 240; x < 316; x++)
            if (fb[y * VIZ_W + x] == VIZ_RED) red_header++;
    assert(red_header > 0u);
    /* and a live frame must not paint red in that field, but must paint the
     * accent-coloured LIVE word — a silent no-op would pass a red-only check */
    f.link = SCENE_LINK_LIVE;
    f.age_ms = 300u;
    clear_fb();
    scene_chrome(fb, &f, "DIAL", 0u, 7u);
    red_header = 0;
    unsigned accent_header = 0;
    for (unsigned y = 4; y < 18; y++)
        for (unsigned x = 240; x < 316; x++) {
            if (fb[y * VIZ_W + x] == VIZ_RED) red_header++;
            if (fb[y * VIZ_W + x] == VIZ_ACCENT) accent_header++;
        }
    assert(red_header == 0u);
    assert(accent_header > 0u);

    /* DIAL: pixel (153,141) is radius 61.4 at angle 120.3 deg from (100,110).
     * Filled at full scale (fill runs to 135 deg), unfilled at zero (fill ends at -135). */
    clear_fb();
    threat_state_t d; memset(&d, 0, sizeof(d));
    for (unsigned i = 0; i < THREAT_TRACKED; i++) d.track[i].baseline_code = INT16_MIN;
    d.track[0].used = 1; d.track[0].khz = 2501000u;
    d.track[0].ema_code = 80; d.track[0].code_max = 80; d.track[0].level = THREAT_LEVEL_CONCERN;
    d.floor_code = 0;
    scene_frame_t df = { .frequency_khz = 2501000u, .verdict = THREAT_LEVEL_CONCERN,
                         .target_idx = -1 };
    scene_dial(fb, &d, &df);
    const int px = 141 * VIZ_W + 153;
    assert(fb[px] != VIZ_PANEL);
    clear_fb();
    d.track[0].ema_code = 0; d.track[0].code_max = 0;
    scene_dial(fb, &d, &df);
    assert(fb[px] == VIZ_PANEL);

    /* RADAR: signal at 180 deg with norm 0 sits on the rim, (88, 156).
     * Sweep parked at 90 deg (now_ms 600) so it does not cover the blip. */
    clear_fb();
    threat_state_t r; memset(&r, 0, sizeof(r));
    for (unsigned i = 0; i < THREAT_TRACKED; i++) r.track[i].baseline_code = INT16_MIN;
    r.track[0].used = 1; r.track[0].khz = 2501000u;
    r.track[0].ema_code = 0; r.track[0].code_max = 0; r.track[0].level = THREAT_LEVEL_AMBIENT;
    scene_frame_t rf = { .frequency_khz = 2501000u, .verdict = THREAT_LEVEL_AMBIENT,
                         .now_ms = 600u, .target_idx = -1 };
    scene_radar(fb, &r, &rf);
    assert(fb[156 * VIZ_W + 88] != VIZ_GRID);
    clear_fb();
    r.track[0].used = 0;
    scene_radar(fb, &r, &rf);
    assert(fb[156 * VIZ_W + 88] == VIZ_GRID);

    /* LADDER: full-scale track in column 0 lights the top and bottom segments. */
    clear_fb();
    threat_state_t L; memset(&L, 0, sizeof(L));
    for (unsigned i = 0; i < THREAT_TRACKED; i++) L.track[i].baseline_code = INT16_MIN;
    L.track[0].used = 1; L.track[0].khz = 2437000u;
    L.track[0].ema_code = 80; L.track[0].code_max = 80;
    scene_frame_t lf = { .frequency_khz = 2437000u, .verdict = THREAT_LEVEL_AMBIENT,
                         .target_idx = -1 };
    scene_ladder(fb, &L, &lf);
    assert(fb[36 * VIZ_W + 10] != VIZ_PANEL);
    assert(fb[146 * VIZ_W + 10] != VIZ_PANEL);
    assert(fb[146 * VIZ_W + 50] == VIZ_BG);

    /* BLOOM: centre of a full-scale signal is brighter than its glow edge. */
    clear_fb();
    threat_state_t b; memset(&b, 0, sizeof(b));
    for (unsigned i = 0; i < THREAT_TRACKED; i++) b.track[i].baseline_code = INT16_MIN;
    b.track[0].used = 1; b.track[0].khz = 2501000u;
    b.track[0].ema_code = 80; b.track[0].code_max = 80;
    scene_frame_t bf = { .frequency_khz = 2501000u, .verdict = THREAT_LEVEL_AMBIENT,
                         .target_idx = -1 };
    scene_bloom(fb, &b, &bf);
    {
        int x = (int)viz_band_x(2501000u);
        int y = 146 - 116;
        uint16_t core = fb[y * VIZ_W + x];
        uint16_t edge = fb[(y + 24) * VIZ_W + x];
        assert(core != VIZ_BG);
        assert(edge != VIZ_BG);
        assert(lum(core) > lum(edge));
    }

    /* TIMELINE: an event 10 s old lands at x = 308 - 98 = 210; the tick is 2 px wide. */
    clear_fb();
    threat_log_t lg; memset(&lg, 0, sizeof(lg));
    lg.n = 1; lg.ev[0].t_s = 90; lg.ev[0].khz = 2437000u; lg.ev[0].level = THREAT_LEVEL_CONCERN;
    scene_frame_t tf = { .now_s = 100, .target_idx = -1 };
    scene_timeline(fb, &lg, &tf);
    assert(fb[105 * VIZ_W + 210] == VIZ_RED);

    /* INFO: a row lands in the body. */
    clear_fb();
    const char *rows[] = { "BUILD LOCAL" };
    scene_info(fb, rows, 1);
    unsigned lit = 0;
    for (unsigned y = 28; y < 36; y++)
        for (unsigned x = 8; x < 80; x++)
            if (fb[y * VIZ_W + x] != VIZ_BG) lit++;
    assert(lit > 0u);

    (void)reset_track;
    return 0;
}
