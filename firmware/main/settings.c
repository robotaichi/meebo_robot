// settings.c — 洗練された2タブ角丸カード設定UI (きほん / つうしん・手動再接続)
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
#include <string.h>
#include <time.h>

static const char *TAG = "settings";

static bool s_open          = false;
static int  s_tab           = 0;     // 0: きほん, 1: つうしん
static int  s_volume        = 70;
static bool s_handsfree     = (DEFAULT_HANDSFREE_ENABLED != 0);
static bool s_sleeping      = false;
static bool s_poweroff_req  = false;
static int  s_reconnect_req = 0;     // 0=なし, 1=再接続, 2=Wi-Fi強制再接続
static int  s_active_slider = -1;

#define VOLUME_MIN  10   // 0%事故防止の下限
#define VOLUME_STEP 10   // - / + ボタン1タップの変化量

// ── モダン ダークスレート配色 (RGB565) ──
#define COL_BG          0x10A3u  // 落ち着いた濃スレート背景
#define COL_HEADER      0x18E5u  // ヘッダーバー
#define COL_CARD        0x2146u  // カード表面
#define COL_CARD_SUB    0x2988u  // ボタン・非アクティブピル
#define COL_BORDER      0x39E9u  // 繊細なカード枠線
#define COL_WHITE       0xFFFFu  // メイン文字
#define COL_SILVER      0xAD75u  // サブ文字
#define COL_TRACK_OFF   0x4229u  // トグル/スライダーOFF溝
#define COL_SKY         0x2C7Fu  // メインアクセント (スカイブルー)
#define COL_SKY_DARK    0x1B5Bu  // 顔登録ボタン塗り
#define COL_SKY_BORDER  0x5DFFu  // スカイ枠線
#define COL_CYAN        0x3F7Fu  // 音量数値・WSS
#define COL_GREEN       0x1E6Du  // オン・接続良好 (エメラルド)
#define COL_YELLOW      0xFEA0u  // Wi-Fiのみ接続中
#define COL_INDIGO      0x62DEu  // おやすみ・外出WSS
#define COL_INDIGO_BG   0x4A1Bu  // 外出WSSカード塗り
#define COL_TEAL        0x04B3u  // 再接続ボタン塗り
#define COL_TEAL_BORDER 0x16B8u  // 再接続ボタン枠
#define COL_CLOSE_BG    0x4A2Au  // 閉じるボタン塗り
#define COL_CLOSE_BDR   0x7B4Eu  // 閉じるボタン枠
#define COL_DANGER      0x98C4u  // 電源OFF塗り (落ち着いたクリムゾン)
#define COL_DANGER_BDR  0xE2E9u  // 電源OFF枠
#define COL_RED_DOT     0xF986u  // 未接続ドット

// ── レイアウト定数 (320x240 押しやすさ最優先) ──
#define HEADER_H        40
#define TAB0_X          8
#define TAB0_Y          6
#define TAB0_W          110
#define TAB0_H          28

#define TAB1_X          124
#define TAB1_Y          6
#define TAB1_W          112
#define TAB1_H          28

#define CLOSE_X         244
#define CLOSE_Y         6
#define CLOSE_W         68
#define CLOSE_H         28

// Tab 0 (きほん): 3枚のゆったりカード
#define VOL_CARD_X      10
#define VOL_CARD_Y      48
#define VOL_CARD_W      300
#define VOL_CARD_H      74

#define VOL_MINUS_X     20
#define VOL_MINUS_Y     82
#define VOL_MINUS_W     44
#define VOL_MINUS_H     32

#define VOL_PLUS_X      256
#define VOL_PLUS_Y      82
#define VOL_PLUS_W      44
#define VOL_PLUS_H      32

#define SLIDER_X        76
#define SLIDER_W        168
#define SLIDER_CY       98
#define SLIDER_TRACK_H  10
#define SLIDER_THUMB_R  10

#define HF_CARD_X       10
#define HF_CARD_Y       130
#define HF_CARD_W       300
#define HF_CARD_H       48

#define SLP_CARD_X      10
#define SLP_CARD_Y      186
#define SLP_CARD_W      300
#define SLP_CARD_H      48

// Tab 1 (つうしん): 接続ステータスカード + 2x2 大型アクションカード
#define STAT_CARD_X     10
#define STAT_CARD_Y     48
#define STAT_CARD_W     300
#define STAT_CARD_H     60

