// settings.c — スワイプダウン設定パネル
#include "settings.h"
#include "display.h"
#include "audio.h"
#include "wifi.h"
#include "board.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>
#include <stdio.h>

static const char *TAG = "settings";

// ── 設定値 ──
static int  s_brightness = 80;
static int  s_volume     = 70;
static bool s_open       = false;

// スライダー操作中 (0=明るさ, 1=音量, -1=なし)
static int  s_active_slider = -1;

// ── RGB565 色 ──
#define COL_PANEL_BG    0x0829u  // ダークネイビー
#define COL_TITLE_BG    0x0412u  // さらに暗いネイビー
#define COL_WHITE       0xFFFFu
#define COL_GRAY        0x7BEFu
#define COL_DIM         0x39E7u  // 暗めグレー
#define COL_CYAN        0x07FFu  // シアン (スライダー塗り)
#define COL_RED         0xF800u  // 赤 (×ボタン)
#define COL_BTN         0x1C92u  // ボタン背景
#define COL_BTN_ACTIVE  0x0539u  // ボタン押下
#define COL_DIVIDER     0x2104u  // 区切り線

// ── レイアウト定数 ──
#define TITLE_H     34
#define SEC_BRIGHT_Y  TITLE_H
#define SEC_BRIGHT_H  60
#define SEC_VOL_Y    (SEC_BRIGHT_Y + SEC_BRIGHT_H + 2)
#define SEC_VOL_H    60
#define SEC_WIFI_Y   (SEC_VOL_Y + SEC_VOL_H + 2)
#define SEC_WIFI_H   (240 - SEC_WIFI_Y)

#define SLIDER_X     22
#define SLIDER_W     276
#define SLIDER_TRACK_H 6
#define SLIDER_THUMB_R 9

// 明るさスライダー中心 Y
#define BRIGHT_SLIDER_CY  (SEC_BRIGHT_Y + 38)
// 音量スライダー中心 Y
#define VOL_SLIDER_CY     (SEC_VOL_Y + 38)

// WiFiボタン
#define BTN_H      32
#define BTN1_X     10
#define BTN1_W     140
#define BTN2_X     165
#define BTN2_W     140
#define BTN_Y      (SEC_WIFI_Y + 44)
#define BTN_RECON_Y (BTN_Y + BTN_H + 8)
#define BTN_RECON_W 290

// 閉じるボタン
#define CLOSE_X    292
#define CLOSE_Y    7

// ── NVS ──
#define NVS_NS "meebo_cfg"

static void nvs_load(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    uint8_t val;
    if (nvs_get_u8(h, "brightness", &val) == ESP_OK) s_brightness = val;
    if (nvs_get_u8(h, "volume",     &val) == ESP_OK) s_volume     = val;
    nvs_close(h);
}

static void nvs_save(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "brightness", (uint8_t)s_brightness);
    nvs_set_u8(h, "volume",     (uint8_t)s_volume);
    nvs_commit(h);
    nvs_close(h);
}

// ── 描画ヘルパー ──

static void draw_label(spi_device_handle_t spi, int x, int y,
                       const char *str, uint16_t fg, uint16_t bg)
{
    display_draw_string_utf8_scaled(spi, x, y, str, 2, fg, bg);
}

static void draw_small(spi_device_handle_t spi, int x, int y,
                       const char *str, uint16_t fg, uint16_t bg)
{
    display_draw_string_utf8_scaled(spi, x, y, str, 1, fg, bg);
}

