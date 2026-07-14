// settings.c — スワイプダウン設定パネル (音量のみ)
#include "settings.h"
#include "display.h"
#include "audio.h"
#include "wifi.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>

static const char *TAG = "settings";

static bool s_open          = false;
static int  s_volume        = 70;
static int  s_active_slider = -1;

#define VOLUME_MIN 10   // 0%事故防止の下限

// ── RGB565 色 ──
#define COL_PANEL_BG  0x0829u
#define COL_TITLE_BG  0x0412u
#define COL_WHITE     0xFFFFu
#define COL_DIM       0x39E7u
#define COL_CYAN      0x07FFu
#define COL_RED       0xF800u
#define COL_DIVIDER   0x2104u

// ── レイアウト定数 ──
#define TITLE_H        34
#define CLOSE_X        282
#define CLOSE_Y        4
#define CLOSE_W        32
#define CLOSE_H        26

#define SLIDER_X       22
#define SLIDER_W       276
#define SLIDER_TRACK_H 6
#define SLIDER_THUMB_R 9
#define VOL_LABEL_Y    (TITLE_H + 4)       // 38
#define VOL_SLIDER_CY  (VOL_LABEL_Y + 38)  // 76

// ── NVS ──
#define NVS_NS  "meebo_cfg"
#define NVS_KEY "volume"

static void nvs_load(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    uint8_t val;
    if (nvs_get_u8(h, NVS_KEY, &val) == ESP_OK) s_volume = val;
    nvs_close(h);
    if (s_volume < VOLUME_MIN) s_volume = VOLUME_MIN;
    if (s_volume > 100)        s_volume = 100;
}

static void nvs_save(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, NVS_KEY, (uint8_t)s_volume);
    nvs_commit(h);
    nvs_close(h);
}

// ── 描画ヘルパー ──

static void draw_label(spi_device_handle_t spi, int x, int y,
                       const char *str, uint16_t fg, uint16_t bg)
{
    display_draw_string_utf8_scaled(spi, x, y, str, 2, fg, bg);
}

static void draw_volume_slider(spi_device_handle_t spi, int pct)
{
    // ラベル行
    display_fill_rect(spi, 0, VOL_LABEL_Y, 320, 16, COL_PANEL_BG);
    draw_label(spi, 10, VOL_LABEL_Y,
               "\xe9\x9f\xb3\xe9\x87\x8f",  // "音量"
               COL_WHITE, COL_PANEL_BG);
    char buf[8];
    snprintf(buf, sizeof(buf), "%d%%", pct);
    display_fill_rect(spi, 256, VOL_LABEL_Y, 64, 16, COL_PANEL_BG);
    draw_label(spi, 256, VOL_LABEL_Y, buf, COL_CYAN, COL_PANEL_BG);

    // スライダー帯 + サムの上下を含む全範囲を一度消去
    // サムの底辺は VOL_SLIDER_CY + SLIDER_THUMB_R = 85 なので余裕を持って +4
    int clear_y = VOL_LABEL_Y + 16;
    int clear_h = (VOL_SLIDER_CY + SLIDER_THUMB_R + 4) - clear_y;
    display_fill_rect(spi, 0, clear_y, 320, clear_h, COL_PANEL_BG);

    int track_y = VOL_SLIDER_CY - SLIDER_TRACK_H / 2;
    display_fill_rect(spi, SLIDER_X, track_y, SLIDER_W, SLIDER_TRACK_H, COL_DIM);
    int fill_w = SLIDER_W * pct / 100;
    if (fill_w > 0)
        display_fill_rect(spi, SLIDER_X, track_y, fill_w, SLIDER_TRACK_H, COL_CYAN);
    int thumb_x = SLIDER_X + fill_w;
    if (thumb_x < SLIDER_X + SLIDER_THUMB_R) thumb_x = SLIDER_X + SLIDER_THUMB_R;
    if (thumb_x > SLIDER_X + SLIDER_W)       thumb_x = SLIDER_X + SLIDER_W;
    display_fill_circle(spi, thumb_x, VOL_SLIDER_CY, SLIDER_THUMB_R, COL_WHITE);
}

static void draw_panel(spi_device_handle_t spi)
{
    display_fill_rect(spi, 0, 0, 320, TITLE_H, COL_TITLE_BG);
    display_fill_rect(spi, CLOSE_X, CLOSE_Y, CLOSE_W, CLOSE_H, COL_RED);
    draw_label(spi, CLOSE_X + 8, 9, "X", COL_WHITE, COL_RED);
    draw_label(spi, 144, 9, "\xe8\xa8\xad\xe5\xae\x9a", COL_WHITE, COL_TITLE_BG);
    display_fill_rect(spi, 0, TITLE_H, 320, 2, COL_DIVIDER);
    display_fill_rect(spi, 0, TITLE_H + 2, 320, 240 - (TITLE_H + 2), COL_PANEL_BG);
    draw_volume_slider(spi, s_volume);
}

// ── 公開 API ──

void settings_init(void)
{
    nvs_load();
    audio_set_volume(s_volume);
    ESP_LOGI(TAG, "init: volume=%d", s_volume);
}

bool settings_is_open(void) { return s_open; }

void settings_open(spi_device_handle_t spi)
{
    s_open          = true;
    s_active_slider = -1;
    draw_panel(spi);
}

void settings_close(spi_device_handle_t spi)
{
    s_open          = false;
    s_active_slider = -1;
    nvs_save();
    display_draw_face_full(spi, 100);
    display_draw_db_gauge(spi, 0);
    display_draw_wifi_icon(spi, wifi_is_connected() ? 2 : 0, 0);
    ESP_LOGI(TAG, "closed: volume=%d saved", s_volume);
}

static int touch_to_pct(int tx)
{
    int rel = tx - SLIDER_X;
    if (rel < 0)        rel = 0;
    if (rel > SLIDER_W) rel = SLIDER_W;
    return rel * 100 / SLIDER_W;
}

void settings_handle_touch(spi_device_handle_t spi, int tx, int ty,
                           bool touched, bool was_touched)
{
    if (!s_open) return;

    if (touched && !was_touched) {
        if (tx >= CLOSE_X && tx <= CLOSE_X + CLOSE_W && ty >= CLOSE_Y && ty <= TITLE_H) {
            settings_close(spi);
            return;
        }
        if (ty >= VOL_SLIDER_CY - 18 && ty <= VOL_SLIDER_CY + 18) {
            s_active_slider = 0;
        }
    }

    if (touched && s_active_slider == 0) {
        int new_vol = touch_to_pct(tx);
        if (new_vol < VOLUME_MIN) new_vol = VOLUME_MIN;
        if (new_vol != s_volume) {
            s_volume = new_vol;
            audio_set_volume(s_volume);
            draw_volume_slider(spi, s_volume);
        }
    }

    if (!touched && was_touched) {
        s_active_slider = -1;
    }
}