#define REC_BTN_X       10
#define REC_BTN_Y       116
#define REC_BTN_W       146
#define REC_BTN_H       54

#define NET_BTN_X       164
#define NET_BTN_Y       116
#define NET_BTN_W       146
#define NET_BTN_H       54

#define FACE_BTN_X      10
#define FACE_BTN_Y      178
#define FACE_BTN_W      146
#define FACE_BTN_H      54

#define PWR_BTN_X       164
#define PWR_BTN_Y       178
#define PWR_BTN_W       146
#define PWR_BTN_H       54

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

// ── 軽量モダン描画プリミティブ (追加DRAM消費 0バイト) ──

static int utf8_char_count(const char *s)
{
    int n = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        if ((*p & 0xC0u) != 0x80u) n++;
        p++;
    }
    return n;
}

static void draw_round_rect(spi_device_handle_t spi, int x, int y, int w, int h, int r, uint16_t color)
{
    if (w <= 0 || h <= 0) return;
    if (r < 1) {
        display_fill_rect(spi, x, y, w, h, color);
        return;
    }
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;

    display_fill_rect(spi, x + r, y, w - 2 * r, h, color);
    display_fill_rect(spi, x, y + r, w, h - 2 * r, color);
    display_fill_circle(spi, x + r,         y + r,         r, color);
    display_fill_circle(spi, x + w - 1 - r, y + r,         r, color);
    display_fill_circle(spi, x + r,         y + h - 1 - r, r, color);
    display_fill_circle(spi, x + w - 1 - r, y + h - 1 - r, r, color);
}

static void draw_card(spi_device_handle_t spi, int x, int y, int w, int h, int r,
                      uint16_t fill_col, uint16_t border_col)
{
    draw_round_rect(spi, x, y, w, h, r, border_col);
    draw_round_rect(spi, x + 1, y + 1, w - 2, h - 2, r > 1 ? r - 1 : 0, fill_col);
}

static void draw_label(spi_device_handle_t spi, int x, int y,
                       const char *str, int scale, uint16_t fg, uint16_t bg)
{
    display_draw_string_utf8_scaled(spi, x, y, str, scale, fg, bg);
}

static void draw_label_centered(spi_device_handle_t spi, int bx, int bw, int y,
                                const char *str, int scale, uint16_t fg, uint16_t bg)
{
    int tw = utf8_char_count(str) * 8 * scale;
    int tx = bx + (bw - tw) / 2;
    if (tx < bx + 2) tx = bx + 2;
    draw_label(spi, tx, y, str, scale, fg, bg);
}

// iOS風 角丸ピル トグルスイッチ (幅54 x 高さ28)
static void draw_toggle_pill(spi_device_handle_t spi, int x, int y, bool on, uint16_t on_col)
{
    const int w = 54;
    const int h = 28;
    const int r = h / 2;
    uint16_t track = on ? on_col : COL_TRACK_OFF;
    draw_round_rect(spi, x, y, w, h, r, track);
    int knob_cx = on ? (x + w - r) : (x + r);
    int knob_cy = y + r;
    display_fill_circle(spi, knob_cx, knob_cy, 10, COL_WHITE);
}

// ── ヘッダー (2タブ + とじる) ──

static void draw_header(spi_device_handle_t spi)
{
    display_fill_rect(spi, 0, 0, 320, HEADER_H, COL_HEADER);
    display_fill_rect(spi, 0, HEADER_H, 320, 1, COL_BORDER);

    // Tab 0: きほん
    uint16_t t0_bg  = (s_tab == 0) ? COL_SKY : COL_CARD;
    uint16_t t0_bdr = (s_tab == 0) ? COL_SKY_BORDER : COL_BORDER;
    uint16_t t0_fg  = (s_tab == 0) ? COL_WHITE : COL_SILVER;
    draw_card(spi, TAB0_X, TAB0_Y, TAB0_W, TAB0_H, 9, t0_bg, t0_bdr);
    draw_label_centered(spi, TAB0_X, TAB0_W, TAB0_Y + 6, "きほん", 2, t0_fg, t0_bg);

    // Tab 1: つうしん (+ ライブ接続状態ドット)
    uint16_t t1_bg  = (s_tab == 1) ? COL_SKY : COL_CARD;
    uint16_t t1_bdr = (s_tab == 1) ? COL_SKY_BORDER : COL_BORDER;
    uint16_t t1_fg  = (s_tab == 1) ? COL_WHITE : COL_SILVER;
    draw_card(spi, TAB1_X, TAB1_Y, TAB1_W, TAB1_H, 9, t1_bg, t1_bdr);
    uint16_t dot_col = realtime_is_connected() ? COL_GREEN
                     : (wifi_is_connected() ? COL_YELLOW : COL_RED_DOT);
    display_fill_circle(spi, TAB1_X + 12, TAB1_Y + TAB1_H / 2, 4, dot_col);
    draw_label_centered(spi, TAB1_X + 14, TAB1_W - 14, TAB1_Y + 6, "つうしん", 2, t1_fg, t1_bg);

    // 閉じるボタン (大きく押しやすい角丸ピル)
    draw_card(spi, CLOSE_X, CLOSE_Y, CLOSE_W, CLOSE_H, 9, COL_CLOSE_BG, COL_CLOSE_BDR);
    draw_label_centered(spi, CLOSE_X, CLOSE_W, CLOSE_Y + 6, "とじる", 2, COL_WHITE, COL_CLOSE_BG);
}