// スライダーを描画する (区画背景ごと再描画)
static void draw_slider(spi_device_handle_t spi, int cy, int pct,
                        uint16_t sec_bg, const char *label, const char *pct_label)
{
    int sec_y = cy - 38;
    // ラベル行 (左: テキスト, 右: 数値%)
    display_fill_rect(spi, 0, sec_y, 320, 16, sec_bg);
    draw_label(spi, 10, sec_y, label, COL_WHITE, sec_bg);
    // 数値を右寄せ: 3桁+% = 4文字 × 16px = 64px
    display_fill_rect(spi, 256, sec_y, 64, 16, sec_bg);
    draw_label(spi, 256, sec_y, pct_label, COL_CYAN, sec_bg);

    // スライダー帯エリアをクリア
    display_fill_rect(spi, 0, sec_y + 16, 320, 24, sec_bg);

    // トラック背景 (グレー)
    int track_y = cy - SLIDER_TRACK_H / 2;
    display_fill_rect(spi, SLIDER_X, track_y, SLIDER_W, SLIDER_TRACK_H, COL_DIM);

    // 塗り (シアン)
    int fill_w = SLIDER_W * pct / 100;
    if (fill_w > 0)
        display_fill_rect(spi, SLIDER_X, track_y, fill_w, SLIDER_TRACK_H, COL_CYAN);

    // サムネイル円
    int thumb_x = SLIDER_X + fill_w;
    if (thumb_x < SLIDER_X + SLIDER_THUMB_R) thumb_x = SLIDER_X + SLIDER_THUMB_R;
    if (thumb_x > SLIDER_X + SLIDER_W) thumb_x = SLIDER_X + SLIDER_W;
    display_fill_circle(spi, thumb_x, cy, SLIDER_THUMB_R, COL_WHITE);
}

// ボタン一つ描画
static void draw_button(spi_device_handle_t spi, int x, int y, int w, int h,
                        const char *label, uint16_t bg)
{
    display_fill_rect(spi, x, y, w, h, bg);
    // 枠 (1px border)
    display_fill_rect(spi, x,       y,       w, 1, COL_GRAY);
    display_fill_rect(spi, x,       y+h-1,   w, 1, COL_GRAY);
    display_fill_rect(spi, x,       y,       1, h, COL_GRAY);
    display_fill_rect(spi, x+w-1,   y,       1, h, COL_GRAY);
    // テキスト中央配置 (ASCII 8px/char × strlen)
    int txt_w = (int)strlen(label) * 8;
    int tx = x + (w - txt_w) / 2;
    int ty = y + (h - 8) / 2;
    draw_small(spi, tx, ty, label, COL_WHITE, bg);
}

// パネル全体を描画
static void draw_panel(spi_device_handle_t spi)
{
    // タイトルバー
    display_fill_rect(spi, 0, 0, 320, TITLE_H, COL_TITLE_BG);
    draw_label(spi, 10, 9, "\xe8\xa8\xad\xe5\xae\x9a", COL_WHITE, COL_TITLE_BG); // "設定"
    // 閉じる "X" ボタン (赤)
    display_fill_rect(spi, 282, 4, 32, 26, COL_RED);
    draw_label(spi, 290, 9, "X", COL_WHITE, COL_RED);

    // 区切り線
    display_fill_rect(spi, 0, TITLE_H, 320, 2, COL_DIVIDER);

    // 明るさセクション背景
    display_fill_rect(spi, 0, SEC_BRIGHT_Y + 2, 320, SEC_BRIGHT_H, COL_PANEL_BG);
    {
        char pct_s[8];
        snprintf(pct_s, sizeof(pct_s), "%d%%", s_brightness);
        draw_slider(spi, BRIGHT_SLIDER_CY,
                    s_brightness, COL_PANEL_BG,
                    "\xe6\x98\x8e\xe3\x82\x8b\xe3\x81\x95", // "明るさ"
                    pct_s);
    }

    // 区切り線
    display_fill_rect(spi, 0, SEC_VOL_Y, 320, 2, COL_DIVIDER);

    // 音量セクション背景
    display_fill_rect(spi, 0, SEC_VOL_Y + 2, 320, SEC_VOL_H, COL_PANEL_BG);
    {
        char pct_s[8];
        snprintf(pct_s, sizeof(pct_s), "%d%%", s_volume);
        draw_slider(spi, VOL_SLIDER_CY,
                    s_volume, COL_PANEL_BG,
                    "\xe9\x9f\xb3\xe9\x87\x8f", // "音量"
                    pct_s);
    }

    // 区切り線
    display_fill_rect(spi, 0, SEC_WIFI_Y, 320, 2, COL_DIVIDER);

    // WiFiセクション背景
    display_fill_rect(spi, 0, SEC_WIFI_Y + 2, 320, SEC_WIFI_H - 2, COL_PANEL_BG);
    draw_label(spi, 10, SEC_WIFI_Y + 6, "WiFi", COL_WHITE, COL_PANEL_BG);

    // 現在のSSID表示
    char status[64];
    if (wifi_is_connected()) {
        snprintf(status, sizeof(status), "\xe6\x8e\xa5\xe7\xb6\x9a: %s", wifi_get_ssid());
        // "接続: SSID"
    } else {
        snprintf(status, sizeof(status), "\xe3\x82\xaa\xe3\x83\x95\xe3\x83\xa9\xe3\x82\xa4\xe3\x83\xb3");
        // "オフライン"
    }
    display_fill_rect(spi, 0, SEC_WIFI_Y + 24, 320, 16, COL_PANEL_BG);
    draw_small(spi, 10, SEC_WIFI_Y + 24, status, COL_GRAY, COL_PANEL_BG);

    // AP1 / AP2 ボタン
    draw_button(spi, BTN1_X, BTN_Y, BTN1_W, BTN_H, "AP1", COL_BTN);
    draw_button(spi, BTN2_X, BTN_Y, BTN2_W, BTN_H, "AP2", COL_BTN);

    // 再接続ボタン
    draw_button(spi, BTN1_X, BTN_RECON_Y, BTN_RECON_W, BTN_H,
                "\xe5\x86\x8d\xe6\x8e\xa5\xe7\xb6\x9a", // "再接続"
                COL_BTN);
}

