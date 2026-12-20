/* Compact on-device waterfall for the standard LILYGO T-Embed. */
#include "t_embed_ui.h"
#include "t_embed_gesture.h"
#include "threat.h"
#include "t_embed_font.h"
#include "t_embed_scenes.h"
#include "t_embed_viz.h"

#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/pulse_cnt.h"
#include "driver/spi_master.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

#define LCD_W 320u
#define LCD_H 170u
#define LCD_ROW_BYTES (LCD_W * 2u)
#define LCD_SPI_HZ 40000000

#define PIN_LCD_SCLK GPIO_NUM_12
#define PIN_LCD_MOSI GPIO_NUM_11
#define PIN_LCD_CS GPIO_NUM_10
#define PIN_LCD_DC GPIO_NUM_13
#define PIN_LCD_RST GPIO_NUM_9
#define PIN_LCD_BL GPIO_NUM_15
#define PIN_POWER_ON GPIO_NUM_46
#define PIN_LED_DATA GPIO_NUM_42
#define PIN_LED_CLOCK GPIO_NUM_45
#define PIN_ENCODER_A GPIO_NUM_2
#define PIN_ENCODER_B GPIO_NUM_1
#define PIN_ENCODER_KEY GPIO_NUM_0
#define LED_COUNT 7u
#define LED_DIM_BRIGHTNESS 4u

#define HEADER_H 24u
#define GRAPH_X 0u
#define GRAPH_Y 24u
#define GRAPH_H 29u
#define AXIS_Y 53u
#define WATER_Y 61u
#define WATER_H 97u
#define FOOTER_Y 158u
#define FOOTER_H 12u
#define STRIP_ROWS 8u
#define CAPTURE_GAP_US 12000
#define RGB565_COLOR(r, g, b) \
    (uint16_t)((((r) & 0xf8u) << 8) | (((g) & 0xfcu) << 3) | ((b) >> 3))


static spi_device_handle_t lcd;
static uint8_t *waterfall; /* PSRAM history; transferred through internal DMA strips */
static uint8_t *dma_strip;
#define line dma_strip /* single scanline work area lives in the DMA strip */
#define trace_y (dma_strip + LCD_ROW_BYTES) /* second strip row remains available */
static unsigned water_head;
static unsigned step_mhz = 1;
static unsigned rate_code = 1;
static bool paused;
static int64_t next_capture_us;
static int64_t last_frame_us;
static pcnt_unit_handle_t encoder_pcnt;
static pcnt_channel_handle_t encoder_channel_a;
static pcnt_channel_handle_t encoder_channel_b;
static bool encoder_pcnt_ready;
static bool mic_leds_ready;
static bool mic_led_state_known;
static bool mic_led_enabled;
static bool mic_led_muted;
static int encoder_edges;
static t_embed_gesture_state_t gesture;
static bool gesture_initialized;
static bool sdr_menu_active;
static bool sdr_span_menu_active;
static bool sdr_base_menu_active;
static unsigned sdr_base_selection;
static bool sdr_menu_wait_release;
static unsigned sdr_menu_selection;
static unsigned sdr_span_selection;
static bool microphone_menu_active;
static bool microphone_menu_wait_release;
static unsigned microphone_menu_selection;
static bool home_requested;

/* D5: ending a session is a held confirm, never a tapped menu item. */
static bool sdr_confirm_active;
static bool sdr_confirm_wait_release;
static uint32_t confirm_drawn_pct = 255u;
static uint32_t confirm_drawn_ms;

/* D2/D3: one heartbeat for the whole app — when did real data last arrive? */
static uint32_t last_data_ms;
static uint32_t last_header_ms;

/* D8: sequence-numbered operator actions, in PSRAM, never in BSS. */
#define UI_AUDIT_DEPTH 24u
typedef struct {
    uint32_t seq;
    uint32_t t_s;
    char text[18];
} ui_audit_entry_t;
static ui_audit_entry_t *ui_audit;
static unsigned ui_audit_head;
static unsigned ui_audit_count;
static uint32_t ui_audit_seq;

static void ui_audit_push(const char *text) {
    if (!ui_audit || !text) return;
    ui_audit_entry_t *e = &ui_audit[ui_audit_head];
    ui_audit_seq++;
    e->seq = ui_audit_seq;
    e->t_s = (uint32_t)(esp_timer_get_time() / 1000000);
    strncpy(e->text, text, sizeof(e->text) - 1u);
    e->text[sizeof(e->text) - 1u] = '\0';
    ui_audit_head = (ui_audit_head + 1u) % UI_AUDIT_DEPTH;
    if (ui_audit_count < UI_AUDIT_DEPTH) ui_audit_count++;
}

static const ui_audit_entry_t *ui_audit_last(void) {
    if (!ui_audit || !ui_audit_count) return NULL;
    unsigned idx = (ui_audit_head + UI_AUDIT_DEPTH - 1u) % UI_AUDIT_DEPTH;
    return &ui_audit[idx];
}

/* Newest first, one line per entry: "SEQ 0042 T1234 HOME ARM". Text only —
 * the ring never holds a credential, so this is safe to print on demand. */
unsigned t_embed_ui_audit_text(char *out, size_t cap, unsigned max) {
    if (!out || cap == 0u || !ui_audit) return 0;
    out[0] = '\0';
    size_t used = 0;
    unsigned n = 0;
    for (unsigned i = 0; i < max && i < ui_audit_count; i++) {
        unsigned idx = (ui_audit_head + UI_AUDIT_DEPTH - 1u - i) % UI_AUDIT_DEPTH;
        const ui_audit_entry_t *e = &ui_audit[idx];
        int wrote = snprintf(out + used, cap - used, "SEQ %04lu T%lu %s\n",
                             (unsigned long)e->seq, (unsigned long)e->t_s, e->text);
        if (wrote <= 0 || (size_t)wrote >= cap - used) break;
        used += (size_t)wrote;
        n++;
    }
    return n;
}

static bool frame_flush_suppressed;
static bool overlay_cache_valid;
static const char *overlay_title;
static const char *const *overlay_items;
static const char *overlay_hint;
static unsigned overlay_count;
static unsigned overlay_selection;
static bool prompt_overlay_valid;
static uint32_t prompt_overlay_hash;
static unsigned prompt_overlay_scroll;
static unsigned prompt_overlay_selection;
static bool prompt_overlay_answer_view;
static unsigned prompt_overlay_outcome;
static bool mic_screen_drawn;
static bool mic_bridge_connected;
static bool mic_screen_muted;
static bool view_valid;
static t_embed_ui_view_t last_view;
static t_embed_ui_stats_t stats;

/* Tokyo Night colors keep the chrome dim and reserve brighter hues for signal. */
static const uint16_t COLOR_BG = RGB565_COLOR(13, 16, 30);
static const uint16_t COLOR_HEADER = RGB565_COLOR(26, 27, 38);
static const uint16_t COLOR_GRID = RGB565_COLOR(57, 66, 97);
static const uint16_t COLOR_TEXT = RGB565_COLOR(182, 194, 245);
static const uint16_t COLOR_DIM = RGB565_COLOR(107, 120, 163);
static const uint16_t COLOR_ACCENT = RGB565_COLOR(125, 207, 255);
static const uint16_t COLOR_PEAK = RGB565_COLOR(255, 158, 100);
static const uint16_t COLOR_MUTE = RGB565_COLOR(190, 78, 98);
static const uint16_t COLOR_RED = RGB565_COLOR(255, 77, 94);

/* D2/D3: one heartbeat for the whole app — when did real data last arrive? */
static uint32_t boot_ms;

static uint32_t data_age_ms(void) {
    uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
    /* Before the first frame, age is measured from boot so a dead radio still
     * goes stale instead of sitting at LIVE 0.0S forever. */
    uint32_t base = last_data_ms ? last_data_ms : boot_ms;
    if (!base) return 60000u;
    uint32_t age = now_ms - base;
    return age > 60000u ? 60000u : age;
}

static uint8_t link_state(void) {
    if (stats.paused) return SCENE_LINK_PAUSED;
    return data_age_ms() > SCENE_STALE_MS ? SCENE_LINK_STALE : SCENE_LINK_LIVE;
}

/* The same three words, in the same field, in every view and on the spectrum. */
static void link_state_text(char *out, size_t n) {
    uint32_t age = data_age_ms();
    unsigned s = (unsigned)(age / 1000u);
    if (s > 99u) s = 99u;
    unsigned tenths = (unsigned)((age % 1000u) / 100u);
    const char *word = stats.paused ? "PAUSED" : "LIVE";
    if (!stats.paused && age > SCENE_STALE_MS) word = "STALE";
    snprintf(out, n, "%s %u.%uS", word, s, tenths);
}

/* --------------------------- tracker-hunt triage --------------------------- */
#define VIEW_DIAL 0u
#define VIEW_RADAR 1u
#define VIEW_LADDER 2u
#define VIEW_BLOOM 3u
#define VIEW_SPECTRUM 4u
#define VIEW_TIMELINE 5u
#define VIEW_INFO 6u
#define VIEW_COUNT 7u
#define HUNT_LOG_CAP 12u
#define HUNT_NVS_NS "hunt"

typedef struct {
    uint32_t khz;
    int16_t code;
    int16_t pad;
} hunt_base_slot_t;

#define HUNT_AUTO_BASE_FRAMES 120u /* ~12 s of captures = default baseline */

static threat_state_t hunt;
static threat_log_t hunt_log;
static unsigned hunt_screen = VIEW_DIAL;
static uint16_t *viz_fb;          /* PSRAM framebuffer, host-order RGB565 */
static uint8_t *shot_fb;          /* PSRAM shadow of the panel, big-endian */
static unsigned viz_drawn_view = VIEW_COUNT; /* view the buffer last held */
static uint32_t hunt_changed_seen;
static uint32_t hunt_last_draw_us;
static uint8_t hunt_logged_level[THREAT_TRACKED];
static bool hunt_base_suppressed; /* explicit CLEAR ends auto-baselining */
static bool hunt_base_auto;       /* the current baseline was auto-recorded */
static int hunt_target_idx = -1;  /* pinned target slot; -1 = auto */
static volatile uint32_t key_latch;
static t_embed_ui_event_hook_t event_hook;

void t_embed_ui_set_event_hook(t_embed_ui_event_hook_t hook) { event_hook = hook; }

static void IRAM_ATTR hunt_key_isr(void *arg) {
    (void)arg;
    if (gpio_get_level(PIN_ENCODER_KEY) == 0) key_latch = 1u;
}

static void hunt_log_add(uint32_t khz, uint8_t level, uint8_t reason) {
    threat_log_push(&hunt_log, (uint32_t)(esp_timer_get_time() / 1000000),
                    khz, level, reason);
}