// ── Tab 0: きほん (音量カード / 自動会話カード / おやすみカード) ──

static void draw_volume_track_only(spi_device_handle_t spi, int pct)
{
    // 数値更新
    char buf[8];
    snprintf(buf, sizeof(buf), "%d%%", pct);
    display_fill_rect(spi, 224, VOL_CARD_Y + 8, 76, 18, COL_CARD);
    int tw = utf8_char_count(buf) * 16;
    draw_label(spi, VOL_CARD_X + VOL_CARD_W - 16 - tw, VOL_CARD_Y + 8, buf, 2, COL_CYAN, COL_CARD);

    // スライダー領域クリア＆再描画 (チラつき最小)
    int clear_x = SLIDER_X - SLIDER_THUMB_R - 2;
    int clear_w = SLIDER_W + (SLIDER_THUMB_R + 2) * 2;
    int clear_y = SLIDER_CY - SLIDER_THUMB_R - 2;
    int clear_h = (SLIDER_THUMB_R + 2) * 2;
    display_fill_rect(spi, clear_x, clear_y, clear_w, clear_h, COL_CARD);

    int track_y = SLIDER_CY - SLIDER_TRACK_H / 2;
    draw_round_rect(spi, SLIDER_X, track_y, SLIDER_W, SLIDER_TRACK_H, SLIDER_TRACK_H / 2, COL_TRACK_OFF);

    int fill_w = SLIDER_W * pct / 100;
    if (fill_w >= SLIDER_TRACK_H) {
        draw_round_rect(spi, SLIDER_X, track_y, fill_w, SLIDER_TRACK_H, SLIDER_TRACK_H / 2, COL_SKY);
    } else if (fill_w > 0) {
        display_fill_rect(spi, SLIDER_X, track_y, fill_w, SLIDER_TRACK_H, COL_SKY);
    }

    int thumb_x = SLIDER_X + fill_w;
    if (thumb_x < SLIDER_X + 4)            thumb_x = SLIDER_X + 4;
    if (thumb_x > SLIDER_X + SLIDER_W - 4) thumb_x = SLIDER_X + SLIDER_W - 4;
    display_fill_circle(spi, thumb_x, SLIDER_CY, SLIDER_THUMB_R, COL_WHITE);
    display_fill_circle(spi, thumb_x, SLIDER_CY, 4, COL_SKY);
}

static void draw_volume_card(spi_device_handle_t spi)
{
    draw_card(spi, VOL_CARD_X, VOL_CARD_Y, VOL_CARD_W, VOL_CARD_H, 10, COL_CARD, COL_BORDER);
    draw_label(spi, VOL_CARD_X + 16, VOL_CARD_Y + 8, "音量", 2, COL_WHITE, COL_CARD);

    // - ボタン (押しやすい 44x32 ピル)
    draw_card(spi, VOL_MINUS_X, VOL_MINUS_Y, VOL_MINUS_W, VOL_MINUS_H, 8, COL_CARD_SUB, COL_BORDER);
    draw_label_centered(spi, VOL_MINUS_X, VOL_MINUS_W, VOL_MINUS_Y + 8, "-", 2, COL_WHITE, COL_CARD_SUB);

    // + ボタン (押しやすい 44x32 ピル)
    draw_card(spi, VOL_PLUS_X, VOL_PLUS_Y, VOL_PLUS_W, VOL_PLUS_H, 8, COL_CARD_SUB, COL_BORDER);
    draw_label_centered(spi, VOL_PLUS_X, VOL_PLUS_W, VOL_PLUS_Y + 8, "+", 2, COL_WHITE, COL_CARD_SUB);

    draw_volume_track_only(spi, s_volume);
}

