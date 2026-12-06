// settings.c — スワイプダウン設定パネル (音量 / 自動会話 / 顔登録)
#include "settings.h"
#include "meebo_config.h"
#include "display.h"
#include "board.h"
#include "audio.h"
#include "wifi.h"
#include "realtime.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <time.h>

static const char *TAG = "settings";

static bool s_open          = false;
static int  s_volume        = 70;
static bool s_handsfree     = (DEFAULT_HANDSFREE_ENABLED != 0);
static bool s_sleeping      = false;
static bool s_poweroff_req  = false;
static int  s_active_slider = -1;

#define VOLUME_MIN 10   // 0%事故防止の下限

// ── RGB565 色 ──
#define COL_PANEL_BG  0x0829u
#define COL_TITLE_BG  0x0412u
#define COL_WHITE     0xFFFFu
#define COL_DIM       0x39E7u
#define COL_CYAN      0x07FFu
#define COL_GREEN     0x05E0u
#define COL_BLUE      0x1B9Fu
#define COL_PURPLE    0x781Fu
#define COL_RED       0xF800u
#define COL_DIVIDER   0x2104u

// ── レイアウト定数 (4ボタンがすっきり収まる配置) ──
#define TITLE_H        30
#define CLOSE_X        284
#define CLOSE_Y        3
#define CLOSE_W        32
#define CLOSE_H        24

#define SLIDER_X       22
#define SLIDER_W       276
#define SLIDER_TRACK_H 6
#define SLIDER_THUMB_R 8
#define VOL_LABEL_Y    (TITLE_H + 5)       // 35
#define VOL_SLIDER_CY  (VOL_LABEL_Y + 26)  // 61

// ボタン行1: 自動会話 (ハンズフリー VAD) ON/OFF
#define HF_BTN_X       18
#define HF_BTN_Y       80
#define HF_BTN_W       284
#define HF_BTN_H       34

// ボタン行2: おやすみモード ON/OFF (在宅勤務など声に反応しないモード)
#define SLEEP_BTN_X    18
#define SLEEP_BTN_Y    119
#define SLEEP_BTN_W    284
#define SLEEP_BTN_H    34

// ボタン行3: 顔登録
#define FACE_BTN_X     18
#define FACE_BTN_Y     158
#define FACE_BTN_W     284
#define FACE_BTN_H     34

// ボタン行4左: 接続モード切替 (自動 / おでかけWSSテスト)
#define NET_BTN_X      18
#define NET_BTN_Y      197
#define NET_BTN_W      136
#define NET_BTN_H      34

// ボタン行4右: 電源OFF (「おやすみ〜」眠そう演出つきシャットダウン)
#define PWR_BTN_X      166
#define PWR_BTN_Y      197
#define PWR_BTN_W      136
#define PWR_BTN_H      34

// ── NVS ──
#define NVS_NS     "meebo_cfg"
#define NVS_KEY    "volume"
#define NVS_KEY_HF "handsfree"

static void nvs_load(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    uint8_t val;
    if (nvs_get_u8(h, NVS_KEY, &val) == ESP_OK) s_volume = val;
    if (nvs_get_u8(h, NVS_KEY_HF, &val) == ESP_OK) s_handsfree = (val != 0);
    nvs_close(h);
    if (s_volume < VOLUME_MIN) s_volume = VOLUME_MIN;
    if (s_volume > 100)        s_volume = 100;
}

static void nvs_save(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, NVS_KEY, (uint8_t)s_volume);
    nvs_set_u8(h, NVS_KEY_HF, s_handsfree ? 1 : 0);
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
    display_fill_rect(spi, 0, VOL_LABEL_Y, 320, 16, COL_PANEL_BG);
    draw_label(spi, 10, VOL_LABEL_Y, "音量", COL_WHITE, COL_PANEL_BG);
    char buf[8];
    snprintf(buf, sizeof(buf), "%d%%", pct);
    display_fill_rect(spi, 256, VOL_LABEL_Y, 64, 16, COL_PANEL_BG);
    draw_label(spi, 256, VOL_LABEL_Y, buf, COL_CYAN, COL_PANEL_BG);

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