// ── 公開 API ──

void settings_init(spi_device_handle_t spi)
{
    nvs_load();
    audio_set_volume(s_volume);
    display_set_brightness(spi, s_brightness);
    ESP_LOGI(TAG, "init: brightness=%d volume=%d", s_brightness, s_volume);
}

bool settings_is_open(void) { return s_open; }

void settings_open(spi_device_handle_t spi)
{
    s_open = true;
    s_active_slider = -1;
    draw_panel(spi);
}

void settings_close(spi_device_handle_t spi)
{
    s_open = false;
    s_active_slider = -1;
    nvs_save();
    // 顔画面を全体再描画
    display_draw_face_full(spi, 100);
    display_draw_db_gauge(spi, 0);
}

int settings_get_brightness(void) { return s_brightness; }
int settings_get_volume(void)     { return s_volume; }

// タッチ座標をスライダー値 (0-100) に変換
static int touch_to_pct(int tx)
{
    int rel = tx - SLIDER_X;
    if (rel < 0) rel = 0;
    if (rel > SLIDER_W) rel = SLIDER_W;
    return rel * 100 / SLIDER_W;
}

void settings_handle_touch(spi_device_handle_t spi, int tx, int ty,
                           bool touched, bool was_touched)
{
    if (!s_open) return;

    // タッチ開始 (前フレームは未タッチ → 今フレームはタッチ)
    if (touched && !was_touched) {
        // 閉じるボタン
        if (tx >= 282 && ty >= 4 && ty <= TITLE_H) {
            settings_close(spi);
            return;
        }
        // 明るさスライダー
        if (ty >= BRIGHT_SLIDER_CY - 18 && ty <= BRIGHT_SLIDER_CY + 18) {
            s_active_slider = 0;
        }
        // 音量スライダー
        else if (ty >= VOL_SLIDER_CY - 18 && ty <= VOL_SLIDER_CY + 18) {
            s_active_slider = 1;
        }
        // AP1ボタン
        else if (tx >= BTN1_X && tx <= BTN1_X + BTN1_W &&
                 ty >= BTN_Y && ty <= BTN_Y + BTN_H) {
            draw_button(spi, BTN1_X, BTN_Y, BTN1_W, BTN_H, "AP1", COL_BTN_ACTIVE);
            wifi_reconnect_force(1);
            vTaskDelay(pdMS_TO_TICKS(150));
            draw_button(spi, BTN1_X, BTN_Y, BTN1_W, BTN_H, "AP1", COL_BTN);
            // SSID表示更新
            display_fill_rect(spi, 0, SEC_WIFI_Y + 24, 320, 16, COL_PANEL_BG);
            draw_small(spi, 10, SEC_WIFI_Y + 24,
                       "\xe6\x8e\xa5\xe7\xb6\x9a\xe4\xb8\xad...", // "接続中..."
                       COL_GRAY, COL_PANEL_BG);
            return;
        }
        // AP2ボタン
        else if (tx >= BTN2_X && tx <= BTN2_X + BTN2_W &&
                 ty >= BTN_Y && ty <= BTN_Y + BTN_H) {
            draw_button(spi, BTN2_X, BTN_Y, BTN2_W, BTN_H, "AP2", COL_BTN_ACTIVE);
            wifi_reconnect_force(2);
            vTaskDelay(pdMS_TO_TICKS(150));
            draw_button(spi, BTN2_X, BTN_Y, BTN2_W, BTN_H, "AP2", COL_BTN);
            display_fill_rect(spi, 0, SEC_WIFI_Y + 24, 320, 16, COL_PANEL_BG);
            draw_small(spi, 10, SEC_WIFI_Y + 24,
                       "\xe6\x8e\xa5\xe7\xb6\x9a\xe4\xb8\xad...",
                       COL_GRAY, COL_PANEL_BG);
            return;
        }
        // 再接続ボタン
        else if (tx >= BTN1_X && tx <= BTN1_X + BTN_RECON_W &&
                 ty >= BTN_RECON_Y && ty <= BTN_RECON_Y + BTN_H) {
            draw_button(spi, BTN1_X, BTN_RECON_Y, BTN_RECON_W, BTN_H,
                        "\xe5\x86\x8d\xe6\x8e\xa5\xe7\xb6\x9a",
                        COL_BTN_ACTIVE);
            wifi_reconnect_force(1);
            vTaskDelay(pdMS_TO_TICKS(150));
            draw_button(spi, BTN1_X, BTN_RECON_Y, BTN_RECON_W, BTN_H,
                        "\xe5\x86\x8d\xe6\x8e\xa5\xe7\xb6\x9a",
                        COL_BTN);
            display_fill_rect(spi, 0, SEC_WIFI_Y + 24, 320, 16, COL_PANEL_BG);
            draw_small(spi, 10, SEC_WIFI_Y + 24,
                       "\xe6\x8e\xa5\xe7\xb6\x9a\xe4\xb8\xad...",
                       COL_GRAY, COL_PANEL_BG);
            return;
        }
    }

    // ドラッグ中 (スライダー操作)
    if (touched && s_active_slider >= 0) {
        int new_pct = touch_to_pct(tx);
        if (s_active_slider == 0 && new_pct != s_brightness) {
            s_brightness = new_pct;
            display_set_brightness(spi, s_brightness);
            char pct_s[8];
            snprintf(pct_s, sizeof(pct_s), "%d%%", s_brightness);
            draw_slider(spi, BRIGHT_SLIDER_CY, s_brightness, COL_PANEL_BG,
                        "\xe6\x98\x8e\xe3\x82\x8b\xe3\x81\x95", pct_s);
        } else if (s_active_slider == 1 && new_pct != s_volume) {
            s_volume = new_pct;
            audio_set_volume(s_volume);
            char pct_s[8];
            snprintf(pct_s, sizeof(pct_s), "%d%%", s_volume);
            draw_slider(spi, VOL_SLIDER_CY, s_volume, COL_PANEL_BG,
                        "\xe9\x9f\xb3\xe9\x87\x8f", pct_s);
        }
    }

    // タッチ終了
    if (!touched && was_touched && s_active_slider >= 0) {
        s_active_slider = -1;
        nvs_save();
    }
}