static void draw_handsfree_card(spi_device_handle_t spi)
{
    uint16_t bdr = s_handsfree ? COL_GREEN : COL_BORDER;
    draw_card(spi, HF_CARD_X, HF_CARD_Y, HF_CARD_W, HF_CARD_H, 10, COL_CARD, bdr);
    draw_label(spi, HF_CARD_X + 16, HF_CARD_Y + 16, "自動会話", 2, COL_WHITE, COL_CARD);
    draw_label(spi, HF_CARD_X + 168, HF_CARD_Y + 16,
               s_handsfree ? "ON" : "OFF", 2,
               s_handsfree ? COL_GREEN : COL_SILVER, COL_CARD);
    draw_toggle_pill(spi, HF_CARD_X + HF_CARD_W - 68, HF_CARD_Y + 10, s_handsfree, COL_GREEN);
}

static void draw_sleep_card(spi_device_handle_t spi)
{
    uint16_t bdr = s_sleeping ? COL_INDIGO : COL_BORDER;
    draw_card(spi, SLP_CARD_X, SLP_CARD_Y, SLP_CARD_W, SLP_CARD_H, 10, COL_CARD, bdr);
    draw_label(spi, SLP_CARD_X + 16, SLP_CARD_Y + 16, "おやすみ", 2, COL_WHITE, COL_CARD);
    draw_label(spi, SLP_CARD_X + 168, SLP_CARD_Y + 16,
               s_sleeping ? "ON" : "OFF", 2,
               s_sleeping ? COL_INDIGO : COL_SILVER, COL_CARD);
    draw_toggle_pill(spi, SLP_CARD_X + SLP_CARD_W - 68, SLP_CARD_Y + 10, s_sleeping, COL_INDIGO);
}

// ── Tab 1: つうしん (ライブ接続状況 / 今すぐ再接続 / 接続モード / 顔登録 / 電源OFF) ──

static void draw_status_card(spi_device_handle_t spi)
{
    bool w_ok = wifi_is_connected();
    int  s_md = realtime_get_conn_mode(); // 0=未接続, 1=自宅LAN, 2=外出WSS
    uint16_t card_bdr = (w_ok && s_md > 0) ? COL_GREEN : COL_BORDER;
    draw_card(spi, STAT_CARD_X, STAT_CARD_Y, STAT_CARD_W, STAT_CARD_H, 10, COL_CARD, card_bdr);

    // 行1: Wi-Fi 状態 (タップすると Wi-Fi 強制再接続も可能)
    display_fill_circle(spi, STAT_CARD_X + 16, STAT_CARD_Y + 17, 4, w_ok ? COL_GREEN : COL_RED_DOT);
    char w_line[32];
    if (w_ok) {
        const char *ssid = wifi_get_ssid();
        char short_ssid[14];
        strncpy(short_ssid, ssid ? ssid : "", sizeof(short_ssid) - 1);
        short_ssid[sizeof(short_ssid) - 1] = '\0';
        snprintf(w_line, sizeof(w_line), "Wi-Fi:%s", short_ssid);
    } else {
        snprintf(w_line, sizeof(w_line), "Wi-Fi:未接続");
    }
    draw_label(spi, STAT_CARD_X + 26, STAT_CARD_Y + 9, w_line, 2,
               w_ok ? COL_WHITE : COL_RED_DOT, COL_CARD);

    // 行2: サーバー接続状態
    uint16_t s_dot = (s_md == 1) ? COL_GREEN : ((s_md == 2) ? COL_CYAN : COL_RED_DOT);
    display_fill_circle(spi, STAT_CARD_X + 16, STAT_CARD_Y + 43, 4, s_dot);
    const char *s_line = (s_md == 1) ? "サーバー:自宅LAN"
                       : (s_md == 2) ? "サーバー:外出WSS"
                                     : "サーバー:未接続";
    draw_label(spi, STAT_CARD_X + 26, STAT_CARD_Y + 35, s_line, 2,
               s_md > 0 ? COL_WHITE : COL_RED_DOT, COL_CARD);
}