static void draw_handsfree_btn(spi_device_handle_t spi)
{
    uint16_t bg = s_handsfree ? COL_GREEN : COL_DIM;
    display_fill_rect(spi, HF_BTN_X, HF_BTN_Y, HF_BTN_W, HF_BTN_H, bg);
    const char *label = s_handsfree ? "自動会話: ON" : "自動会話: OFF";
    draw_label(spi, HF_BTN_X + 36, HF_BTN_Y + 9, label, COL_WHITE, bg);
}

static void draw_sleep_btn(spi_device_handle_t spi)
{
    uint16_t bg = s_sleeping ? COL_PURPLE : COL_DIM;
    display_fill_rect(spi, SLEEP_BTN_X, SLEEP_BTN_Y, SLEEP_BTN_W, SLEEP_BTN_H, bg);
    const char *label = s_sleeping ? "おやすみ: ON" : "おやすみ: OFF";
    draw_label(spi, SLEEP_BTN_X + 36, SLEEP_BTN_Y + 9, label, COL_WHITE, bg);
}

static void draw_face_reg_btn(spi_device_handle_t spi)
{
    display_fill_rect(spi, FACE_BTN_X, FACE_BTN_Y, FACE_BTN_W, FACE_BTN_H, COL_BLUE);
    draw_label(spi, FACE_BTN_X + 68, FACE_BTN_Y + 9, "顔を登録する", COL_WHITE, COL_BLUE);
}

static void draw_net_mode_btn(spi_device_handle_t spi)
{
    bool force = realtime_get_force_remote();
    bool has_r = realtime_has_remote_url();
    uint16_t bg = force ? 0x9813u : COL_DIM;
    display_fill_rect(spi, NET_BTN_X, NET_BTN_Y, NET_BTN_W, NET_BTN_H, bg);
    const char *label = force ? "WSS:ON" : (has_r ? "WSS:AUTO" : "WSS:N/A");
    draw_label(spi, NET_BTN_X + 6, NET_BTN_Y + 9, label, COL_WHITE, bg);
}

static void draw_poweroff_btn(spi_device_handle_t spi)
{
    display_fill_rect(spi, PWR_BTN_X, PWR_BTN_Y, PWR_BTN_W, PWR_BTN_H, 0xB800u);
    draw_label(spi, PWR_BTN_X + 18, PWR_BTN_Y + 9, "電源OFF", COL_WHITE, 0xB800u);
}

static void draw_panel(spi_device_handle_t spi)
{
    display_fill_rect(spi, 0, 0, 320, TITLE_H, COL_TITLE_BG);
    display_fill_rect(spi, CLOSE_X, CLOSE_Y, CLOSE_W, CLOSE_H, COL_RED);
    draw_label(spi, CLOSE_X + 8, 7, "X", COL_WHITE, COL_RED);
    draw_label(spi, 128, 7, "設定", COL_WHITE, COL_TITLE_BG);
    display_fill_rect(spi, 0, TITLE_H, 320, 2, COL_DIVIDER);
    display_fill_rect(spi, 0, TITLE_H + 2, 320, 240 - (TITLE_H + 2), COL_PANEL_BG);
    draw_volume_slider(spi, s_volume);
    draw_handsfree_btn(spi);
    draw_sleep_btn(spi);
    draw_face_reg_btn(spi);
    draw_net_mode_btn(spi);
    draw_poweroff_btn(spi);
}

// ── 公開 API ──

void settings_init(void)
{
    nvs_load();
    audio_set_volume(s_volume);
    ESP_LOGI(TAG, "init: volume=%d handsfree=%d", s_volume, s_handsfree);
}

bool settings_is_open(void) { return s_open; }
bool settings_get_handsfree(void) { return s_handsfree; }
bool settings_get_sleep(void) { return s_sleeping; }