static void hunt_nvs_save_baseline(void) {
    hunt_base_slot_t slots[THREAT_TRACKED];
    for (unsigned i = 0; i < THREAT_TRACKED; i++) {
        slots[i].khz = hunt.track[i].khz;
        slots[i].code = hunt.track[i].baseline_code;
        slots[i].pad = 0;
    }
    nvs_handle_t h;
    if (nvs_open(HUNT_NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    (void)nvs_set_blob(h, "base", slots, sizeof(slots));
    (void)nvs_set_u8(h, "base_ok", hunt.baseline_valid);
    (void)nvs_commit(h);
    nvs_close(h);
}

static void hunt_nvs_load_baseline(void) {
    nvs_handle_t h;
    if (nvs_open(HUNT_NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    hunt_base_slot_t slots[THREAT_TRACKED];
    size_t n = sizeof(slots);
    uint8_t ok = 0;
    if (nvs_get_blob(h, "base", slots, &n) == ESP_OK && n == sizeof(slots) &&
        nvs_get_u8(h, "base_ok", &ok) == ESP_OK && ok) {
        for (unsigned i = 0; i < THREAT_TRACKED; i++) {
            hunt.track[i].khz = slots[i].khz;
            hunt.track[i].baseline_code = slots[i].code;
        }
        hunt.baseline_valid = 1;
    }
    nvs_close(h);
}

static const char *hunt_level_word(uint8_t level) {
    return level >= THREAT_LEVEL_CONCERN ? "CONCERN"
         : level >= THREAT_LEVEL_WATCH ? "WATCH" : "AMBIENT";
}

static inline void pixel_be(uint8_t *where, uint16_t color) {
    where[0] = (uint8_t)(color >> 8);
    where[1] = (uint8_t)color;
}

static void record_failure(void) {
    if (stats.failures != UINT32_MAX) stats.failures++;
}

static void record_ui_result(esp_err_t result) {
    if (result != ESP_OK) record_failure();
}

static uint16_t power_color(unsigned level) {
    return viz_ramp(level > 255u ? 255u : (uint8_t)level);
}

static esp_err_t tx_raw(const void *data, size_t size, bool data_mode) {
    if (!size) return ESP_OK;
    gpio_set_level(PIN_LCD_DC, data_mode ? 1 : 0);
    spi_transaction_t t = { .length = size * 8u, .tx_buffer = data };
    return spi_device_polling_transmit(lcd, &t);
}

static esp_err_t command(uint8_t cmd, const void *params, size_t nparams) {
    gpio_set_level(PIN_LCD_DC, 0);
    spi_transaction_t t = { .length = 8, .flags = SPI_TRANS_USE_TXDATA };
    t.tx_data[0] = cmd;
    esp_err_t err = spi_device_polling_transmit(lcd, &t);
    if (err != ESP_OK) return err;
    return tx_raw(params, nparams, true);
}

static esp_err_t write_window(unsigned x, unsigned y, unsigned width,
                              unsigned height, const uint8_t *pixels,
                              size_t bytes) {
    if (!width || !height || x + width > LCD_W || y + height > LCD_H) return ESP_ERR_INVALID_ARG;
    /* Keep the host-visible shadow in step with every full-width panel write,
     * so `SHOT?` reports the glass rather than a partial composite. */
    if (shot_fb && x == 0u && width == LCD_W && bytes >= (size_t)height * LCD_ROW_BYTES)
        memcpy(shot_fb + (size_t)y * LCD_ROW_BYTES, pixels, (size_t)height * LCD_ROW_BYTES);
    /* TFT_eSPI auto-enables CGRAM_OFFSET for 170x320 panels. Its rotation-3
     * table uses rowstart=35; rotation maps that portrait column gap to Y. */
    const unsigned y_offset = 35u;
    uint8_t col[4] = { (uint8_t)(x >> 8), (uint8_t)x,
                       (uint8_t)((x + width - 1) >> 8), (uint8_t)(x + width - 1) };
    unsigned y0 = y + y_offset, y1 = y0 + height - 1;
    uint8_t row[4] = { (uint8_t)(y0 >> 8), (uint8_t)y0,
                       (uint8_t)(y1 >> 8), (uint8_t)y1 };
    esp_err_t err = command(0x2a, col, sizeof(col));
    if (err != ESP_OK) return err;
    err = command(0x2b, row, sizeof(row));
    if (err != ESP_OK) return err;
    gpio_set_level(PIN_LCD_DC, 0);
    spi_transaction_t start = { .length = 8, .flags = SPI_TRANS_USE_TXDATA };
    start.tx_data[0] = 0x2c;
    err = spi_device_polling_transmit(lcd, &start);
    if (err != ESP_OK) return err;
    return tx_raw(pixels, bytes, true);
}

/* Host-side verification: a shadow of what was last written to the panel, so
 * `SHOT?` can hand the real glass back to a host instead of a designer's guess. */
const uint8_t *t_embed_ui_snapshot(unsigned *w, unsigned *h, size_t *bytes) {
    if (!shot_fb) return NULL;
    if (w) *w = LCD_W;
    if (h) *h = LCD_H;
    if (bytes) *bytes = (size_t)LCD_W * LCD_H * 2u;
    return shot_fb;
}

static esp_err_t draw_row(unsigned y, const uint8_t *pixels) {
    return write_window(0, y, LCD_W, 1, pixels, LCD_ROW_BYTES);
}

void t_embed_ui_set_frame_flush_suppressed(bool suppressed) {
    frame_flush_suppressed = suppressed;
}

void t_embed_ui_flush_framebuffer(const uint16_t *pixels, unsigned y0, unsigned y1) {
    if (!stats.ready || !pixels || y0 >= LCD_H) return;
    if (y1 > LCD_H) y1 = LCD_H;
    if (y1 <= y0) return;
    for (unsigned y = y0; y < y1;) {
        unsigned rows = y1 - y;
        if (rows > STRIP_ROWS) rows = STRIP_ROWS;
        memcpy(dma_strip, (const uint8_t *)pixels + y * LCD_ROW_BYTES,
               rows * LCD_ROW_BYTES);
        record_ui_result(write_window(0, y, LCD_W, rows, dma_strip,
                                      rows * LCD_ROW_BYTES));
        y += rows;
    }
}

void t_embed_ui_display_flush(const uint16_t *pixels, unsigned y0, unsigned y1) {
    if (!frame_flush_suppressed) t_embed_ui_flush_framebuffer(pixels, y0, y1);
}

static void put_text_scanline(int x, unsigned text_y, unsigned screen_y,
                              const char *text, uint16_t color);

/* -------------------------------------------------------------------------
 * Panel language: chips, boxed rows and a footer bar, so the glass reads as
 * one instrument rather than three apps drawing their own chrome.
 * Every helper is scanline-shaped: the renderers below are called once per
 * panel row with `line` pointing at that row.
 * ---------------------------------------------------------------------- */
static void band_scan(unsigned y, unsigned y0, unsigned y1, int x0, int x1, uint16_t color) {
    if (y < y0 || y >= y1) return;
    if (x0 < 0) x0 = 0;
    if (x1 > (int)LCD_W) x1 = (int)LCD_W;
    for (int x = x0; x < x1; x++) pixel_be(line + 2u * x, color);
}

/* One-pixel outline: top and bottom rows, plus the two verticals on every row. */
static void frame_scan(unsigned y, unsigned y0, unsigned y1, int x0, int x1, uint16_t color) {
    if (y < y0 || y > y1) return;
    if (y == y0 || y == y1) {
        for (int x = x0; x <= x1; x++) pixel_be(line + 2u * x, color);
        return;
    }
    pixel_be(line + 2u * x0, color);
    pixel_be(line + 2u * x1, color);
}

/* Bordered label, top-left anchored: the state chip on every screen. */
static void chip_scan(unsigned y, int x, unsigned y0, const char *text, uint16_t color) {
    int w = (int)strlen(text) * 6 + 8;
    frame_scan(y, y0, y0 + 12u, x, x + w, color);
    put_text_scanline(x + 4, y0 + 3u, y, text, color);
}

static void footer_hint_scan(unsigned y, const char *hint, const char *right) {
    if (y < 153u) return;
    if (y == 153u) band_scan(y, 153u, 154u, 0, (int)LCD_W, COLOR_GRID);
    band_scan(y, 154u, 170u, 0, (int)LCD_W, COLOR_HEADER);
    put_text_scanline(8, 158, y, hint, COLOR_DIM);
    if (right) put_text_scanline((int)LCD_W - (int)strlen(right) * 6 - 8, 158, y, right, COLOR_DIM);
}

static void format_menu_pos(char out[12], unsigned pos, unsigned total) {
    char tmp[12];
    unsigned n = 0;
    unsigned v = total;
    do { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; } while (v && n < 5u);
    tmp[n++] = '/';
    v = pos;
    do { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; } while (v && n < 11u);
    for (unsigned i = 0; i < n; i++) out[i] = tmp[n - 1u - i];
    out[n] = '\0';
}

void t_embed_ui_render_menu_overlay(const char *title, const char *const *items,
                                    unsigned count, unsigned selected,
                                    const char *hint) {
    static unsigned overlay_scroll;
    if (!stats.ready || !title || !items || !count) return;
    selected %= count;
    if (overlay_cache_valid && overlay_title == title && overlay_items == items &&
        overlay_count == count && overlay_selection == selected && overlay_hint == hint)
        return;
    bool same_menu = overlay_cache_valid && overlay_title == title &&
                     overlay_items == items && overlay_count == count;
    overlay_cache_valid = true;
    overlay_title = title;
    overlay_items = items;
    overlay_count = count;
    overlay_selection = selected;
    overlay_hint = hint;
    prompt_overlay_valid = false;
    unsigned visible = count > 6u ? 6u : count;
    if (!same_menu || count <= 6u) overlay_scroll = 0u;
    if (selected < overlay_scroll) overlay_scroll = selected;
    if (selected >= overlay_scroll + visible) overlay_scroll = selected - (visible - 1u);
    if (overlay_scroll + visible > count) overlay_scroll = count - visible;
    char pos[12];
    const char *right = NULL;
    if (count > 6u) {
        format_menu_pos(pos, selected + 1u, count);
        right = pos;
    }
    unsigned row_h = visible >= 6u ? 17u : (visible == 5u ? 19u : 22u);
    for (unsigned y = 0; y < LCD_H; y++) {
        band_scan(y, 0, LCD_H, 0, (int)LCD_W, COLOR_BG);
        band_scan(y, 0, 24u, 0, (int)LCD_W, COLOR_HEADER);
        if (y == 23u) band_scan(y, 23u, 24u, 0, (int)LCD_W, COLOR_GRID);
        put_text_scanline(8, 8, y, title, COLOR_ACCENT);
        for (unsigned i = 0; i < visible; i++) {
            unsigned item_index = overlay_scroll + i;
            unsigned top = 32u + i * (row_h + 2u);
            unsigned bottom = top + row_h - 1u;
            bool on = item_index == selected;
            band_scan(y, top, bottom + 1u, 8, (int)LCD_W - 8, on ? COLOR_HEADER : COLOR_BG);
            if (on) band_scan(y, top, bottom + 1u, 8, 11, COLOR_ACCENT);
            frame_scan(y, top, bottom, 8, (int)LCD_W - 9, on ? COLOR_ACCENT : COLOR_GRID);
            put_text_scanline(18, top + (row_h - 7u) / 2u, y, items[item_index],
                              on ? COLOR_ACCENT : COLOR_TEXT);
        }
        footer_hint_scan(y, hint ? hint : "TURN SELECT - PRESS OPEN", right);
        record_ui_result(draw_row(y, line));
    }
}

void t_embed_ui_invalidate_overlays(void) {
    overlay_cache_valid = false;
    prompt_overlay_valid = false;
}
static void put_text_scanline(int x, unsigned text_y, unsigned screen_y,
                              const char *text, uint16_t color) {
    if (screen_y < text_y || screen_y >= text_y + 7u) return;
    unsigned row = screen_y - text_y;
    while (*text && x + 5 < (int)LCD_W) {
        uint8_t cols[5];
        font_glyph(*text++, cols);
        for (unsigned col = 0; col < 5; col++) {
            if (cols[col] & (1u << row)) pixel_be(line + 2u * (unsigned)(x + (int)col), color);
        }
        x += 6;
    }
}

/* D5: the only destructive act in the app gets a held confirm, a named
 * consequence, and a bar that proves the hold is being counted. */
void t_embed_ui_render_confirm_overlay(const char *title, const char *warning,
                                       const char *hint, unsigned pct) {
    if (!stats.ready || !title) return;
    if (pct > 100u) pct = 100u;
    for (unsigned y = 0; y < LCD_H; y++) {
        band_scan(y, 0, LCD_H, 0, (int)LCD_W, COLOR_BG);
        band_scan(y, 0, 24u, 0, (int)LCD_W, COLOR_HEADER);
        if (y == 23u) band_scan(y, 23u, 24u, 0, (int)LCD_W, COLOR_GRID);
        put_text_scanline(8, 8, y, "CONFIRM", COLOR_RED);
        /* panel */
        band_scan(y, 37u, 144u, 9, (int)LCD_W - 9, COLOR_HEADER);
        frame_scan(y, 36u, 144u, 8, (int)LCD_W - 9, COLOR_RED);
        put_text_scanline(18, 48, y, title, COLOR_RED);
        if (warning) put_text_scanline(18, 62, y, warning, COLOR_TEXT);
        if (y >= 84u && y < 96u) {
            for (unsigned i = 0; i < 10u; i++) {
                unsigned x0 = 18u + i * 28u;
                bool lit = (i + 1u) * 10u <= pct;
                band_scan(y, 84u, 96u, (int)x0, (int)(x0 + 24u),
                          lit ? COLOR_RED : COLOR_GRID);
            }
        }
        put_text_scanline(18, 104, y, "HOLD 1S", COLOR_RED);
        if (hint) put_text_scanline(18, 116, y, hint, COLOR_DIM);
        record_ui_result(draw_row(y, line));
    }
}

#define PROMPT_LINE_CHARS 52u
#define PROMPT_VISIBLE_LINES 7u

static char prompt_display_char(unsigned char value) {
    if (value >= 'a' && value <= 'z') return (char)(value - 'a' + 'A');
    if ((value >= 'A' && value <= 'Z') || (value >= '0' && value <= '9') ||
        value == ' ' || value == '-' || value == '=' || value == '.' ||
        value == ',' || value == ':' || value == '!' || value == '?' ||
        value == '/')
        return (char)value;
    return ' ';
}

static unsigned prompt_line_count(const char *text) {
    unsigned lines = 1u;
    unsigned column = 0u;
    if (!text) return lines;
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if (*p == '\r') continue;
        if (*p == '\n') {
            lines++;
            column = 0u;
            continue;
        }
        if ((*p & 0xc0u) == 0x80u) continue;
        if (column == PROMPT_LINE_CHARS) {
            lines++;
            column = 0u;
        }
        column++;
    }
    return lines;
}

unsigned t_embed_ui_prompt_max_scroll(const char *text) {
    unsigned lines = prompt_line_count(text);
    return lines > PROMPT_VISIBLE_LINES ? lines - PROMPT_VISIBLE_LINES : 0u;
}

static uint32_t prompt_text_hash(const char *title, const char *text) {
    uint32_t hash = 2166136261u;
    const char *parts[] = { title ? title : "", text ? text : "" };
    for (unsigned part = 0; part < 2u; part++) {
        for (const unsigned char *p = (const unsigned char *)parts[part]; *p; p++) {
            hash ^= *p;
            hash *= 16777619u;
        }
        hash ^= 0xffu;
        hash *= 16777619u;
    }
    return hash;
}

static void prompt_visible_lines(const char *text, unsigned first_line,
                                 char lines[PROMPT_VISIBLE_LINES][PROMPT_LINE_CHARS + 1u]) {
    memset(lines, 0, PROMPT_VISIBLE_LINES * (PROMPT_LINE_CHARS + 1u));
    unsigned line_index = 0u;
    unsigned column = 0u;
    if (!text) return;
    for (const unsigned char *p = (const unsigned char *)text; ; p++) {
        bool end = *p == '\0';
        if (end || *p == '\r' || *p == '\n' || column == PROMPT_LINE_CHARS) {
            if (line_index >= first_line && line_index - first_line < PROMPT_VISIBLE_LINES)
                lines[line_index - first_line][column] = '\0';
            if (end) break;
            if (*p == '\r') continue;
            line_index++;
            column = 0u;
            if (*p == '\n') continue;
        }
        if ((*p & 0xc0u) == 0x80u) continue;
        if (line_index >= first_line && line_index - first_line < PROMPT_VISIBLE_LINES)
            lines[line_index - first_line][column] = prompt_display_char(*p);
        column++;
    }
}

void t_embed_ui_render_prompt_overlay(const char *title, const char *text,
                                      unsigned scroll, bool answer_view,
                                      unsigned selected, unsigned outcome) {
    if (!stats.ready) return;
    if (!title) title = "HERMES ASKS";
    if (!text) text = "";
    unsigned max_scroll = t_embed_ui_prompt_max_scroll(text);
    if (scroll > max_scroll) scroll = max_scroll;
    selected %= 2u;
    uint32_t hash = prompt_text_hash(title, text);
    if (prompt_overlay_valid && prompt_overlay_hash == hash &&
        prompt_overlay_scroll == scroll && prompt_overlay_answer_view == answer_view &&
        prompt_overlay_selection == selected && prompt_overlay_outcome == outcome)
        return;
    prompt_overlay_valid = true;
    prompt_overlay_hash = hash;
    prompt_overlay_scroll = scroll;
    prompt_overlay_answer_view = answer_view;
    prompt_overlay_selection = selected;
    prompt_overlay_outcome = outcome;
    overlay_cache_valid = false;

    char visible[PROMPT_VISIBLE_LINES][PROMPT_LINE_CHARS + 1u];
    prompt_visible_lines(text, scroll, visible);
    char heading[53];
    size_t title_length = strlen(title);
    if (title_length > 52u) title_length = 52u;
    for (size_t i = 0; i < title_length; i++) heading[i] = prompt_display_char((unsigned char)title[i]);
    heading[title_length] = '\0';

    for (unsigned y = 0; y < LCD_H; y++) {
        uint16_t background = y < 25u ? COLOR_HEADER : COLOR_BG;
        for (unsigned x = 0; x < LCD_W; x++) pixel_be(line + 2u * x, background);
        if (y == 24u) {
            for (unsigned x = 0; x < LCD_W; x++) pixel_be(line + 2u * x, COLOR_GRID);
        }
        put_text_scanline(8, 8, y, heading, COLOR_ACCENT);
        for (unsigned i = 0; i < PROMPT_VISIBLE_LINES; i++)
            put_text_scanline(8, 34u + i * 13u, y, visible[i], COLOR_TEXT);
        if (outcome != 0u) {
            const char *message = outcome == 1u ? "ANSWER QUEUED WAITING" :
                                  outcome == 2u ? "QUESTION EXPIRED" :
                                  outcome == 4u ? "WAIT FOR ARMING WINDOW" :
                                  "REPLY FAILED RECONNECT";
            put_text_scanline(8, 153, y, message, COLOR_DIM);
        } else if (answer_view) {
            for (unsigned i = 0; i < 2u; i++) {
                unsigned first_x = i == 0u ? 32u : 168u;
                unsigned last_x = i == 0u ? 152u : 288u;
                uint16_t fill = i == selected ? COLOR_GRID : COLOR_HEADER;
                for (unsigned x = first_x; x < last_x; x++) pixel_be(line + 2u * x, fill);
                if (y == 140u || y == 157u) {
                    uint16_t edge = i == selected ? COLOR_ACCENT : COLOR_DIM;
                    for (unsigned x = first_x; x < last_x; x++) pixel_be(line + 2u * x, edge);
                }
                if (y >= 146u && y < 153u)
                    put_text_scanline((int)first_x + 12, 146, y,
                                      i == 0u ? "DENY" : "APPROVE",
                                      i == selected ? COLOR_ACCENT : COLOR_TEXT);
            }
            put_text_scanline(8, 160, y, "TURN SELECT PRESS CONFIRM", COLOR_DIM);
        } else {
            put_text_scanline(8, 153, y, "TURN SCROLL PRESS OPTIONS", COLOR_DIM);
        }
        record_ui_result(draw_row(y, line));
    }
}

static void put_text_scanline_scaled(int x, unsigned text_y, unsigned screen_y,
                                     const char *text, uint16_t color,
                                     unsigned scale) {
    if (!scale || screen_y < text_y || screen_y >= text_y + 7u * scale) return;
    unsigned row = (screen_y - text_y) / scale;
    while (*text && x + (int)(5u * scale) <= (int)LCD_W) {
        uint8_t cols[5];
        font_glyph(*text++, cols);
        for (unsigned col = 0; col < 5; col++) {
            if (cols[col] & (1u << row)) {
                for (unsigned dx = 0; dx < scale; dx++) {
                    unsigned pixel_x = (unsigned)x + col * scale + dx;
                    pixel_be(line + 2u * pixel_x, color);
                }
            }
        }
        x += (int)(6u * scale);
    }
}

static esp_err_t draw_status_bars(const t_embed_ui_view_t *view) {
    char frequency[12], span[16], step[16], state[20];
    snprintf(frequency, sizeof(frequency), "%u", view->frequency_mhz);
    unsigned span_mhz = view->rate_code == 6 ? 16u : view->rate_code == 0 ? 80u : 40u;
    snprintf(span, sizeof(span), "SPAN %uM", span_mhz);
    snprintf(step, sizeof(step), "STEP %u MHZ", view->step_mhz);
    size_t frequency_len = strlen(frequency);
    int frequency_x = 61 + (frequency_len < 4u ? (int)((4u - frequency_len) * 6u) : 0);
    /* D2/D3: the spectrum view carries the same freshness field as the scenes. */
    link_state_text(state, sizeof(state));
    uint8_t st = link_state();
    uint16_t state_color = st == SCENE_LINK_STALE ? COLOR_RED
                         : st == SCENE_LINK_PAUSED ? COLOR_PEAK : COLOR_ACCENT;

    for (unsigned y = 0; y < HEADER_H; y++) {
        for (unsigned x = 0; x < LCD_W; x++) pixel_be(line + x * 2u, COLOR_HEADER);
        if (y == HEADER_H - 1u) {
            for (unsigned x = 0; x < LCD_W; x++) pixel_be(line + x * 2u, COLOR_GRID);
        }
        put_text_scanline(6, 5, y, "ESP-SDR", COLOR_DIM);
        put_text_scanline_scaled(frequency_x, 3, y, frequency, COLOR_TEXT, 2);
        put_text_scanline(112, 9, y, "MHZ", COLOR_DIM);
        put_text_scanline(154, 9, y, span, COLOR_TEXT);
        chip_scan(y, (int)LCD_W - ((int)strlen(state) * 6 + 8) - 6, 5u, state, state_color);
        put_text_scanline(6, 15, y, step, COLOR_DIM);
        esp_err_t err = draw_row(y, line);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}

static esp_err_t draw_axis(const t_embed_ui_view_t *view) {
    unsigned span = view->rate_code == 6 ? 16u : view->rate_code == 0 ? 80u : 40u;
    char left[12], right[12];
    int left_mhz = (int)view->frequency_mhz - (int)(span / 2u);
    int right_mhz = (int)view->frequency_mhz + (int)(span / 2u);
    snprintf(left, sizeof(left), "%d", left_mhz);
    snprintf(right, sizeof(right), "%d", right_mhz);
    for (unsigned y = AXIS_Y; y < WATER_Y; y++) {
        for (unsigned x = 0; x < LCD_W; x++) pixel_be(line + x * 2u, COLOR_BG);
        put_text_scanline(2, AXIS_Y, y, left, COLOR_DIM);
        put_text_scanline((int)LCD_W - 2 - (int)strlen(right) * 6, AXIS_Y, y,
                          right, COLOR_DIM);
        esp_err_t err = draw_row(y, line);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}

static esp_err_t draw_footer(void) {
    for (unsigned y = FOOTER_Y; y < FOOTER_Y + FOOTER_H; y++) {
        for (unsigned x = 0; x < LCD_W; x++) pixel_be(line + x * 2u, COLOR_HEADER);
        for (unsigned x = 42; x < 144; x++) {
            unsigned level = (x - 42u) * 255u / 101u;
            pixel_be(line + x * 2u, power_color(level));
        }
        put_text_scanline(6, FOOTER_Y + 2u, y, "LOW", COLOR_DIM);
        put_text_scanline(158, FOOTER_Y + 2u, y, "REL PWR", COLOR_TEXT);
        put_text_scanline(281, FOOTER_Y + 2u, y, "HIGH", COLOR_DIM);
        esp_err_t err = draw_row(y, line);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}

static esp_err_t draw_graph(const uint8_t *bins, unsigned nfft) {
    unsigned span_khz = rate_code == 6u ? 16000u : rate_code == 0u ? 80000u : 40000u;
    int64_t lo_khz = (int64_t)stats.frequency_mhz * 1000 - (int64_t)span_khz / 2;
    unsigned peak = 0;
    if (bins && nfft) for (unsigned i = 0; i < nfft; i++) if (bins[i] > peak) peak = bins[i];
    unsigned floor = peak > 64u ? peak - 64u : 0u;
    unsigned range = peak > floor ? peak - floor : 1u;
    for (unsigned x = 0; x < LCD_W; x++) {
        unsigned first = (uint64_t)x * nfft / LCD_W;
        unsigned end = (uint64_t)(x + 1u) * nfft / LCD_W;
        if (end <= first) end = first + 1u;
        unsigned value = 0;
        for (unsigned k = first; k < end && k < nfft; k++) {
            unsigned sample = bins && nfft ? bins[(k + nfft / 2u) % nfft] : 0;
            if (sample > value) value = sample;
        }
        unsigned relative = value > floor ? value - floor : 0;
        if (relative > range) relative = range;
        trace_y[x] = (uint8_t)(GRAPH_Y + GRAPH_H - 1u - relative * (GRAPH_H - 1u) / range);
    }

    for (unsigned gy = 0; gy < GRAPH_H; gy++) {
        unsigned y = GRAPH_Y + gy;
        for (unsigned x = 0; x < LCD_W; x++) {
            uint16_t color = ((gy == 0u || gy == GRAPH_H / 2u || gy == GRAPH_H - 1u) || x % 80u == 0)
                                 ? COLOR_GRID : COLOR_BG;
            if (bins && (trace_y[x] == y || (trace_y[x] > 0u && trace_y[x] - 1u == y)))
                color = COLOR_ACCENT;
            if (gy < 3u) {
                for (unsigned i = 0; i < THREAT_TRACKED; i++) {
                    const threat_track_t *t = &hunt.track[i];
                    if (!t->used) continue;
                    if (t->level < THREAT_LEVEL_CONCERN && !(t->reason & THREAT_REASON_NEW)) continue;
                    int64_t off = (int64_t)t->khz - lo_khz;
                    if (off < 0 || off >= (int64_t)span_khz) continue;
                    if ((unsigned)(off * (int64_t)LCD_W / (int64_t)span_khz) == x) {
                        color = COLOR_RED;
                        break;
                    }
                }
            }
            pixel_be(line + x * 2u, color);
        }
        esp_err_t err = draw_row(y, line);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}

static void make_waterfall_row(const uint8_t *bins, unsigned nfft, uint8_t *row) {
    unsigned peak = 0;
    for (unsigned i = 0; i < nfft; i++) if (bins[i] > peak) peak = bins[i];
    unsigned floor = peak > 64u ? peak - 64u : 0u;
    for (unsigned x = 0; x < LCD_W; x++) {
        unsigned first = (uint64_t)x * nfft / LCD_W;
        unsigned end = (uint64_t)(x + 1u) * nfft / LCD_W;
        if (end <= first) end = first + 1u;
        unsigned value = 0;
        for (unsigned k = first; k < end && k < nfft; k++) {
            unsigned sample = bins[(k + nfft / 2u) % nfft];
            if (sample > value) value = sample;
        }
        unsigned relative = value > floor ? value - floor : 0u;
        if (relative > 64u) relative = 64u;
        uint16_t color = power_color(relative * 255u / 64u);
        pixel_be(row + x * 2u, color);
    }
}

static esp_err_t draw_waterfall(void) {
    unsigned shown = 0;
    const unsigned row_bytes = LCD_ROW_BYTES;
    while (shown < WATER_H) {
        unsigned src = (water_head + shown) % WATER_H;
        unsigned rows = WATER_H - shown;
        if (rows > STRIP_ROWS) rows = STRIP_ROWS;
        if (rows > WATER_H - src) rows = WATER_H - src;
        memcpy(dma_strip, waterfall + src * row_bytes, rows * row_bytes);
        esp_err_t err = write_window(0, WATER_Y + shown, LCD_W, rows, dma_strip,
                                     rows * row_bytes);
        if (err != ESP_OK) return err;
        shown += rows;
    }
    return ESP_OK;
}

static esp_err_t send_init_sequence(void) {
    /* TFT_eSPI Setup210 rotation 3: MY | MV | RGB (no BGR bit). */
    const uint8_t colmod = 0x55, madctl = 0xa0;
    const uint8_t b2[] = {0x0b,0x0b,0x00,0x33,0x33};
    const uint8_t b7 = 0x75, bb = 0x28, c0 = 0x2c, c2 = 0x01, c3 = 0x1f;
    const uint8_t c6 = 0x13, d0a = 0xa7, d0b[] = {0xa4,0xa1}, d6 = 0xa1;
    const uint8_t e0[] = {0xf0,0x05,0x0a,0x06,0x06,0x03,0x2b,0x32,0x43,0x36,0x11,0x10,0x2b,0x32};
    const uint8_t e1[] = {0xf0,0x08,0x0c,0x0b,0x09,0x24,0x2b,0x22,0x43,0x38,0x15,0x16,0x2f,0x37};
    esp_err_t err = command(0x11, NULL, 0); /* Official T-Embed sleep-out. */
    if (err != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(120));
    if ((err = command(0x3a, &colmod, 1)) != ESP_OK) return err;
    if ((err = command(0xb2, b2, sizeof(b2))) != ESP_OK) return err;
    if ((err = command(0xb7, &b7, 1)) != ESP_OK) return err;
    if ((err = command(0xbb, &bb, 1)) != ESP_OK) return err;
    if ((err = command(0xc0, &c0, 1)) != ESP_OK) return err;
    if ((err = command(0xc2, &c2, 1)) != ESP_OK) return err;
    if ((err = command(0xc3, &c3, 1)) != ESP_OK) return err;
    if ((err = command(0xc6, &c6, 1)) != ESP_OK) return err;
    if ((err = command(0xd0, &d0a, 1)) != ESP_OK) return err;
    if ((err = command(0xd0, d0b, sizeof(d0b))) != ESP_OK) return err;
    if ((err = command(0xd6, &d6, 1)) != ESP_OK) return err;
    if ((err = command(0xe0, e0, sizeof(e0))) != ESP_OK) return err;
    if ((err = command(0xe1, e1, sizeof(e1))) != ESP_OK) return err;
    if ((err = command(0x36, &madctl, 1)) != ESP_OK) return err;
    if ((err = command(0x21, NULL, 0)) != ESP_OK) return err; /* T-Embed inversion on. */
    if ((err = command(0x13, NULL, 0)) != ESP_OK) return err;
    err = command(0x29, NULL, 0);
    if (err == ESP_OK) vTaskDelay(pdMS_TO_TICKS(20));
    return err;
}

static bool init_encoder_counter(void) {
    bool unit_enabled = false;
    bool unit_started = false;
    pcnt_unit_config_t unit_config = {
        .high_limit = 30000,
        .low_limit = -30000,
    };
    esp_err_t err = pcnt_new_unit(&unit_config, &encoder_pcnt);
    if (err != ESP_OK) goto failed;

    pcnt_glitch_filter_config_t filter = { .max_glitch_ns = 1000 };
    if ((err = pcnt_unit_set_glitch_filter(encoder_pcnt, &filter)) != ESP_OK) goto failed;

    pcnt_chan_config_t channel_a = {
        .edge_gpio_num = PIN_ENCODER_A,
        .level_gpio_num = PIN_ENCODER_B,
    };
    if ((err = pcnt_new_channel(encoder_pcnt, &channel_a, &encoder_channel_a)) != ESP_OK) goto failed;
    pcnt_chan_config_t channel_b = {
        .edge_gpio_num = PIN_ENCODER_B,
        .level_gpio_num = PIN_ENCODER_A,
    };
    if ((err = pcnt_new_channel(encoder_pcnt, &channel_b, &encoder_channel_b)) != ESP_OK) goto failed;

    /* Both edges, with the opposite phase selecting direction, gives X4
     * quadrature counting and preserves turns while CPU interrupts are masked. */
    if ((err = pcnt_channel_set_edge_action(encoder_channel_a,
                PCNT_CHANNEL_EDGE_ACTION_DECREASE, PCNT_CHANNEL_EDGE_ACTION_INCREASE)) != ESP_OK) goto failed;
    if ((err = pcnt_channel_set_level_action(encoder_channel_a,
                PCNT_CHANNEL_LEVEL_ACTION_KEEP, PCNT_CHANNEL_LEVEL_ACTION_INVERSE)) != ESP_OK) goto failed;
    if ((err = pcnt_channel_set_edge_action(encoder_channel_b,
                PCNT_CHANNEL_EDGE_ACTION_INCREASE, PCNT_CHANNEL_EDGE_ACTION_DECREASE)) != ESP_OK) goto failed;
    if ((err = pcnt_channel_set_level_action(encoder_channel_b,
                PCNT_CHANNEL_LEVEL_ACTION_KEEP, PCNT_CHANNEL_LEVEL_ACTION_INVERSE)) != ESP_OK) goto failed;
    if ((err = pcnt_unit_enable(encoder_pcnt)) != ESP_OK) goto failed;
    unit_enabled = true;
    if ((err = pcnt_unit_clear_count(encoder_pcnt)) != ESP_OK) goto failed;
    if ((err = pcnt_unit_start(encoder_pcnt)) != ESP_OK) goto failed;
    unit_started = true;
    encoder_pcnt_ready = true;
    return true;

failed:
    if (unit_started) (void)pcnt_unit_stop(encoder_pcnt);
    if (unit_enabled) (void)pcnt_unit_disable(encoder_pcnt);
    if (encoder_channel_b) (void)pcnt_del_channel(encoder_channel_b);
    if (encoder_channel_a) (void)pcnt_del_channel(encoder_channel_a);
    if (encoder_pcnt) (void)pcnt_del_unit(encoder_pcnt);
    encoder_channel_a = encoder_channel_b = NULL;
    encoder_pcnt = NULL;
    record_failure();
    return false;
}

static int poll_encoder_detents(void) {
    if (encoder_pcnt_ready) {
        int count = 0;
        if (pcnt_unit_get_count(encoder_pcnt, &count) == ESP_OK &&
            pcnt_unit_clear_count(encoder_pcnt) == ESP_OK) {
            encoder_edges += count;
        } else {
            encoder_pcnt_ready = false;
            record_failure();
        }
    }
    int detents = 0;
    while (encoder_edges >= 2) {
        encoder_edges -= 2;
        detents++;
    }
    while (encoder_edges <= -2) {
        encoder_edges += 2;
        detents--;
    }
    return detents;
}

void t_embed_ui_poll_input(t_embed_input_context_t context, uint32_t hold_ms,
                           t_embed_input_event_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!stats.ready) return;
    int64_t now = esp_timer_get_time();
    bool raw_down = gpio_get_level(PIN_ENCODER_KEY) == 0;
    bool latched = key_latch != 0u;
    if (latched) key_latch = 0u;
    if (!gesture_initialized) {
        t_embed_gesture_init(&gesture, raw_down, now);
        gesture_initialized = true;
    }
    t_embed_gesture_event_t event;
    if (latched && !raw_down && !gesture.raw_down && !gesture.stable_down) {
        /* A full tap completed between polls (e.g. inside a blocking capture):
         * the level machine can no longer see it, so emit the click directly. */
        memset(&event, 0, sizeof(event));
        event.detents = poll_encoder_detents();
        event.press_started = true;
        event.released = true;
        event.short_click = true;
        event.press_context = (uint8_t)context;
        event.pressed_at_us = now - 30000;
    } else {
        t_embed_gesture_update(&gesture, raw_down, poll_encoder_detents(), now,
                               30u, hold_ms, (uint8_t)context, &event);
    }

    out->detents = event.detents;
    out->press_started = event.press_started;
    out->hold = event.hold;
    out->released = event.released;
    out->short_click = event.short_click;
    out->down = event.down;
    out->press_context = (t_embed_input_context_t)event.press_context;
    out->pressed_at_us = event.pressed_at_us;
}

static void apa102_write_byte(uint8_t value) {
    for (uint8_t mask = 0x80u; mask; mask >>= 1) {
        gpio_set_level(PIN_LED_CLOCK, 0);
        gpio_set_level(PIN_LED_DATA, (value & mask) != 0);
        gpio_set_level(PIN_LED_CLOCK, 1);
    }
}

void t_embed_ui_set_microphone_leds(bool enabled, bool muted) {
    if (!mic_leds_ready ||
        (mic_led_state_known && mic_led_enabled == enabled && mic_led_muted == muted)) return;

    for (unsigned i = 0; i < 4u; i++) apa102_write_byte(0);
    for (unsigned i = 0; i < LED_COUNT; i++) {
        apa102_write_byte(enabled ? (uint8_t)(0xe0u | LED_DIM_BRIGHTNESS) : 0xe0u);
        apa102_write_byte(enabled && !muted ? 32u : 0u); /* blue */
        apa102_write_byte(enabled && !muted ? 20u : 0u); /* green */
        apa102_write_byte(enabled && muted ? 48u : 0u); /* red */
    }
    apa102_write_byte(0xffu);
    gpio_set_level(PIN_LED_CLOCK, 0);
    mic_led_enabled = enabled;
    mic_led_muted = muted;
    mic_led_state_known = true;
}

bool t_embed_ui_poll_microphone_mute(void) {
    if (!stats.ready || !mic_screen_drawn) return false;
    t_embed_input_event_t event;
    if (microphone_menu_active) {
        static const char *const items[] = { "HOME", "BACK" };
        t_embed_ui_poll_input(T_EMBED_INPUT_MICROPHONE_MENU, 0u, &event);
        if (microphone_menu_wait_release) {
            if (event.released) microphone_menu_wait_release = false;
            t_embed_ui_render_menu_overlay("USB MICROPHONE", items, 2u,
                                           microphone_menu_selection,
                                           "TURN SELECT PRESS OPEN");
            return false;
        }
        if (event.detents) microphone_menu_selection =
            t_embed_menu_move(microphone_menu_selection, event.detents, 2u);
        t_embed_ui_render_menu_overlay("USB MICROPHONE", items, 2u,
                                       microphone_menu_selection,
                                       "TURN SELECT PRESS OPEN");
        if (event.short_click && event.press_context == T_EMBED_INPUT_MICROPHONE_MENU) {
            if (microphone_menu_selection == 0u) home_requested = true;
            else {
                microphone_menu_active = false;
                mic_screen_drawn = false;
                t_embed_ui_invalidate_overlays();
            }
        }
        return false;
    }

    t_embed_ui_poll_input(T_EMBED_INPUT_MICROPHONE, 800u, &event);
    if (event.hold && event.press_context == T_EMBED_INPUT_MICROPHONE) {
        microphone_menu_active = true;
        microphone_menu_selection = 0;
        microphone_menu_wait_release = true;
        t_embed_gesture_suppress_until_release(&gesture);
        t_embed_ui_invalidate_overlays();
        return false;
    }
    return event.short_click && event.press_context == T_EMBED_INPUT_MICROPHONE;
}

bool t_embed_ui_init(unsigned initial_frequency_mhz) {
    stats = (t_embed_ui_stats_t){0};
    stats.frequency_mhz = initial_frequency_mhz;
    stats.rate_code = rate_code;
    stats.step_mhz = step_mhz;

    waterfall = heap_caps_malloc(WATER_H * LCD_ROW_BYTES,
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!waterfall) waterfall = heap_caps_malloc(WATER_H * LCD_ROW_BYTES,
                                                  MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    dma_strip = heap_caps_malloc(STRIP_ROWS * LCD_ROW_BYTES,
                                  MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    if (!waterfall || !dma_strip) { record_failure(); return false; }
    memset(waterfall, 0, WATER_H * LCD_ROW_BYTES);
    memset(dma_strip, 0, STRIP_ROWS * LCD_ROW_BYTES);

    const uint64_t outputs = (1ull << PIN_LCD_DC) | (1ull << PIN_LCD_RST) |
                             (1ull << PIN_LCD_BL) | (1ull << PIN_POWER_ON) |
                             (1ull << PIN_LED_DATA) | (1ull << PIN_LED_CLOCK);
    gpio_config_t out = { .pin_bit_mask = outputs, .mode = GPIO_MODE_OUTPUT,
                          .pull_up_en = GPIO_PULLUP_DISABLE,
                          .pull_down_en = GPIO_PULLDOWN_DISABLE,
                          .intr_type = GPIO_INTR_DISABLE };
    if (gpio_config(&out) != ESP_OK) { record_failure(); return false; }
    mic_leds_ready = true;
    mic_led_state_known = false;
    t_embed_ui_set_microphone_leds(false, false);
    const uint64_t inputs = (1ull << PIN_ENCODER_A) | (1ull << PIN_ENCODER_B) |
                            (1ull << PIN_ENCODER_KEY);
    gpio_config_t in = { .pin_bit_mask = inputs, .mode = GPIO_MODE_INPUT,
                         .pull_up_en = GPIO_PULLUP_ENABLE,
                         .pull_down_en = GPIO_PULLDOWN_DISABLE,
                         .intr_type = GPIO_INTR_DISABLE };
    if (gpio_config(&in) != ESP_OK) { record_failure(); return false; }
    /* Preserve the display if PCNT is unavailable; init records the error. */
    (void)init_encoder_counter();
    gpio_set_level(PIN_POWER_ON, 1);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(PIN_LCD_BL, 0);
    gpio_set_level(PIN_LCD_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(PIN_LCD_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(20));

    spi_bus_config_t bus = { .mosi_io_num = PIN_LCD_MOSI,
                             .miso_io_num = -1,
                             .sclk_io_num = PIN_LCD_SCLK,
                             .quadwp_io_num = -1,
                             .quadhd_io_num = -1,
                             .max_transfer_sz = STRIP_ROWS * LCD_ROW_BYTES };
    if (spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) {
        record_failure();
        return false;
    }
    spi_device_interface_config_t device = { .clock_speed_hz = LCD_SPI_HZ,
                                              .mode = 0,
                                              .spics_io_num = PIN_LCD_CS,
                                              .queue_size = 1 };
    if (spi_bus_add_device(SPI2_HOST, &device, &lcd) != ESP_OK) {
        record_failure();
        return false;
    }
    if (send_init_sequence() != ESP_OK) { record_failure(); return false; }
    gpio_set_level(PIN_LCD_BL, 1);

    int64_t now = esp_timer_get_time();
    t_embed_gesture_init(&gesture, gpio_get_level(PIN_ENCODER_KEY) == 0, now);
    gesture_initialized = true;
    encoder_edges = 0;
    sdr_menu_active = sdr_span_menu_active = microphone_menu_active = false;
    sdr_base_menu_active = false;
    sdr_menu_wait_release = microphone_menu_wait_release = false;
    home_requested = false;
    frame_flush_suppressed = false;
    threat_init(&hunt);
    hunt_nvs_load_baseline();
    viz_fb = heap_caps_malloc(VIZ_W * VIZ_H * sizeof(uint16_t),
                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!viz_fb) record_failure();
    /* D8: 24 operator actions, ~600 B, PSRAM so the SRAM guard never sees it. */
    ui_audit = heap_caps_malloc(sizeof(ui_audit_entry_t) * UI_AUDIT_DEPTH,
                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ui_audit) {
        memset(ui_audit, 0, sizeof(ui_audit_entry_t) * UI_AUDIT_DEPTH);
    } else {
        record_failure();
    }
    /* Panel shadow for `SHOT?`: what the glass actually shows, not what a
     * document claims it shows. */
    shot_fb = heap_caps_malloc((size_t)LCD_W * LCD_H * 2u,
                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!shot_fb) record_failure();
    hunt_screen = viz_fb ? VIEW_DIAL : VIEW_SPECTRUM;
    /* Latch encoder-key presses so taps inside a blocking capture window are
     * not lost; degrades silently to level polling if the service is taken. */
    if (gpio_install_isr_service(0) == ESP_OK) {
        gpio_set_intr_type(PIN_ENCODER_KEY, GPIO_INTR_NEGEDGE);
        (void)gpio_isr_handler_add(PIN_ENCODER_KEY, hunt_key_isr, NULL);
    }
    t_embed_ui_invalidate_overlays();
    stats.ready = true;
    boot_ms = (uint32_t)(esp_timer_get_time() / 1000);
    next_capture_us = esp_timer_get_time();
    t_embed_ui_view_t initial = { .frequency_mhz = initial_frequency_mhz,
                                  .rate_code = rate_code,
                                  .step_mhz = step_mhz,
                                  .paused = false,
                                  .usb_transport = true };
    t_embed_ui_render_view(&initial);
    return true;
}

static const char *const APP_NAMES[3] = { "ESP-SDR", "USB MICROPHONE", "HERMES" };
static const char *const APP_SUBS[3] = { "2.4GHZ - RING CAPTURE",
                                         "BRIDGE TO HOST - 48KHZ",
                                         "WSS - PUSH TO TALK" };

static void draw_launcher_row(unsigned y, unsigned selection) {
    const unsigned tops[] = { 31u, 73u, 115u };
    unsigned selected = selection % 3u;
    for (unsigned i = 0; i < 3u; i++) {
        unsigned top = tops[i], bottom = top + 36u;
        bool on = i == selected;
        band_scan(y, top, bottom, 8, (int)LCD_W - 8, on ? COLOR_HEADER : COLOR_BG);
        if (on) band_scan(y, top, bottom, 8, 11, COLOR_ACCENT);
        frame_scan(y, top, bottom - 1u, 8, (int)LCD_W - 9, on ? COLOR_ACCENT : COLOR_GRID);
        /* index, name, subtitle — one left edge so the eye scans a column */
        char idx[2] = { (char)('1' + i), '\0' };
        put_text_scanline(18, top + 8u, y, idx, on ? COLOR_ACCENT : COLOR_DIM);
        put_text_scanline(30, top + 8u, y, APP_NAMES[i], on ? COLOR_ACCENT : COLOR_TEXT);
        put_text_scanline(30, top + 21u, y, APP_SUBS[i], COLOR_DIM);
        if (on) put_text_scanline((int)LCD_W - 24, top + 14u, y, ">", COLOR_ACCENT);
    }
}

void t_embed_ui_render_launcher(unsigned selection) {
    if (!stats.ready) return;
    view_valid = false;
    mic_screen_drawn = false;
    for (unsigned y = 0; y < LCD_H; y++) {
        band_scan(y, 0, LCD_H, 0, (int)LCD_W, COLOR_BG);
        band_scan(y, 0, 24u, 0, (int)LCD_W, COLOR_HEADER);
        if (y == 23u) band_scan(y, 23u, 24u, 0, (int)LCD_W, COLOR_GRID);
        put_text_scanline(8, 8, y, "T-EMBED", COLOR_ACCENT);
        put_text_scanline(62, 8, y, "LAUNCHER", COLOR_DIM);
        chip_scan(y, (int)LCD_W - 6 * 5 - 16, 5u, "READY", COLOR_ACCENT);
        draw_launcher_row(y, selection);
        footer_hint_scan(y, "TURN TO SELECT - PRESS TO LAUNCH", HUNT_BUILD_TAG);
        record_ui_result(draw_row(y, line));
    }
}

static void hunt_led_write(uint8_t r, uint8_t g, uint8_t b) {
    for (unsigned i = 0; i < 4u; i++) apa102_write_byte(0);
    for (unsigned i = 0; i < LED_COUNT; i++) {
        apa102_write_byte((uint8_t)(0xe0u | LED_DIM_BRIGHTNESS));
        apa102_write_byte(b);
        apa102_write_byte(g);
        apa102_write_byte(r);
    }
    apa102_write_byte(0xffu);
    gpio_set_level(PIN_LED_CLOCK, 0);
}

/* RGB lamp on the back of the board: the verdict without looking at the glass. */
static void hunt_led_update(uint8_t level, bool on) {
    uint8_t r = 0, g = 0, b = 0;
    if (level >= THREAT_LEVEL_CONCERN) r = on ? 255u : 60u;
    else if (level >= THREAT_LEVEL_WATCH) { r = on ? 180u : 60u; g = on ? 120u : 40u; }
    else g = on ? 90u : 45u;
    hunt_led_write(r, g, b);
}

#ifndef HUNT_BUILD_TAG
#define HUNT_BUILD_TAG "local"
#endif

/* Instrument views: scenes render into viz_fb, which is flushed in strips. */
static const char *const VIEW_NAMES[VIEW_COUNT] = {
    "DIAL", "RADAR", "LADDER", "BLOOM", "SPECTRUM", "TIMELINE", "INFO"
};

#define VIZ_FRAME_GAP_US 100000u

/* viz_fb is host-order; the panel wants big-endian bytes, so swap while copying. */
static esp_err_t viz_flush(const uint16_t *fb) {
    for (unsigned y = 0; y < VIZ_H;) {
        unsigned rows = VIZ_H - y;
        if (rows > STRIP_ROWS) rows = STRIP_ROWS;
        for (unsigned r = 0; r < rows; r++) {
            const uint16_t *src = fb + (y + r) * VIZ_W;
            uint8_t *dst = dma_strip + r * LCD_ROW_BYTES;
            for (unsigned x = 0; x < VIZ_W; x++) {
                dst[2u * x] = (uint8_t)(src[x] >> 8);
                dst[2u * x + 1u] = (uint8_t)src[x];
            }
        }
        esp_err_t err = write_window(0, y, LCD_W, rows, dma_strip, rows * LCD_ROW_BYTES);
        if (err != ESP_OK) return err;
        y += rows;
    }
    return ESP_OK;
}

/* Skips the SPECTRUM view (render_spectrum owns the glass) and the frame when the
 * SDR is about to capture. Renders at most one frame per VIZ_FRAME_GAP_US. */
static void hunt_render_throttled(bool force) {
    (void)force;
    if (!viz_fb || hunt_screen == VIEW_SPECTRUM) return;
    int64_t now = esp_timer_get_time();
    if ((uint32_t)now - hunt_last_draw_us < VIZ_FRAME_GAP_US) return;
    if (t_embed_ui_capture_due(now)) return;
    hunt_last_draw_us = (uint32_t)now;
    if (hunt_screen != viz_drawn_view) {
        memset(viz_fb, 0, VIZ_W * VIZ_H * sizeof(uint16_t));
        viz_drawn_view = hunt_screen;
    }

    unsigned new_n = 0, tracked_n = 0;
    uint8_t verdict = scene_verdict(&hunt, &new_n, &tracked_n);
    uint32_t now_ms = (uint32_t)(now / 1000);
    uint32_t age = data_age_ms();
    uint8_t link = link_state();
    /* Freeze the animation clock when the data stops: a sweeping radar on a dead
     * feed is exactly the lie D3 forbids. */
    static uint32_t anim_ms;
    if (link == SCENE_LINK_LIVE || !anim_ms) anim_ms = now_ms;
    scene_frame_t f = {
        .frequency_khz = stats.frequency_mhz * 1000u,
        .verdict = verdict,
        .baseline_valid = hunt.baseline_valid,
        .new_n = new_n,
        .tracked_n = tracked_n,
        .now_ms = anim_ms,
        .now_s = anim_ms / 1000u,
        .target_idx = hunt_target_idx,
        .age_ms = age,
        .link = link,
    };
    static bool led_pulse;
    led_pulse = !led_pulse;
    hunt_led_update(verdict, led_pulse);

    switch (hunt_screen) {
        case VIEW_DIAL: scene_dial(viz_fb, &hunt, &f); break;
        case VIEW_RADAR: scene_radar(viz_fb, &hunt, &f); break;
        case VIEW_LADDER: scene_ladder(viz_fb, &hunt, &f); break;
        case VIEW_BLOOM: scene_bloom(viz_fb, &hunt, &f); break;
        case VIEW_TIMELINE: scene_timeline(viz_fb, &hunt_log, &f); break;
        case VIEW_INFO: {
            char rows[8][40];
            unsigned used_n = 0;
            for (unsigned i = 0; i < THREAT_TRACKED; i++) used_n += hunt.track[i].used ? 1u : 0u;
            snprintf(rows[0], sizeof(rows[0]), "BUILD %.33s", HUNT_BUILD_TAG);
            snprintf(rows[1], sizeof(rows[1]), "UP %lus  CAPTURES %lu",
                     (unsigned long)(now / 1000000), (unsigned long)hunt.frames);
            snprintf(rows[2], sizeof(rows[2]), "TRACKS %u  FLOOR %d  HEAP %uK", used_n,
                     (int)hunt.floor_code,
                     (unsigned)(heap_caps_get_free_size(MALLOC_CAP_8BIT) / 1024u));
            snprintf(rows[3], sizeof(rows[3]), "BASE %s  FLAGS %u",
                     !hunt.baseline_valid ? "OFF" : hunt_base_auto ? "AUTO" : "SET",
                     hunt_log.n);
            snprintf(rows[4], sizeof(rows[4]), "T-EMBED ESP-SDR");
            snprintf(rows[5], sizeof(rows[5]), "BAND 2196-2806 MHZ  2.4GHZ ONLY");
            snprintf(rows[6], sizeof(rows[6]), "TURN TUNE PRESS VIEW HOLD MENU");
            /* D8: the last operator action, with its sequence number. */
            const ui_audit_entry_t *a = ui_audit_last();
            if (a) snprintf(rows[7], sizeof(rows[7]), "SEQ %04lu %s",
                            (unsigned long)a->seq, a->text);
            else snprintf(rows[7], sizeof(rows[7]), "SEQ ---- NO INPUT YET");
            const char *ptrs[8];
            for (unsigned i = 0; i < 8u; i++) ptrs[i] = rows[i];
            scene_info(viz_fb, (const char *const *)ptrs, 8u);
            break;
        }
        default: return;
    }
    scene_chrome(viz_fb, &f, VIEW_NAMES[hunt_screen], hunt_screen, VIEW_COUNT);
    if (!frame_flush_suppressed) record_ui_result(viz_flush(viz_fb));
    stats.viz_frame_us = (uint32_t)(esp_timer_get_time() - now);
}

/* One press advances the view. Without the framebuffer only SPECTRUM is usable. */
static unsigned next_view(unsigned v) {
    do {
        v = (v + 1u) % VIEW_COUNT;
    } while (!viz_fb && v != VIEW_SPECTRUM);
    return v;
}

/* D8: the knob's view cycle, reachable from the console so a host can reproduce
 * exactly what an operator sees. */
bool t_embed_ui_set_view(const char *name) {
    if (!name || !stats.ready) return false;
    for (unsigned i = 0; i < VIEW_COUNT; i++) {
        const char *want = VIEW_NAMES[i];
        const char *got = name;
        bool same = true;
        while (*want && *got) {
            char a = *want >= 'a' && *want <= 'z' ? (char)(*want - 32) : *want;
            char b = *got >= 'a' && *got <= 'z' ? (char)(*got - 32) : *got;
            if (a != b) { same = false; break; }
            want++; got++;
        }
        if (!same || *want || *got) continue;
        if (!viz_fb && i != VIEW_SPECTRUM) return false;
        hunt_screen = i;
        view_valid = false;
        hunt_changed_seen = ~hunt.changed;
        ui_audit_push(VIEW_NAMES[i]);
        t_embed_ui_invalidate_overlays();
        return true;
    }
    return false;
}

void t_embed_ui_hunt_json(char *out, size_t cap) {
    if (!out || !cap) return;
    int n = snprintf(out, cap,
        "{\"verdict\":\"%s\",\"baseline\":%u,\"concern\":%u,\"watch\":%u,"
        "\"periodic\":%u,\"signals\":[",
        hunt_level_word(hunt.verdict), hunt.baseline_valid, hunt.concern_n,
        hunt.watch_n, hunt.periodic_n);
    for (unsigned i = 0; i < THREAT_TRACKED && n > 0 && (size_t)n < cap; i++) {
        const threat_track_t *t = &hunt.track[i];
        if (!t->used) continue;
        n += snprintf(out + n, cap - (size_t)n,
            "%s{\"khz\":%lu,\"level\":\"%s\",\"duty\":%u,\"reason\":%u,"
            "\"period_cs\":%u,\"new\":%u,\"over_floor\":%d}",
            n > 0 && out[n - 1] == '[' ? "" : ",",
            (unsigned long)t->khz, hunt_level_word(t->level), t->duty_pct,
            t->reason, t->period_cs, (t->reason & THREAT_REASON_NEW) ? 1u : 0u,
            (int)t->code_max - (int)hunt.floor_code);
    }
    if (n > 0 && (size_t)n < cap) n += snprintf(out + n, cap - (size_t)n, "]}");
}

void t_embed_ui_log_json(char *out, size_t cap) {
    if (!out || !cap) return;
    int n = snprintf(out, cap, "{\"events\":[");
    for (unsigned i = 0; i < hunt_log.n && n > 0 && (size_t)n < cap; i++) {
        const threat_log_event_t *e = &hunt_log.ev[i];
        n += snprintf(out + n, cap - (size_t)n,
            "%s{\"t\":%lu,\"khz\":%lu,\"level\":\"%s\",\"reason\":%u}",
            i ? "," : "", (unsigned long)e->t_s, (unsigned long)e->khz,
            hunt_level_word(e->level), e->reason);
    }
    if (n > 0 && (size_t)n < cap) n += snprintf(out + n, cap - (size_t)n, "]}");
}

bool t_embed_ui_baseline_save(void) {
    threat_baseline_save(&hunt);
    hunt_nvs_save_baseline();
    hunt_base_auto = false;
    hunt_changed_seen = ~hunt.changed;
    return hunt.baseline_valid != 0;
}

bool t_embed_ui_baseline_clear(void) {
    threat_baseline_clear(&hunt);
    hunt_nvs_save_baseline();
    hunt_base_suppressed = true;
    hunt_base_auto = false;
    hunt_changed_seen = ~hunt.changed;
    return true;
}

void t_embed_ui_sweep_reset(void) {
    threat_init(&hunt);
    memset(&hunt_log, 0, sizeof(hunt_log));
    memset(hunt_logged_level, 0, sizeof(hunt_logged_level));
    hunt_base_suppressed = false;
    hunt_base_auto = false;
    hunt_nvs_save_baseline();
    hunt_changed_seen = ~hunt.changed;
}

bool t_embed_ui_poll_launcher(unsigned *selection, bool *activate) {
    if (!stats.ready || !selection || !activate) return false;
    *activate = false;
    t_embed_input_event_t event;
    t_embed_ui_poll_input(T_EMBED_INPUT_LAUNCHER, 800u, &event);
    bool changed = event.detents != 0;
    if (changed) *selection = t_embed_menu_move(*selection, event.detents, 3u);
    *activate = event.short_click && event.press_context == T_EMBED_INPUT_LAUNCHER;
    if (*activate) {
        static const char *const apps[3] = { "LAUNCH SDR", "LAUNCH MIC", "LAUNCH HERMES" };
        ui_audit_push(apps[*selection % 3u]);
    }
    return changed;
}

static void draw_microphone_status(bool connected) {
    for (unsigned y = 54u; y < 70u; y++) {
        for (unsigned x = 0; x < LCD_W; x++) pixel_be(line + 2u * x, COLOR_BG);
        put_text_scanline(8, 59, y, connected ? "BRIDGE CONNECTED" : "WAITING FOR BRIDGE",
                          connected ? COLOR_ACCENT : COLOR_DIM);
        record_ui_result(draw_row(y, line));
    }
}

static void draw_microphone_mute(bool muted) {
    for (unsigned y = 75u; y < 85u; y++) {
        for (unsigned x = 0; x < LCD_W; x++) pixel_be(line + 2u * x, COLOR_BG);
        put_text_scanline(8, 77, y, muted ? "MIC MUTED" : "MIC LIVE",
                          muted ? COLOR_MUTE : COLOR_ACCENT);
        record_ui_result(draw_row(y, line));
    }
}

void t_embed_ui_render_microphone(unsigned level, bool bridge_connected, bool muted) {
    if (!stats.ready || microphone_menu_active) return;
    bool first_draw = !mic_screen_drawn;
    if (!mic_screen_drawn) {
        view_valid = false;
        for (unsigned y = 0; y < LCD_H; y++) {
            uint16_t background = y < 25u ? COLOR_HEADER : COLOR_BG;
            for (unsigned x = 0; x < LCD_W; x++) pixel_be(line + 2u * x, background);
            if (y == 24u) {
                for (unsigned x = 0; x < LCD_W; x++) pixel_be(line + 2u * x, COLOR_GRID);
            }
            put_text_scanline(8, 8, y, "USB MIC BRIDGE", COLOR_ACCENT);
            put_text_scanline(8, 35, y, "16 KHZ MONO", COLOR_TEXT);
            put_text_scanline(8, 132, y, "PRESS KNOB TO MUTE", COLOR_DIM);
            put_text_scanline(8, 140, y, "HOLD KNOB FOR MENU", COLOR_DIM);
            record_ui_result(draw_row(y, line));
        }
        mic_screen_drawn = true;
        mic_bridge_connected = !bridge_connected;
    }
    if (bridge_connected != mic_bridge_connected) {
        draw_microphone_status(bridge_connected);
        mic_bridge_connected = bridge_connected;
    }
    if (first_draw || muted != mic_screen_muted) draw_microphone_mute(muted);
    mic_screen_muted = muted;
    t_embed_ui_set_microphone_leds(true, muted);
    unsigned fill = level > 255u ? 255u : level;
    unsigned width = fill * 256u / 255u;
    for (unsigned y = 92u; y < 110u; y++) {
        for (unsigned x = 32u; x < 288u; x++) {
            bool lit = x - 32u < width;
            pixel_be(line + 2u * x, lit ? (fill > 220u ? COLOR_PEAK : COLOR_ACCENT) : COLOR_HEADER);
        }
        record_ui_result(write_window(32u, y, 256u, 1u, line + 64u, 512u));
    }
}

bool t_embed_ui_home_requested(void) {
    return home_requested;
}

static void cycle_step(void) {
    step_mhz = step_mhz == 1u ? 5u : step_mhz == 5u ? 10u : 1u;
}

static void sdr_render_menu(void) {
    if (sdr_span_menu_active) {
        static const char *const spans[] = { "16 MSPS", "40 MSPS", "80 MSPS" };
        t_embed_ui_render_menu_overlay("SELECT SPAN", spans, 3u,
                                       sdr_span_selection, "TURN SELECT PRESS SET");
    } else if (sdr_base_menu_active) {
        static const char *const base[] = { "NEW SWEEP", "SAVE BASELINE",
                                            "CLEAR BASELINE", "NEXT TARGET", "BACK" };
        t_embed_ui_render_menu_overlay("SWEEP", base, 5u,
                                       sdr_base_selection, "TURN SELECT PRESS SET");
    } else {
        static const char *const items[] = { "PAUSE / RESUME", "SPAN", "STEP",
                                             "SWEEP", "HOME", "BACK" };
        t_embed_ui_render_menu_overlay("SDR MENU", items, 6u,
                                       sdr_menu_selection, "TURN SELECT PRESS OPEN");
    }
}

bool t_embed_ui_poll_controls(unsigned *frequency_mhz) {
    if (!stats.ready || !frequency_mhz) return false;
    bool changed = false;
    int64_t now = esp_timer_get_time();
    t_embed_input_event_t event;
    if (sdr_confirm_active) {
        /* D5: a tap cancels, only a full second of intent restarts the device. */
        t_embed_ui_poll_input(T_EMBED_INPUT_SDR_MENU, 1000u, &event);
        if (sdr_confirm_wait_release) {
            if (event.released) sdr_confirm_wait_release = false;
            return false;
        }
        if (event.hold && event.press_context == T_EMBED_INPUT_SDR_MENU) {
            sdr_confirm_active = false;
            sdr_confirm_wait_release = false;
            home_requested = true;
            ui_audit_push("HOME EXEC");
            return true;
        }
        if (event.short_click) {
            sdr_confirm_active = false;
            ui_audit_push("HOME CANCEL");
            /* The confirm panel overwrote the menu without touching its cache. */
            t_embed_ui_invalidate_overlays();
            sdr_render_menu();
            return true;
        }
        unsigned pct = 0;
        if (event.down && event.pressed_at_us > 0) {
            int64_t held = now - event.pressed_at_us;
            if (held > 0) {
                uint32_t p = (uint32_t)(held / 10000);
                pct = p > 100u ? 100u : p;
            }
        }
        uint32_t now_ms = (uint32_t)(now / 1000);
        if (pct != confirm_drawn_pct || (uint32_t)(now_ms - confirm_drawn_ms) >= 100u) {
            confirm_drawn_pct = pct;
            confirm_drawn_ms = now_ms;
            t_embed_ui_render_confirm_overlay("RESTART TO LAUNCHER",
                                              "RADIO STOPS. CAPTURE ENDS.",
                                              "HOLD 1S TO CONFIRM - RELEASE CANCEL",
                                              pct);
        }
        return false;
    }
    if (sdr_menu_active) {
        t_embed_ui_poll_input(T_EMBED_INPUT_SDR_MENU, 0u, &event);
        if (sdr_menu_wait_release) {
            if (event.released) sdr_menu_wait_release = false;
            sdr_render_menu();
            stats.paused = paused;
            stats.frequency_mhz = *frequency_mhz;
            stats.rate_code = rate_code;
            stats.step_mhz = step_mhz;
            return false;
        }
        if (event.detents) {
            if (sdr_span_menu_active)
                sdr_span_selection = t_embed_menu_move(sdr_span_selection,
                                                       event.detents, 3u);
            else if (sdr_base_menu_active)
                sdr_base_selection = t_embed_menu_move(sdr_base_selection,
                                                       event.detents, 5u);
            else
                sdr_menu_selection = t_embed_menu_move(sdr_menu_selection,
                                                       event.detents, 6u);
        }
        sdr_render_menu();
        if (event.short_click && event.press_context == T_EMBED_INPUT_SDR_MENU) {
            if (sdr_span_menu_active) {
                static const unsigned spans[] = { 6u, 1u, 0u };
                rate_code = spans[sdr_span_selection];
                ui_audit_push(rate_code == 6u ? "SPAN 16" : rate_code == 1u ? "SPAN 40" : "SPAN 80");
                sdr_span_menu_active = false;
                changed = true;
            } else if (sdr_base_menu_active) {
                if (sdr_base_selection == 0u) t_embed_ui_sweep_reset();
                else if (sdr_base_selection == 1u) (void)t_embed_ui_baseline_save();
                else if (sdr_base_selection == 2u) (void)t_embed_ui_baseline_clear();
                else if (sdr_base_selection == 3u) {
                    int next = -1;
                    for (int i = hunt_target_idx + 1; i < (int)THREAT_TRACKED; i++)
                        if (hunt.track[i].used) { next = i; break; }
                    hunt_target_idx = next; /* wraps to auto after the last */
                }
                {
                    static const char *const actions[] = { "SWEEP NEW", "BASE SAVE",
                                                           "BASE CLEAR", "TARGET" };
                    if (sdr_base_selection < 4u) ui_audit_push(actions[sdr_base_selection]);
                }
                sdr_base_menu_active = false;
                view_valid = false;
                t_embed_ui_invalidate_overlays();
                changed = true;
            } else if (sdr_menu_selection == 0u) {
                paused = !paused;
                ui_audit_push(paused ? "PAUSE" : "RESUME");
                next_capture_us = now;
                changed = true;
            } else if (sdr_menu_selection == 1u) {
                sdr_span_menu_active = true;
                sdr_span_selection = rate_code == 6u ? 0u : rate_code == 1u ? 1u : 2u;
            } else if (sdr_menu_selection == 2u) {
                cycle_step();
                ui_audit_push("STEP");
                changed = true;
            } else if (sdr_menu_selection == 3u) {
                sdr_base_menu_active = true;
                sdr_base_selection = 0;
            } else if (sdr_menu_selection == 4u) {
                /* D5: home is armed, not executed. The tap that picked it has
                 * already been released, so a fresh press starts the hold. */
                sdr_confirm_active = true;
                sdr_confirm_wait_release = false;
                confirm_drawn_pct = 255u;
                ui_audit_push("HOME ARM");
                t_embed_ui_render_confirm_overlay("RESTART TO LAUNCHER",
                                                  "RADIO STOPS. CAPTURE ENDS.",
                                                  "HOLD 1S TO CONFIRM - RELEASE CANCEL", 0u);
            } else {
                sdr_menu_active = false;
                view_valid = false;
                t_embed_ui_invalidate_overlays();
            }
        }
        stats.paused = paused;
        stats.frequency_mhz = *frequency_mhz;
        stats.rate_code = rate_code;
        stats.step_mhz = step_mhz;
        return changed;
    }

    t_embed_ui_poll_input(T_EMBED_INPUT_SDR, 800u, &event);
    if (event.detents > 0) {
        for (int i = 0; i < event.detents; i++) {
            if (*frequency_mhz < 2483u) {
                unsigned next = *frequency_mhz + step_mhz;
                *frequency_mhz = next > 2483u ? 2483u : next;
                changed = true;
            }
        }
    } else if (event.detents < 0) {
        for (int i = 0; i > event.detents; i--) {
            if (*frequency_mhz > 2400u) {
                unsigned next = *frequency_mhz > 2400u + step_mhz
                                    ? *frequency_mhz - step_mhz : 2400u;
                *frequency_mhz = next;
                changed = true;
            }
        }
    }
    if (event.short_click && event.press_context == T_EMBED_INPUT_SDR) {
        /* one press flips the view: DIAL RADAR LADDER BLOOM SPECTRUM TIMELINE INFO */
        hunt_screen = next_view(hunt_screen);
        ui_audit_push(VIEW_NAMES[hunt_screen]);
        view_valid = false;
        hunt_changed_seen = ~hunt.changed;
        t_embed_ui_invalidate_overlays();
        changed = true;
    }
    if (event.hold && event.press_context == T_EMBED_INPUT_SDR) {
        sdr_menu_active = true;
        sdr_menu_selection = 0;
        sdr_menu_wait_release = true;
        ui_audit_push("MENU OPEN");
        t_embed_gesture_suppress_until_release(&gesture);
        t_embed_ui_invalidate_overlays();
    }
    stats.paused = paused;
    stats.frequency_mhz = *frequency_mhz;
    stats.rate_code = rate_code;
    stats.step_mhz = step_mhz;
    if (sdr_menu_active) sdr_render_menu();
    return changed;
}

bool t_embed_ui_capture_due(int64_t now_us) {
    return stats.ready && !paused && now_us >= next_capture_us;
}

unsigned t_embed_ui_rate_code(void) { return rate_code; }
bool t_embed_ui_paused(void) { return paused; }

void t_embed_ui_note_capture(const ring_result_t *result, unsigned nfft,
                             unsigned frequency_mhz, unsigned selected_rate) {
    if (!result) return;
    /* These counters span bounded capture windows. Saturate instead of
     * wrapping so a long-running receiver still reports forward progress. */
    stats.rf_frames = UINT32_MAX - stats.rf_frames < result->frames
                          ? UINT32_MAX : stats.rf_frames + result->frames;
    stats.ffts = UINT32_MAX - stats.ffts < result->ffts
                     ? UINT32_MAX : stats.ffts + result->ffts;
    stats.capture_us = (uint32_t)result->elapsed_us;
    if (result->late_max > stats.late_max) stats.late_max = result->late_max;
    stats.drops = UINT32_MAX - stats.drops < result->drops
                      ? UINT32_MAX : stats.drops + result->drops;
    stats.nfft = nfft;
    stats.frequency_mhz = frequency_mhz;
    stats.rate_code = selected_rate;
    if (result->status && stats.failures != UINT32_MAX) stats.failures++;
    next_capture_us = esp_timer_get_time() + CAPTURE_GAP_US;
}

void t_embed_ui_render_view(const t_embed_ui_view_t *view) {
    if (!stats.ready || sdr_menu_active || !view) return;
    bool retune = !view_valid || last_view.frequency_mhz != view->frequency_mhz ||
                  last_view.rate_code != view->rate_code;
    bool redraw = retune || !view_valid || last_view.step_mhz != view->step_mhz ||
                  last_view.paused != view->paused;
    stats.paused = view->paused;
    stats.frequency_mhz = view->frequency_mhz;
    stats.rate_code = view->rate_code;
    stats.step_mhz = view->step_mhz;
    if (hunt_screen != VIEW_SPECTRUM) {
        hunt_render_throttled(redraw);
        last_view = *view;
        view_valid = true;
        return;
    }
    /* D2: the header keeps its age field honest even when nothing else redraws. */
    uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
    bool age_tick = (uint32_t)(now_ms - last_header_ms) >= 250u;
    if (!redraw && !age_tick) return;
    if (retune) {
        memset(waterfall, 0, WATER_H * LCD_ROW_BYTES);
        water_head = 0;
        record_ui_result(draw_graph(NULL, 0));
        record_ui_result(draw_waterfall());
        record_ui_result(draw_axis(view));
    }
    record_ui_result(draw_status_bars(view));
    if (redraw) record_ui_result(draw_footer());
    last_header_ms = now_ms;
    last_view = *view;
    view_valid = true;
}

void t_embed_ui_render_spectrum(const uint8_t *bins, unsigned nfft) {
    if (!stats.ready || sdr_menu_active || !bins || nfft < 2u || nfft > RING_SPEC_NFFT_MAX) return;
    uint8_t min_bin = 255u, max_bin = 0u;
    uint32_t checksum = 2166136261u;
    for (unsigned i = 0; i < nfft; i++) {
        if (bins[i] < min_bin) min_bin = bins[i];
        if (bins[i] > max_bin) max_bin = bins[i];
        checksum = (checksum ^ bins[i]) * 16777619u;
    }
    unsigned span_khz = rate_code == 6u ? 16000u : rate_code == 0u ? 80000u : 40000u;
    threat_observe(&hunt, bins, nfft, stats.frequency_mhz * 1000u, span_khz,
                   (uint32_t)(esp_timer_get_time() / 1000));
    /* D2: the heartbeat every view's age field reads from. */
    last_data_ms = (uint32_t)(esp_timer_get_time() / 1000);
    for (unsigned i = 0; i < THREAT_TRACKED; i++) {
        threat_track_t *t = &hunt.track[i];
        if (!t->used) continue;
        if (t->level > hunt_logged_level[i]) {
            if (t->level >= THREAT_LEVEL_WATCH) {
                hunt_log_add(t->khz, t->level, t->reason);
                /* Persistence hook: the 12-event RAM ring dies with the app,
                 * the card does not. */
                if (event_hook)
                    event_hook(t->khz, hunt_level_word(t->level), t->reason,
                               (int)t->code_max - (int)hunt.floor_code);
            }
        }
        hunt_logged_level[i] = t->level;
    }
    /* default baseline: the first ~12 s of observation define "normal" */
    if (!hunt.baseline_valid && !hunt_base_suppressed &&
        hunt.frames >= HUNT_AUTO_BASE_FRAMES) {
        threat_baseline_save(&hunt);
        hunt_nvs_save_baseline();
        hunt_base_auto = true;
        hunt_changed_seen = ~hunt.changed;
    }
    esp_err_t graph_result = ESP_OK, waterfall_result = ESP_OK;
    if (hunt_screen == VIEW_SPECTRUM) {
        make_waterfall_row(bins, nfft,
                           waterfall + water_head * LCD_ROW_BYTES);
        water_head = (water_head + 1u) % WATER_H;
        graph_result = draw_graph(bins, nfft);
        waterfall_result = draw_waterfall();
    }
    record_ui_result(graph_result);
    record_ui_result(waterfall_result);
    stats.bin_min = min_bin;
    stats.bin_max = max_bin;
    stats.bin_checksum = checksum;
    if (graph_result == ESP_OK && waterfall_result == ESP_OK) {
        if (stats.screen_frames != UINT32_MAX) stats.screen_frames++;
        last_frame_us = esp_timer_get_time();
    }
}

void t_embed_ui_get_stats(t_embed_ui_stats_t *out) {
    if (!out) return;
    *out = stats;
    if (last_frame_us) {
        int64_t age = esp_timer_get_time() - last_frame_us;
        out->frame_age_ms = age > 0 ? (uint32_t)(age / 1000) : 0;
    } else {
        out->frame_age_ms = UINT32_MAX;
    }
}