static void draw_reconnect_card(spi_device_handle_t spi)
{
    draw_card(spi, REC_BTN_X, REC_BTN_Y, REC_BTN_W, REC_BTN_H, 10, COL_TEAL, COL_TEAL_BORDER);
    draw_label_centered(spi, REC_BTN_X, REC_BTN_W, REC_BTN_Y + 19, "今すぐ再接続", 2, COL_WHITE, COL_TEAL);
}

static void draw_net_mode_card(spi_device_handle_t spi)
{
    bool force = realtime_get_force_remote();
    bool has_r = realtime_has_remote_url();
    uint16_t bg  = force ? COL_INDIGO_BG : COL_CARD_SUB;
    uint16_t bdr = force ? COL_INDIGO : COL_BORDER;
    draw_card(spi, NET_BTN_X, NET_BTN_Y, NET_BTN_W, NET_BTN_H, 10, bg, bdr);
    const char *label = force ? "外出:WSS" : (has_r ? "自動:LAN" : "LANのみ");
    draw_label_centered(spi, NET_BTN_X, NET_BTN_W, NET_BTN_Y + 19, label, 2, COL_WHITE, bg);
}

static void draw_face_card(spi_device_handle_t spi)
{
    draw_card(spi, FACE_BTN_X, FACE_BTN_Y, FACE_BTN_W, FACE_BTN_H, 10, COL_SKY_DARK, COL_SKY_BORDER);
    draw_label_centered(spi, FACE_BTN_X, FACE_BTN_W, FACE_BTN_Y + 19, "顔を登録", 2, COL_WHITE, COL_SKY_DARK);
}

static void draw_poweroff_card(spi_device_handle_t spi)
{
    draw_card(spi, PWR_BTN_X, PWR_BTN_Y, PWR_BTN_W, PWR_BTN_H, 10, COL_DANGER, COL_DANGER_BDR);
    draw_label_centered(spi, PWR_BTN_X, PWR_BTN_W, PWR_BTN_Y + 19, "電源OFF", 2, COL_WHITE, COL_DANGER);
}

static void draw_tab_body(spi_device_handle_t spi)
{
    display_fill_rect(spi, 0, HEADER_H + 1, 320, 240 - (HEADER_H + 1), COL_BG);
    if (s_tab == 0) {
        draw_volume_card(spi);
        draw_handsfree_card(spi);
        draw_sleep_card(spi);
    } else {
        draw_status_card(spi);
        draw_reconnect_card(spi);
        draw_net_mode_card(spi);
        draw_face_card(spi);
        draw_poweroff_card(spi);
    }
}