void settings_set_sleep(bool sleeping)
{
    if (s_sleeping != sleeping) {
        s_sleeping = sleeping;
        realtime_send_sleep_state(s_sleeping);
        ESP_LOGI(TAG, "Sleep mode -> %d", s_sleeping);
    }
}

bool settings_consume_poweroff_request(void)
{
    if (!s_poweroff_req) return false;
    s_poweroff_req = false;
    return true;
}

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
    {
        time_t now = 0;
        time(&now);
        struct tm tm_now;
        localtime_r(&now, &tm_now);
        display_draw_clock(spi, tm_now.tm_mon + 1, tm_now.tm_mday, tm_now.tm_wday,
                           tm_now.tm_hour, tm_now.tm_min, now > 1700000000);
    }
    display_draw_server_icon(spi, realtime_get_conn_mode());
    display_draw_wifi_icon(spi, wifi_is_connected() ? 2 : 0, 0);
    board_battery_t bat;
    if (board_read_battery(&bat)) {
        display_draw_battery_icon(spi, bat.pct, bat.charging, bat.vbus_present, bat.battery_present);
    }
    ESP_LOGI(TAG, "closed: volume=%d handsfree=%d saved", s_volume, s_handsfree);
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
        // 閉じるボタン
        if (tx >= CLOSE_X && tx <= CLOSE_X + CLOSE_W && ty >= CLOSE_Y && ty <= TITLE_H) {
            settings_close(spi);
            return;
        }
        // 音量スライダー
        if (ty >= VOL_SLIDER_CY - 18 && ty <= VOL_SLIDER_CY + 18) {
            s_active_slider = 0;
        }
        // 自動会話 ON/OFF トグル
        else if (tx >= HF_BTN_X && tx <= HF_BTN_X + HF_BTN_W &&
                 ty >= HF_BTN_Y && ty <= HF_BTN_Y + HF_BTN_H) {
            s_handsfree = !s_handsfree;
            draw_handsfree_btn(spi);
            nvs_save();
            ESP_LOGI(TAG, "Handsfree toggled -> %d", s_handsfree);
        }
        // おやすみモード ON/OFF トグル
        else if (tx >= SLEEP_BTN_X && tx <= SLEEP_BTN_X + SLEEP_BTN_W &&
                 ty >= SLEEP_BTN_Y && ty <= SLEEP_BTN_Y + SLEEP_BTN_H) {
            s_sleeping = !s_sleeping;
            draw_sleep_btn(spi);
            realtime_send_sleep_state(s_sleeping);
            ESP_LOGI(TAG, "Sleep mode toggled -> %d", s_sleeping);
        }
        // 顔登録ボタン
        else if (tx >= FACE_BTN_X && tx <= FACE_BTN_X + FACE_BTN_W &&
                 ty >= FACE_BTN_Y && ty <= FACE_BTN_Y + FACE_BTN_H) {
            ESP_LOGI(TAG, "Face registration button pressed!");
            settings_close(spi);
            display_draw_balloon(spi, "かおをおぼえるよ!");
            realtime_request_face_register();
            return;
        }
        // 接続モード切替ボタン (WSS AUTO / 強制WSSテスト)
        else if (tx >= NET_BTN_X && tx <= NET_BTN_X + NET_BTN_W &&
                 ty >= NET_BTN_Y && ty <= NET_BTN_Y + NET_BTN_H) {
            if (realtime_has_remote_url()) {
                realtime_set_force_remote(!realtime_get_force_remote());
                draw_net_mode_btn(spi);
            }
        }
        // 電源OFF ボタン (眠そうにおやすみ〜と喋ってから電源OFF)
        else if (tx >= PWR_BTN_X && tx <= PWR_BTN_X + PWR_BTN_W &&
                 ty >= PWR_BTN_Y && ty <= PWR_BTN_Y + PWR_BTN_H) {
            ESP_LOGI(TAG, "Power OFF button pressed!");
            s_poweroff_req = true;
            settings_close(spi);
            return;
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