static void draw_panel(spi_device_handle_t spi)
{
    draw_header(spi);
    draw_tab_body(spi);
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

int settings_consume_reconnect_request(void)
{
    int req = s_reconnect_req;
    s_reconnect_req = 0;
    return req;
}

void settings_open(spi_device_handle_t spi)
{
    s_open          = true;
    s_active_slider = -1;
    // 未接続時は即「つうしん」タブを開いて1タップで再接続できるようにする親切設計
    s_tab = (!wifi_is_connected() || !realtime_is_connected()) ? 1 : 0;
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

static void apply_volume(spi_device_handle_t spi, int new_vol)
{
    if (new_vol < VOLUME_MIN) new_vol = VOLUME_MIN;
    if (new_vol > 100)        new_vol = 100;
    if (new_vol != s_volume) {
        s_volume = new_vol;
        audio_set_volume(s_volume);
        draw_volume_track_only(spi, s_volume);
    }
}

void settings_handle_touch(spi_device_handle_t spi, int tx, int ty,
                           bool touched, bool was_touched)
{
    if (!s_open) return;

    if (touched && !was_touched) {
        // ── ヘッダー行 (タブ切替・とじる) ──
        if (ty <= HEADER_H + 2) {
            if (tx >= CLOSE_X - 4) {
                settings_close(spi);
                return;
            }
            if (tx >= TAB0_X - 4 && tx <= TAB0_X + TAB0_W + 2) {
                if (s_tab != 0) {
                    s_tab = 0;
                    draw_panel(spi);
                }
                return;
            }
            if (tx >= TAB1_X - 2 && tx <= TAB1_X + TAB1_W + 4) {
                if (s_tab != 1) {
                    s_tab = 1;
                    draw_panel(spi);
                }
                return;
            }
            return;
        }

        // ── Tab 0: きほん ──
        if (s_tab == 0) {
            // 音量カード内 (- ボタン / + ボタン / スライダードラッグ)
            if (ty >= VOL_CARD_Y && ty <= VOL_CARD_Y + VOL_CARD_H) {
                if (tx <= VOL_MINUS_X + VOL_MINUS_W + 6 && ty >= VOL_MINUS_Y - 6) {
                    apply_volume(spi, ((s_volume - 1) / VOLUME_STEP) * VOLUME_STEP);
                    nvs_save();
                } else if (tx >= VOL_PLUS_X - 6 && ty >= VOL_PLUS_Y - 6) {
                    apply_volume(spi, ((s_volume / VOLUME_STEP) + 1) * VOLUME_STEP);
                    nvs_save();
                } else if (tx >= SLIDER_X - 10 && tx <= SLIDER_X + SLIDER_W + 10) {
                    s_active_slider = 0;
                }
                return;
            }
            // 自動会話カード全体タップでトグル
            if (ty >= HF_CARD_Y && ty <= HF_CARD_Y + HF_CARD_H) {
                s_handsfree = !s_handsfree;
                draw_handsfree_card(spi);
                nvs_save();
                ESP_LOGI(TAG, "Handsfree toggled -> %d", s_handsfree);
                return;
            }
            // おやすみモードカード全体タップでトグル
            if (ty >= SLP_CARD_Y && ty <= SLP_CARD_Y + SLP_CARD_H) {
                s_sleeping = !s_sleeping;
                draw_sleep_card(spi);
                realtime_send_sleep_state(s_sleeping);
                ESP_LOGI(TAG, "Sleep mode toggled -> %d", s_sleeping);
                return;
            }
        }
        // ── Tab 1: つうしん ──
        else {
            // ステータスカード上半分 (Wi-Fi行) タップ → Wi-Fi 強制再接続
            if (ty >= STAT_CARD_Y && ty <= STAT_CARD_Y + STAT_CARD_H / 2) {
                ESP_LOGI(TAG, "Wi-Fi status row tapped -> manual Wi-Fi reconnect!");
                s_reconnect_req = 2;
                settings_close(spi);
                return;
            }
            // 今すぐ再接続ボタン (サーバー再接続 / Wi-Fi未接続時はWi-Fiも再接続)
            if (tx >= REC_BTN_X && tx <= REC_BTN_X + REC_BTN_W &&
                ty >= REC_BTN_Y && ty <= REC_BTN_Y + REC_BTN_H) {
                ESP_LOGI(TAG, "Manual reconnect button pressed!");
                s_reconnect_req = 1;
                settings_close(spi);
                return;
            }
            // 接続モード切替 (自動:LAN <-> 外出:WSS)
            if (tx >= NET_BTN_X && tx <= NET_BTN_X + NET_BTN_W &&
                ty >= NET_BTN_Y && ty <= NET_BTN_Y + NET_BTN_H) {
                if (realtime_has_remote_url()) {
                    realtime_set_force_remote(!realtime_get_force_remote());
                    draw_net_mode_card(spi);
                    draw_status_card(spi);
                }
                return;
            }
            // 顔登録ボタン
            if (tx >= FACE_BTN_X && tx <= FACE_BTN_X + FACE_BTN_W &&
                ty >= FACE_BTN_Y && ty <= FACE_BTN_Y + FACE_BTN_H) {
                ESP_LOGI(TAG, "Face registration button pressed!");
                settings_close(spi);
                display_draw_balloon(spi, "かおをおぼえるよ!");
                realtime_request_face_register();
                return;
            }
            // 電源OFF ボタン
            if (tx >= PWR_BTN_X && tx <= PWR_BTN_X + PWR_BTN_W &&
                ty >= PWR_BTN_Y && ty <= PWR_BTN_Y + PWR_BTN_H) {
                ESP_LOGI(TAG, "Power OFF button pressed!");
                s_poweroff_req = true;
                settings_close(spi);
                return;
            }
        }
    }

    if (touched && s_active_slider == 0 && s_tab == 0) {
        apply_volume(spi, touch_to_pct(tx));
    }

    if (!touched && was_touched) {
        if (s_active_slider == 0) {
            nvs_save();
        }
        s_active_slider = -1;
    }
}
