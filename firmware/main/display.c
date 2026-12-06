// display.c — LCD 描画 (ILI9342C, 320x240, RGB565)
// 座標・サイズは既存デモ main.rs の顔パーツ定数と同一
#include "display.h"
#include "board.h"
#include "font.h"
#include "driver/gpio.h"
#include "meebo_config.h"
#include "esp_log.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>

static const char *TAG = "display";

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static SemaphoreHandle_t g_lcd_mutex = NULL;

static void lcd_lock(void)
{
    if (g_lcd_mutex == NULL) {
        static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
        portENTER_CRITICAL(&mux);
        if (g_lcd_mutex == NULL) {
            g_lcd_mutex = xSemaphoreCreateRecursiveMutex();
        }
        portEXIT_CRITICAL(&mux);
    }
    xSemaphoreTakeRecursive(g_lcd_mutex, portMAX_DELAY);
}

static void lcd_unlock(void)
{
    if (g_lcd_mutex != NULL) {
        xSemaphoreGiveRecursive(g_lcd_mutex);
    }
}

static void draw_cheeks(spi_device_handle_t spi);
static void display_draw_balloon_internal(spi_device_handle_t spi, const char *text);

volatile bool g_balloon_active = false;
volatile bool g_janken_ui_visible = false;
static volatile bool s_janken_hand_visible = false;

// ── 顔パーツ座標 (目の大きさをほんの少し小さく 42x50 に調整) ──
#define EYE_W      42
#define EYE_H      50
#define EYE_Y      85
#define EYE_L_X    110
#define EYE_R_X    210
#define CHEEK_R    15
#define CHEEK_Y    125
#define CHEEK_L_X  80
#define CHEEK_R_X  240
#define MOUTH_CX   160
#define MOUTH_Y    155

static int g_tilt_state = 0; // 0:正面, 1:左傾き, 2:右傾き
static float g_tilt_f = 0.0f;           // スムーズ傾き値 (-1.0=左〜0=正面〜+1.0=右)
static float g_prev_tilt_f = 0.0f;      // 前フレームの傾き (ちらつき最小化)
static float g_prev_tilt_f_mouth = 0.0f;// 口の前フレーム傾き
static int   g_prev_eye_h = EYE_H;      // 前フレームの目の高さ (ちらつき最小化)
bool g_tilt_changed = false;
bool g_lips_open = false;  // 口パク中 (true=楕円口, false=細い線口)
static int  s_prev_mouth_h = 5;
static bool s_was_thin_line = true;

void display_set_tilt_state(int state)
{
    float new_f = (state == 2) ? 1.0f : (state == 1) ? -1.0f : 0.0f;
    // g_tilt_f が smooth animation で変化していても必ずリセット
    if (g_tilt_state != state || fabsf(g_tilt_f - new_f) > 0.01f) {
        g_tilt_state = state;
        g_tilt_f = new_f;
        g_tilt_changed = true;
    }
}

void display_set_tilt(bool tilt)
{
    display_set_tilt_state(tilt ? 1 : 0);
}

void display_set_tilt_f(float tilt)
{
    if (tilt > 1.0f) tilt = 1.0f;
    if (tilt < -1.0f) tilt = -1.0f;
    if (fabsf(tilt - g_tilt_f) > 0.03f) {
        g_tilt_f = tilt;
        g_tilt_changed = true;
    }
}

// ── SPI 描画ヘルパー ──

static void lcd_cmd(spi_device_handle_t spi, uint8_t cmd)
{
    gpio_set_level(LCD_DC_PIN, 0);
    spi_transaction_t t = { .length = 8, .tx_buffer = &cmd };
    spi_device_polling_transmit(spi, &t);
}

static void lcd_data(spi_device_handle_t spi, const uint8_t *data, int len)
{
    if (len == 0) return;
    gpio_set_level(LCD_DC_PIN, 1);
    spi_transaction_t t = { .length = len * 8, .tx_buffer = data };
    spi_device_polling_transmit(spi, &t);
}

void display_set_brightness(spi_device_handle_t spi, int pct)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    // AW9523 P0.2: GPIO モードで ON/OFF (0%=消灯, それ以外=全灯)
    board_set_brightness(pct);
    // ILI9342C WRDISBV: CABC 対応パネルであれば実際に輝度が変わる
    uint8_t val = (uint8_t)(pct * 255 / 100);
    lcd_lock();
    lcd_cmd(spi, 0x51);
    lcd_data(spi, &val, 1);
    lcd_unlock();
}

// CASET (Column Address Set) + RASET (Row Address Set)
static void lcd_set_window(spi_device_handle_t spi, int x0, int y0, int x1, int y1)
{
    uint8_t col[4] = { x0 >> 8, x0 & 0xFF, x1 >> 8, x1 & 0xFF };
    lcd_cmd(spi, 0x2A);  // CASET
    lcd_data(spi, col, 4);

    uint8_t row[4] = { y0 >> 8, y0 & 0xFF, y1 >> 8, y1 & 0xFF };
    lcd_cmd(spi, 0x2B);  // RASET
    lcd_data(spi, row, 4);

    lcd_cmd(spi, 0x2C);  // RAMWR (Memory Write)
}

// ── 描画プリミティブ ──

static void display_fill_rect_internal(spi_device_handle_t spi, int x, int y, int w, int h, uint16_t color)
{
    if (w <= 0 || h <= 0) return;
    // クリッピング
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > LCD_WIDTH) w = LCD_WIDTH - x;
    if (y + h > LCD_HEIGHT) h = LCD_HEIGHT - y;
    if (w <= 0 || h <= 0) return;

    lcd_set_window(spi, x, y, x + w - 1, y + h - 1);

    // RGB565 バイトスワップ (SPI は MSB first)
    uint8_t hi = color >> 8;
    uint8_t lo = color & 0xFF;

    // 1行分のバッファを作って行ごとに送信
    int row_bytes = w * 2;
    uint8_t *buf = malloc(row_bytes);
    if (!buf) return;
    for (int i = 0; i < w; i++) {
        buf[i * 2] = hi;
        buf[i * 2 + 1] = lo;
    }

    gpio_set_level(LCD_DC_PIN, 1);
    for (int row = 0; row < h; row++) {
        spi_transaction_t t = { .length = row_bytes * 8, .tx_buffer = buf };
        spi_device_polling_transmit(spi, &t);
    }
    free(buf);
}

void display_fill_rect(spi_device_handle_t spi, int x, int y, int w, int h, uint16_t color)
{
    lcd_lock();
    display_fill_rect_internal(spi, x, y, w, h, color);
    lcd_unlock();
}

void display_clear(spi_device_handle_t spi, uint16_t color)
{
    lcd_lock();
    display_fill_rect_internal(spi, 0, 0, LCD_WIDTH, LCD_HEIGHT, color);
    lcd_unlock();
}

static void display_fill_circle_internal(spi_device_handle_t spi, int cx, int cy, int r, uint16_t color)
{
    for (int dy = -r; dy <= r; dy++) {
        int dx = (int)sqrtf((float)(r * r - dy * dy));
        display_fill_rect_internal(spi, cx - dx, cy + dy, dx * 2, 1, color);
    }
}

void display_fill_circle(spi_device_handle_t spi, int cx, int cy, int r, uint16_t color)
{
    lcd_lock();
    display_fill_circle_internal(spi, cx, cy, r, color);
    lcd_unlock();
}

static void display_fill_ellipse_internal(spi_device_handle_t spi, int cx, int cy, int rx, int ry, uint16_t color)
{
    if (rx <= 0 || ry <= 0) return;
    for (int dy = -ry; dy <= ry; dy++) {
        float ratio = (float)dy / (float)ry;
        int dx = (int)(rx * sqrtf(1.0f - ratio * ratio));
        display_fill_rect_internal(spi, cx - dx, cy + dy, dx * 2, 1, color);
    }
}

// ちらつきなし描画: 楕円を背景色ごと一括 SPI 転送 (クリア不要)
// y_top〜y_bot は「旧・新ユニオン」範囲を指定し、旧位置の残像も一度に消去する
#define ELEM_CANVAS_W 50
#define ELEM_CANVAS_H 80
static uint16_t s_elem_canvas[ELEM_CANVAS_W * ELEM_CANVAS_H];

static void display_ellipse_on_bg(spi_device_handle_t spi,
    int cx, int cy, int rx, int ry,
    int y_top, int y_bot,
    uint16_t fg, uint16_t bg)
{
    int x0 = cx - rx - 1;
    int x1 = cx + rx + 1;
    if (x0 < 0) x0 = 0;
    if (x1 >= LCD_WIDTH) x1 = LCD_WIDTH - 1;
    if (y_top < 0) y_top = 0;
    if (y_bot >= LCD_HEIGHT) y_bot = LCD_HEIGHT - 1;

    int w = x1 - x0 + 1;
    int h = y_bot - y_top + 1;
    if (w <= 0 || h <= 0 || w > ELEM_CANVAS_W || h > ELEM_CANVAS_H) return;

    // キャンバスへ書き込む際は BE (SPI DMA はメモリ順で転送)
    uint16_t fg_be = (fg >> 8) | (fg << 8);
    uint16_t bg_be = (bg >> 8) | (bg << 8);

    for (int row = 0; row < h; row++) {
        int y = y_top + row;
        int dy = y - cy;
        bool in_ellipse_row = false;
        int xe_l = 0, xe_r = -1; // xe_r < xe_l → 楕円外 (fg ピクセルなし)
        if (ry > 0) {
            float t = 1.0f - (float)(dy * dy) / (float)(ry * ry);
            if (t > 0.0f) {
                int xe_half = (int)(rx * sqrtf(t));
                xe_l = cx - xe_half - x0;
                xe_r = cx + xe_half - x0;
                in_ellipse_row = true;
            }
        }
        for (int col = 0; col < w; col++) {
            bool inside = in_ellipse_row && (col >= xe_l && col <= xe_r);
            s_elem_canvas[row * w + col] = inside ? fg_be : bg_be;
        }
    }

    lcd_set_window(spi, x0, y_top, x1, y_bot);
    gpio_set_level(LCD_DC_PIN, 1);
    spi_transaction_t t = {
        .length = (size_t)(w * h) * 2 * 8,
        .tx_buffer = s_elem_canvas
    };
    spi_device_polling_transmit(spi, &t);
}

void display_fill_ellipse(spi_device_handle_t spi, int cx, int cy, int rx, int ry, uint16_t color)
{
    lcd_lock();
    display_fill_ellipse_internal(spi, cx, cy, rx, ry, color);
    lcd_unlock();
}

// ── 顔描画 (main.rs draw_face / draw_eyes / draw_cheeks / draw_mouth と同一座標) ──

// min/max ヘルパー (描画用)
#define DISP_IMIN(a, b) ((a) < (b) ? (a) : (b))
#define DISP_IMAX(a, b) ((a) > (b) ? (a) : (b))

void display_draw_eyes(spi_device_handle_t spi, int eye_open_pct)
{
    lcd_lock();
    int eye_h = (EYE_H * eye_open_pct / 100);
    if (eye_h < 4) eye_h = 4;

    int tilt_dy  = (int)(g_tilt_f      * 10.0f);
    int prev_dy  = (int)(g_prev_tilt_f * 10.0f);
    int l_y      = EYE_Y   - tilt_dy;
    int r_y      = EYE_Y   + tilt_dy;
    int prev_l_y = EYE_Y   - prev_dy;
    int prev_r_y = EYE_Y   + prev_dy;

    // ほっぺた先に描画 (目の後に描くと目キャンバスの黒背景でほっぺた右端が消えるため)
    int cl_y      = CHEEK_Y - tilt_dy;
    int cr_y      = CHEEK_Y + tilt_dy;
    int prev_cl_y = CHEEK_Y - prev_dy;
    int prev_cr_y = CHEEK_Y + prev_dy;
    int cl_top = DISP_IMIN(cl_y, prev_cl_y) - CHEEK_R - 2;
    int cl_bot = DISP_IMAX(cl_y, prev_cl_y) + CHEEK_R + 2;
    display_ellipse_on_bg(spi, CHEEK_L_X, cl_y, CHEEK_R, CHEEK_R, cl_top, cl_bot, COLOR_HOTPINK, COLOR_BLACK);
    int cr_top = DISP_IMIN(cr_y, prev_cr_y) - CHEEK_R - 2;
    int cr_bot = DISP_IMAX(cr_y, prev_cr_y) + CHEEK_R + 2;
    display_ellipse_on_bg(spi, CHEEK_R_X, cr_y, CHEEK_R, CHEEK_R, cr_top, cr_bot, COLOR_HOTPINK, COLOR_BLACK);

    // 目を後に描画 (前景として目がほっぺたの上に重なる)
    // 上下両方で max(eye_h, g_prev_eye_h)/2 を使い旧位置の残像を消去する
    // ただし l_bot / r_bot はほっぺた上端より上に制限して、目のバウンディングボックスが
    // ほっぺたの内部ピクセルを黒背景で消さないようにする
    int max_eye_h = DISP_IMAX(eye_h, g_prev_eye_h);
    int cheek_safe_top = DISP_IMIN(cl_y, cr_y) - CHEEK_R - 1; // ほっぺた上端の安全ライン
    int l_top = DISP_IMIN(l_y, prev_l_y) - max_eye_h/2 - 2;
    int l_bot = DISP_IMAX(l_y, prev_l_y) + max_eye_h/2 + 2;
    if (l_bot > cheek_safe_top) l_bot = cheek_safe_top;
    display_ellipse_on_bg(spi, EYE_L_X, l_y, EYE_W/2, eye_h/2, l_top, l_bot, COLOR_WHITE, COLOR_BLACK);

    int r_top = DISP_IMIN(r_y, prev_r_y) - max_eye_h/2 - 2;
    int r_bot = DISP_IMAX(r_y, prev_r_y) + max_eye_h/2 + 2;
    if (r_bot > cheek_safe_top) r_bot = cheek_safe_top;
    display_ellipse_on_bg(spi, EYE_R_X, r_y, EYE_W/2, eye_h/2, r_top, r_bot, COLOR_WHITE, COLOR_BLACK);

    // 目のバウンディングボックスがほっぺたのピクセルを消した可能性があるので再描画
    draw_cheeks(spi);

    // 傾き変化時: 口も同一ロック内で更新してちらつきを防ぐ (口パク中は除く)
    if (g_tilt_changed && !g_lips_open) {
        int mcx = MOUTH_CX + (int)(g_tilt_f * 4.0f);
        int mcy = MOUTH_Y + (int)(fabsf(g_tilt_f) * 3.0f);
        int prev_mcx = MOUTH_CX + (int)(g_prev_tilt_f_mouth * 4.0f);
        int prev_mcy = MOUTH_Y + (int)(fabsf(g_prev_tilt_f_mouth) * 3.0f);
        int mclr_x = DISP_IMIN(mcx, prev_mcx) - 46;
        int mclr_y = DISP_IMIN(mcy, prev_mcy) - 17;
        int mclr_w = DISP_IMAX(mcx, prev_mcx) + 46 - mclr_x;
        int mclr_bot = g_balloon_active ? 165 : (DISP_IMAX(mcy, prev_mcy) + 15);
        int mclr_h = mclr_bot - mclr_y;
        if (mclr_h < 5) mclr_h = 5;
        if (mclr_x < 0) { mclr_w += mclr_x; mclr_x = 0; }
        display_fill_rect_internal(spi, mclr_x, mclr_y, mclr_w, mclr_h, COLOR_BLACK);
        g_prev_tilt_f_mouth = g_tilt_f;
        display_fill_rect_internal(spi, mcx - 26, mcy - 2, 52, 5, COLOR_WHITE);
    }

    g_prev_eye_h = eye_h;
    g_prev_tilt_f = g_tilt_f;  // 常に最新位置を記録
    g_tilt_changed = false;
    lcd_unlock();
}

static void draw_cheeks(spi_device_handle_t spi)
{
    // g_tilt_f で位置決め (display_draw_eyes でクリア済み)
    int tilt_dy = (int)(g_tilt_f * 10.0f);
    int l_y = CHEEK_Y - tilt_dy;
    int r_y = CHEEK_Y + tilt_dy;
    // dx*2+1 で描画: display_ellipse_on_bg の xe_l..xe_r (幅 2*xe_half+1) と一致させる
    // これにより ellipse_on_bg が残す右端 1px の pink を上書きして不要な突起を防ぐ
    for (int dy = -CHEEK_R; dy <= CHEEK_R; dy++) {
        int r2 = CHEEK_R * CHEEK_R - dy * dy;
        int dx = (r2 > 0) ? (int)sqrtf((float)r2) : 0;
        display_fill_rect_internal(spi, CHEEK_L_X - dx, l_y + dy, dx * 2 + 1, 1, COLOR_HOTPINK);
        display_fill_rect_internal(spi, CHEEK_R_X - dx, r_y + dy, dx * 2 + 1, 1, COLOR_HOTPINK);
    }
}

void display_draw_mouth(spi_device_handle_t spi, bool smile)
{
    g_lips_open = false;  // 細い線口に戻る
    s_prev_mouth_h = 5;
    s_was_thin_line = true;
    lcd_lock();
    int cx = MOUTH_CX + (int)(g_tilt_f * 4.0f);
    int cy = MOUTH_Y + (int)(fabsf(g_tilt_f) * 3.0f);
    int prev_cx = MOUTH_CX + (int)(g_prev_tilt_f_mouth * 4.0f);
    int prev_cy = MOUTH_Y + (int)(fabsf(g_prev_tilt_f_mouth) * 3.0f);

    // 旧・新の口位置を包むバウンディングレクトを完全クリア (笑顔・楕円口の残像を確実に消す)
    int clr_x = DISP_IMIN(cx, prev_cx) - 46;
    int clr_y = DISP_IMIN(cy, prev_cy) - 18;
    int clr_w = DISP_IMAX(cx, prev_cx) + 46 - clr_x;
    int clr_bot = g_balloon_active ? 166 : (DISP_IMAX(cy, prev_cy) + 17);
    int clr_h = clr_bot - clr_y;
    if (clr_h < 5) clr_h = 5;
    if (clr_x < 0) { clr_w += clr_x; clr_x = 0; }
    display_fill_rect_internal(spi, clr_x, clr_y, clr_w, clr_h, COLOR_BLACK);
    g_prev_tilt_f_mouth = g_tilt_f;

    if (smile) {
        // にっこり (吹き出しがあるときはしっぽとの干渉を防ぐため最大高さを 9 に抑え、ないときは本来の 12 で描画)
        int max_dy = g_balloon_active ? 9 : 12;
        for (int dx = -30; dx <= 30; dx++) {
            float t = (float)dx / 30.0f;
            int dy = (int)((float)max_dy * (1.0f - t * t));  // 放物線
            display_fill_rect_internal(spi, cx + dx, cy + dy - 2, 3, 5, COLOR_WHITE);
        }
    } else {
        // 一文字口
        display_fill_rect_internal(spi, cx - 26, cy - 2, 52, 5, COLOR_WHITE);
    }
    // 口クリア領域がほっぺた下端(CHEEK_Y+CHEEK_R)と重なる可能性があるため再描画
    draw_cheeks(spi);
    lcd_unlock();
}

void display_draw_mouth_open(spi_device_handle_t spi, int open_pct)
{
    lcd_lock();
    int cx = MOUTH_CX + (int)(g_tilt_f * 4.0f);
    int cy = MOUTH_Y + (int)(fabsf(g_tilt_f) * 3.0f);
    int max_h = g_balloon_active ? 18 : 28;
    int new_h = (open_pct <= 0) ? 5 : ((max_h * open_pct) / 100);
    if (new_h < 4) new_h = 4;

    // 細い線口→楕円口へ切り替え時: 細い線（52px 幅）を完全クリア
    if (s_was_thin_line && open_pct > 0) {
        display_fill_rect_internal(spi, cx - 32, cy - 16, 64, 32, COLOR_BLACK);
        // クリア領域がほっぺた下端と重なる可能性があるため再描画
        draw_cheeks(spi);
        s_prev_mouth_h = 0; // 前フレーム高さをリセット (不正なデルタクリアを防止)
    }

    if (new_h < s_prev_mouth_h) {
        // 口が閉じる: 上下の差分ストリップをクリア
        int shrink = (s_prev_mouth_h / 2 - new_h / 2) + 1;
        int bot_limit = g_balloon_active ? 165 : (cy + s_prev_mouth_h / 2 + 1);
        display_fill_rect_internal(spi, cx - 21, cy - s_prev_mouth_h / 2 - 1, 42, shrink, COLOR_BLACK);
        int bot_clr = cy + new_h / 2;
        if (bot_clr < bot_limit)
            display_fill_rect_internal(spi, cx - 21, bot_clr, 42, DISP_IMIN(shrink, bot_limit - bot_clr), COLOR_BLACK);
    }

    if (open_pct <= 0) {
        display_fill_rect_internal(spi, cx - 26, cy - 2, 52, 5, COLOR_WHITE);
    } else {
        display_fill_rect_internal(spi, cx - 20, cy - new_h / 2, 40, new_h, COLOR_WHITE);
    }
    s_prev_mouth_h = new_h;
    s_was_thin_line = (open_pct <= 0);
    g_lips_open = (open_pct > 0);
    lcd_unlock();
}

static char g_last_balloon_text[512] = "";

static bool    s_singing_notes_active  = false;
static bool    s_singing_notes_drawn   = false;
static int64_t s_singing_notes_last_ms = 0;
static bool    s_web_search_active     = false;
static int64_t s_web_search_last_ms    = 0;
static bool    s_acchi_look_active     = false;
static int64_t s_acchi_look_last_ms    = 0;
static int64_t s_acchi_look_start_ms   = 0;
static int     s_acchi_look_dir_cur    = 0;
static int     s_game_ui_mode          = 0;
static bool    s_mood_active           = false;
static int     s_cam_icon_status       = 0;

void display_draw_face_full(spi_device_handle_t spi, int eye_open_pct)
{
    lcd_lock();
    g_balloon_active = false;
    g_last_balloon_text[0] = '\0';
    g_janken_ui_visible = false;
    s_singing_notes_active = false;
    s_singing_notes_drawn = false;
    s_web_search_active = false;
    s_acchi_look_active = false;
    s_acchi_look_dir_cur = 0;
    s_cam_icon_status = 0;
    display_fill_rect_internal(spi, 0, 0, LCD_WIDTH, LCD_HEIGHT, COLOR_BLACK);
    draw_cheeks(spi);
    display_draw_eyes(spi, eye_open_pct);
    display_draw_mouth(spi, false);
    ESP_LOGI(TAG, "Full face drawn");
    lcd_unlock();
}

void display_draw_face(spi_device_handle_t spi, int eye_open_pct)
{
    lcd_lock();
    // 顔のメイン領域（Y: 45〜175）のみを黒クリア（ちらつき防止＆吹き出し領域の保護）
    display_fill_rect_internal(spi, 0, 45, LCD_WIDTH, 130, COLOR_BLACK);
    draw_cheeks(spi);
    display_draw_eyes(spi, eye_open_pct);
    display_draw_mouth(spi, false);
    ESP_LOGI(TAG, "Face drawn");
    lcd_unlock();
}

// ── 音量ゲージ (右上, main.rs draw_db_gauge と同等) ──

#define GAUGE_X  (LCD_WIDTH - 68)
#define GAUGE_Y  8
#define GAUGE_W  34
#define GAUGE_H  12
#define CLAP_HI  60   // main.rs と同一

void display_draw_db_gauge(spi_device_handle_t spi, int level)
{
    lcd_lock();
    // 枠クリア + 描画
    display_fill_rect_internal(spi, GAUGE_X - 1, GAUGE_Y - 1, GAUGE_W + 2, GAUGE_H + 2, COLOR_BLACK);
    // 枠線 (グレー)
    display_fill_rect_internal(spi, GAUGE_X, GAUGE_Y, GAUGE_W, 1, COLOR_GRAY);
    display_fill_rect_internal(spi, GAUGE_X, GAUGE_Y + GAUGE_H - 1, GAUGE_W, 1, COLOR_GRAY);
    display_fill_rect_internal(spi, GAUGE_X, GAUGE_Y, 1, GAUGE_H, COLOR_GRAY);
    display_fill_rect_internal(spi, GAUGE_X + GAUGE_W - 1, GAUGE_Y, 1, GAUGE_H, COLOR_GRAY);

    if (level < 0) level = 0;
    if (level > 100) level = 100;
    int lv = level < CLAP_HI ? level : CLAP_HI;
    int fill_w = (GAUGE_W - 2) * lv / CLAP_HI;

    uint16_t col;
    if (level >= CLAP_HI)      col = 0xF800;  // RED
    else if (level >= 30)      col = 0xFD20;  // ORANGE
    else                       col = COLOR_LIME;

    if (fill_w > 0) {
        display_fill_rect_internal(spi, GAUGE_X + 1, GAUGE_Y + 1, fill_w, GAUGE_H - 2, col);
    }
    // 残り部分をクリア
    int remain = (GAUGE_W - 2) - fill_w;
    if (remain > 0) {
        display_fill_rect_internal(spi, GAUGE_X + 1 + fill_w, GAUGE_Y + 1, remain, GAUGE_H - 2, COLOR_BLACK);
    }
    lcd_unlock();
}

// ── 録音中インジケータ ──

void display_draw_rec_indicator(spi_device_handle_t spi, bool recording)
{
    // 左詰め時計 (x=4..87) のすぐ右隣 (x=92..109, y=4..21) に配置
    lcd_lock();
    display_fill_rect_internal(spi, 92, 4, 18, 18, COLOR_BLACK);
    if (recording) {
        display_fill_circle_internal(spi, 100, 12, 7, 0xF800);  // 赤丸
    }
    lcd_unlock();
}

// ── テキスト描画 ──

static void display_draw_char_internal(spi_device_handle_t spi, int x, int y, char c, uint16_t color, uint16_t bg_color)
{
    if ((unsigned char)c > 127) c = ' ';

    lcd_set_window(spi, x, y, x + 7, y + 7);

    uint8_t buf[8 * 8 * 2];
    uint8_t hi_col = color >> 8;
    uint8_t lo_col = color & 0xFF;
    uint8_t hi_bg = bg_color >> 8;
    uint8_t lo_bg = bg_color & 0xFF;

    for (int r = 0; r < 8; r++) {
        uint8_t line = font8x8_basic[(int)c][r];
        for (int col = 0; col < 8; col++) {
            bool pixel = (line >> col) & 1;  // LSB-first
            buf[(r * 8 + col) * 2]     = pixel ? hi_col : hi_bg;
            buf[(r * 8 + col) * 2 + 1] = pixel ? lo_col : lo_bg;
        }
    }

    gpio_set_level(LCD_DC_PIN, 1);
    spi_transaction_t t = { .length = sizeof(buf) * 8, .tx_buffer = buf };
    spi_device_polling_transmit(spi, &t);
}

void display_draw_char(spi_device_handle_t spi, int x, int y, char c, uint16_t color, uint16_t bg_color)
{
    lcd_lock();
    display_draw_char_internal(spi, x, y, c, color, bg_color);
    lcd_unlock();
}

void display_draw_string(spi_device_handle_t spi, int x, int y, const char *str, uint16_t color, uint16_t bg_color)
{
    lcd_lock();
    while (*str) {
        display_draw_char_internal(spi, x, y, *str, color, bg_color);
        x += 8;
        str++;
    }
    lcd_unlock();
}

// ── 吹き出し（m5stack-chan LLM スタイル）──
// 参照元: BUB_X=6, BUB_Y=178, BUB_W=308, BUB_H=56
// 角丸矩形（白背景 + DIM_GRAY 枠 + 口元へ上向き三角しっぽ）

#define BUB_X       6
#define BUB_Y       178
#define BUB_W       308   // LCD_WIDTH - 12
#define BUB_H       62    // 画面下端(240)に達するように56から62へ変更
#define BUB_RADIUS  12
#define BUB_BORDER  COLOR_DIMGRAY

// 角丸矩形の描画ヘルパー
static void draw_rounded_rect(spi_device_handle_t spi, int x, int y, int w, int h, int r,
                                uint16_t fill, uint16_t stroke)
{
    // 中央部（角丸の内側）
    display_fill_rect_internal(spi, x + r, y, w - 2 * r, h, fill);
    display_fill_rect_internal(spi, x, y + r, r, h - 2 * r, fill);
    display_fill_rect_internal(spi, x + w - r, y + r, r, h - 2 * r, fill);

    // 4つの角を円弧で埋める
    for (int dy = 0; dy <= r; dy++) {
        int dx = (int)sqrtf((float)(r * r - dy * dy));
        // 左上
        display_fill_rect_internal(spi, x + r - dx, y + r - dy, dx, 1, fill);
        // 右上
        display_fill_rect_internal(spi, x + w - r, y + r - dy, dx, 1, fill);
        // 左下
        display_fill_rect_internal(spi, x + r - dx, y + h - r + dy, dx, 1, fill);
        // 右下
        display_fill_rect_internal(spi, x + w - r, y + h - r + dy, dx, 1, fill);
    }

    // 枠線 (上下左右 + 角 of 円弧)
    // 上辺
    display_fill_rect_internal(spi, x + r, y, w - 2 * r, 2, stroke);
    // 下辺
    display_fill_rect_internal(spi, x + r, y + h - 2, w - 2 * r, 2, stroke);
    // 左辺
    display_fill_rect_internal(spi, x, y + r, 2, h - 2 * r, stroke);
    // 右辺
    display_fill_rect_internal(spi, x + w - 2, y + r, 2, h - 2 * r, stroke);

    // 角の円弧枠
    for (int a = 0; a <= r; a++) {
        int d1 = r * r - a * a;
        int b  = (d1 > 0) ? (int)sqrtf((float)d1) : 0;
        int d2 = (r - 2) * (r - 2) - a * a;
        int b2 = (d2 > 0) ? (int)sqrtf((float)d2) : 0;
        int arc_w = b - b2;
        if (arc_w <= 0) arc_w = 1;
        // 左上
        display_fill_rect_internal(spi, x + r - b, y + r - a, arc_w, 1, stroke);
        // 右上
        display_fill_rect_internal(spi, x + w - r + b2, y + r - a, arc_w, 1, stroke);
        // 左下
        display_fill_rect_internal(spi, x + r - b, y + h - r + a, arc_w, 1, stroke);
        // 右下
        display_fill_rect_internal(spi, x + w - r + b2, y + h - r + a, arc_w, 1, stroke);
    }
}

// UTF-8 文字の Unicode コードポイントへの変換と 8x8 ビットマップの取得
// 戻り値: ビットマップデータ (8バイト) へのポインタ。見つからない場合は NULL。
// read_len には処理したバイト数 (1 または 3) が入る。
static const uint8_t *get_utf8_char_bitmap(const char *str, int *read_len, uint32_t *out_unicode)
{
    unsigned char c = (unsigned char)str[0];
    if (c == '\0') {
        *read_len = 0;
        return NULL;
    }

    if (c >= 0xE0 && c <= 0xEF) {
        // 3バイト文字 (日本語など)
        if (str[1] == '\0' || str[2] == '\0') {
            *read_len = 1;
            return font8x8_basic[' '];
        }
        uint32_t u0 = (unsigned char)str[0];
        uint32_t u1 = (unsigned char)str[1];
        uint32_t u2 = (unsigned char)str[2];
        uint32_t unicode = ((u0 & 0x0F) << 12) |
                           ((u1 & 0x3F) << 6) |
                           (u2 & 0x3F);
        *read_len = 3;
        *out_unicode = unicode;

        // font8x8_jp から探す
        for (int i = 0; i < FONT8X8_JP_LEN; i++) {
            if (font8x8_jp[i].unicode == unicode) {
                return font8x8_jp[i].bitmap;
            }
        }
        // 見つからない場合は全角の代替文字として '?' を返す
        return font8x8_basic['?'];
    } else {
        // 1バイト ASCII 文字
        *read_len = 1;
        *out_unicode = c;
        if (c > 127) c = ' ';
        return font8x8_basic[(int)c];
    }
}

static void display_draw_char_utf8_scaled_internal(spi_device_handle_t spi, int x, int y, const uint8_t *bitmap, int scale, uint16_t color, uint16_t bg_color)
{
    if (bitmap == NULL) return;
    if (scale < 1) scale = 1;
    if (scale > 3) scale = 3; // 最大3倍までに制限

    lcd_set_window(spi, x, y, x + 8 * scale - 1, y + 8 * scale - 1);

    // 最大 8*8*3*3*2 = 1152 バイトのスタックバッファを使用 (DMA安全)
    uint8_t buf[1152];
    int buf_size = 8 * 8 * scale * scale * 2;

    uint8_t hi_col = color >> 8;
    uint8_t lo_col = color & 0xFF;
    uint8_t hi_bg = bg_color >> 8;
    uint8_t lo_bg = bg_color & 0xFF;

    for (int r = 0; r < 8; r++) {
        uint8_t line = bitmap[r];
        for (int sr = 0; sr < scale; sr++) {
            int row_idx = r * scale + sr;
            for (int col = 0; col < 8; col++) {
                // font8x8 は LSB-first (ビット0が左)
                bool pixel = (line >> col) & 1;
                for (int sc = 0; sc < scale; sc++) {
                    int col_idx = col * scale + sc;
                    int idx = (row_idx * 8 * scale + col_idx) * 2;
                    buf[idx]     = pixel ? hi_col : hi_bg;
                    buf[idx + 1] = pixel ? lo_col : lo_bg;
                }
            }
        }
    }

    gpio_set_level(LCD_DC_PIN, 1);
    spi_transaction_t t = {
        .length = buf_size * 8,
        .tx_buffer = buf
    };
    spi_device_polling_transmit(spi, &t);
}

void display_draw_char_utf8_scaled(spi_device_handle_t spi, int x, int y, const uint8_t *bitmap, int scale, uint16_t color, uint16_t bg_color)
{
    lcd_lock();
    display_draw_char_utf8_scaled_internal(spi, x, y, bitmap, scale, color, bg_color);
    lcd_unlock();
}

static void display_draw_string_utf8_scaled_internal(spi_device_handle_t spi, int x, int y, const char *str, int scale, uint16_t color, uint16_t bg_color)
{
    int cur_x = x;
    int i = 0;
    while (str[i] != '\0') {
        int read_len = 0;
        uint32_t unicode = 0;
        const uint8_t *bitmap = get_utf8_char_bitmap(&str[i], &read_len, &unicode);
        if (read_len == 0) break;

        display_draw_char_utf8_scaled_internal(spi, cur_x, y, bitmap, scale, color, bg_color);
        cur_x += 8 * scale;
        i += read_len;
    }
}

void display_draw_string_utf8_scaled(spi_device_handle_t spi, int x, int y, const char *str, int scale, uint16_t color, uint16_t bg_color)
{
    lcd_lock();
    display_draw_string_utf8_scaled_internal(spi, x, y, str, scale, color, bg_color);
    lcd_unlock();
}

static void display_draw_balloon_internal(spi_device_handle_t spi, const char *text)
{
    if (text == NULL) {
        g_balloon_active = false;
        g_last_balloon_text[0] = '\0';
        // 口元 (MOUTH_Y-18=137)〜しっぽ〜吹き出し最下部 (240) まで完全クリア (ゴミ残りゼロ)
        display_fill_rect_internal(spi, 0, MOUTH_Y - 18, LCD_WIDTH, LCD_HEIGHT - (MOUTH_Y - 18), COLOR_BLACK);
        // 頬を再描画（クリアで消えた部分を復元）
        draw_cheeks(spi);
        // 口を再描画（口パク残像・しっぽ残像を完全に消去）
        display_draw_mouth(spi, false);
        return;
    }

    g_balloon_active = true;
    g_janken_ui_visible = false;
    if (text != g_last_balloon_text) {
        strncpy(g_last_balloon_text, text, sizeof(g_last_balloon_text) - 1);
        g_last_balloon_text[sizeof(g_last_balloon_text) - 1] = '\0';
    }

    // しっぽ（口元クリア下端の直下 MOUTH_Y+13 [168] から BUB_Y+2 [180] へ向かう上向き三角形）
    // 三角形を水平ラインの集合で近似。口クリア下限(167)と絶対に干渉しない。
    int tail_top = BUB_Y + 2;        // 180 (底辺)
    int tail_bottom = MOUTH_Y + 13;  // 168 (頂点)
    int tail_cx = MOUTH_CX;
    int tail_half_w = 16;  // 底辺の半幅

    for (int y = tail_bottom; y <= tail_top; y++) {
        float t = (float)(y - tail_bottom) / (float)(tail_top - tail_bottom);
        int half = (int)(tail_half_w * t);
        if (half < 1) half = 1;
        display_fill_rect_internal(spi, tail_cx - half, y, half * 2, 1, COLOR_WHITE);
    }

    // 角丸矩形の吹き出し本体
    draw_rounded_rect(spi, BUB_X, BUB_Y, BUB_W, BUB_H, BUB_RADIUS, COLOR_WHITE, BUB_BORDER);

    // text が空文字列 "" (strlen==0) のときは枠線のみ描画して終了する
    if (strlen(text) == 0) {
        // 頬と口を再描画して復元
        draw_cheeks(spi);
        display_draw_mouth(spi, false);
        return;
    }

    // テキスト描画（中央揃え、日本語対応、設定されたサイズ）
    int char_count = 0;
    int i = 0;
    while (text[i] != '\0') {
        int read_len = 0;
        uint32_t unicode = 0;
        get_utf8_char_bitmap(&text[i], &read_len, &unicode);
        if (read_len == 0) break;
        char_count++;
        i += read_len;
    }

    int scale = FONT_SCALE; // 設定ファイルから読み込んだフォントサイズ
    int text_w = char_count * 8 * scale;
    int start_x = BUB_X + (BUB_W - text_w) / 2;
    int start_y = BUB_Y + (BUB_H - 8 * scale) / 2;

    display_draw_string_utf8_scaled_internal(spi, start_x, start_y, text, scale, COLOR_BLACK, COLOR_WHITE);

    // 吹き出しとしっぽで上書きされて消えた頬と口を再描画して復元
    draw_cheeks(spi);
    display_draw_mouth(spi, false);
}

void display_draw_balloon(spi_device_handle_t spi, const char *text)
{
    lcd_lock();
    display_draw_balloon_internal(spi, text);
    lcd_unlock();
}

// ── 音声認識テキスト表示 (画面上部 Y:22〜39、青文字、scale 2) ──
// text=NULL または "" でクリアのみ
void display_show_recognized_text(spi_device_handle_t spi, const char *text)
{
    lcd_lock();
    display_fill_rect_internal(spi, 0, 22, LCD_WIDTH, 18, COLOR_BLACK);
    lcd_unlock();
    if (text && text[0] != '\0') {
        display_draw_string_utf8_scaled(spi, 2, 23, text, 2, COLOR_BLUE, COLOR_BLACK);
    }
}

// ── WiFi アイコン（扇形の電波マーク、バッテリーアイコンの左隣に配置）──
// バッテリーアイコン (x=282..314) の左側に配置。扇形の弧を3段階で表示。

#define WIFI_ICON_CX     264   // アイコン中心X (バッテリーアイコンの左へシフト)
#define WIFI_ICON_CY     18    // アイコン中心Y（ドットの位置）
#define WIFI_ICON_CLR_X  250
#define WIFI_ICON_CLR_Y  0
#define WIFI_ICON_CLR_W  28
#define WIFI_ICON_CLR_H  22

// 扇形の弧を描画するヘルパー (上半分の弧のみ、厚さ2px)
static void draw_arc(spi_device_handle_t spi, int cx, int cy, int r, int thickness, uint16_t color)
{
    for (int t = 0; t < thickness; t++) {
        int rr = r + t;
        for (int a = -rr; a <= rr; a++) {
            int b = (int)sqrtf((float)(rr * rr - a * a));
            // 上半分のみ、かつ角度を約45度〜135度に制限（扇形にする）
            if (b > 0 && abs(a) < (int)(rr * 0.85f)) {
                display_fill_rect_internal(spi, cx + a, cy - b, 1, 1, color);
            }
        }
    }
}

void display_draw_wifi_icon(spi_device_handle_t spi, int status, int step)
{
    lcd_lock();
    // アイコン領域クリア
    display_fill_rect_internal(spi, WIFI_ICON_CLR_X, WIFI_ICON_CLR_Y,
                      WIFI_ICON_CLR_W, WIFI_ICON_CLR_H, COLOR_BLACK);

    uint16_t c_base = COLOR_GRAY;  // デフォルト: グレー（未接続）

    if (status == 2) {
        // 接続完了: 全弧を緑
        c_base = COLOR_LIME;
        // 中心ドット
        display_fill_circle_internal(spi, WIFI_ICON_CX, WIFI_ICON_CY, 2, c_base);
        // 3段の弧
        draw_arc(spi, WIFI_ICON_CX, WIFI_ICON_CY, 5, 2, c_base);
        draw_arc(spi, WIFI_ICON_CX, WIFI_ICON_CY, 9, 2, c_base);
        draw_arc(spi, WIFI_ICON_CX, WIFI_ICON_CY, 13, 2, c_base);
    } else if (status == 1) {
        // 接続中: ステップに応じてアニメーション（黄色で段階的に点灯）
        int active = step % 4;  // 0=ドットのみ, 1=1段, 2=2段, 3=3段
        // 中心ドット
        display_fill_circle_internal(spi, WIFI_ICON_CX, WIFI_ICON_CY, 2, COLOR_GOLD);
        if (active >= 1) draw_arc(spi, WIFI_ICON_CX, WIFI_ICON_CY, 5, 2, COLOR_GOLD);
        if (active >= 2) draw_arc(spi, WIFI_ICON_CX, WIFI_ICON_CY, 9, 2, COLOR_GOLD);
        if (active >= 3) draw_arc(spi, WIFI_ICON_CX, WIFI_ICON_CY, 13, 2, COLOR_GOLD);
    } else {
        // 未接続: グレーの全弧 + 赤い×マーク
        display_fill_circle_internal(spi, WIFI_ICON_CX, WIFI_ICON_CY, 2, c_base);
        draw_arc(spi, WIFI_ICON_CX, WIFI_ICON_CY, 5, 2, c_base);
        draw_arc(spi, WIFI_ICON_CX, WIFI_ICON_CY, 9, 2, c_base);
        draw_arc(spi, WIFI_ICON_CX, WIFI_ICON_CY, 13, 2, c_base);
        // 赤い×マーク
        for (int i = -3; i <= 3; i++) {
            display_fill_rect_internal(spi, WIFI_ICON_CX + i, WIFI_ICON_CY - 8 + i, 2, 1, 0xF800);
            display_fill_rect_internal(spi, WIFI_ICON_CX - i, WIFI_ICON_CY - 8 + i, 2, 1, 0xF800);
        }
    }
    lcd_unlock();
}

static void draw_char_to_canvas(uint16_t canvas[24][280], int draw_x, const uint8_t *bitmap, uint16_t color, uint16_t bg_color)
{
    if (bitmap == NULL) return;
    int scale = FONT_SCALE;
    int offset_y = (24 - 8 * scale) / 2;
    if (offset_y < 0) offset_y = 0;

    for (int r = 0; r < 8; r++) {
        uint8_t line = bitmap[r];
        for (int sr = 0; sr < scale; sr++) {
            int canvas_y = r * scale + sr + offset_y;
            if (canvas_y < 0 || canvas_y >= 24) continue;
            
            for (int col = 0; col < 8; col++) {
                bool pixel = (line >> col) & 1;
                uint16_t col_val = pixel ? color : bg_color;
                
                for (int sc = 0; sc < scale; sc++) {
                    int canvas_x = draw_x + col * scale + sc;
                    if (canvas_x >= 0 && canvas_x < 280) {
                        // キャンバスはメモリのまま SPI に DMA 転送されるので BE に変換
                        canvas[canvas_y][canvas_x] = (col_val >> 8) | (col_val << 8);
                    }
                }
            }
        }
    }
}

static void draw_string_to_canvas(uint16_t canvas[24][280], int start_x, const char *str, uint16_t color, uint16_t bg_color)
{
    int cur_x = start_x;
    int i = 0;
    const int char_w = 8 * FONT_SCALE;
    while (str[i] != '\0') {
        // キャンバスの右端 (280px) よりも右側にある文字は、今後も含めて画面に絶対映らないため、ループを早期終了
        if (cur_x >= 280) {
            break;
        }

        int read_len = 0;
        uint32_t unicode = 0;

        // キャンバスの左端より左側へ完全にはみ出ている文字は、描画処理をスキップして高速化
        if (cur_x + char_w <= 0) {
            cur_x += char_w;
            // 読み進めるために文字幅だけ取得してインデックスを進めます
            get_utf8_char_bitmap(&str[i], &read_len, &unicode);
            if (read_len == 0) break;
            i += read_len;
            continue;
        }

        const uint8_t *bitmap = get_utf8_char_bitmap(&str[i], &read_len, &unicode);
        if (read_len == 0) break;

        draw_char_to_canvas(canvas, cur_x, bitmap, color, bg_color);
        cur_x += char_w;
        i += read_len;
    }
}

// 吹き出し内スクロール＆青字テキスト描画で共有する単一キャンバス (13.4KB DRAM節約・lcd_lock保護)
static uint16_t s_balloon_canvas[24][280];

void display_draw_scroll_text(spi_device_handle_t spi, const char *text, int scroll_px, uint16_t text_color)
{
    lcd_lock();

    // キャンバスを白でクリア (BE: SPI DMA はメモリ順で転送)
    uint16_t bg_be = ((uint16_t)(COLOR_WHITE >> 8)) | ((uint16_t)(COLOR_WHITE << 8));
    for (int y = 0; y < 24; y++) {
        for (int x = 0; x < 280; x++) {
            s_balloon_canvas[y][x] = bg_be;
        }
    }

    int char_count = 0;
    int i = 0;
    while (text[i] != '\0') {
        int read_len = 0;
        uint32_t unicode = 0;
        get_utf8_char_bitmap(&text[i], &read_len, &unicode);
        if (read_len == 0) break;
        char_count++;
        i += read_len;
    }

    int start_x = 280 - scroll_px;

    draw_string_to_canvas(s_balloon_canvas, start_x, text, text_color, COLOR_WHITE);

    int win_y = BUB_Y + (BUB_H - 24) / 2; // 吹き出しの高さ BUB_H (62) の上下中央に配置
    int win_x = BUB_X + 14;               // 吹き出しの左枠線(6)+角丸カーブから十分に保護された安全な座標 (20)
    lcd_set_window(spi, win_x, win_y, win_x + 280 - 1, win_y + 24 - 1);

    gpio_set_level(LCD_DC_PIN, 1);
    spi_transaction_t t = {
        .length = 280 * 24 * 2 * 8,
        .tx_buffer = s_balloon_canvas
    };
    spi_device_polling_transmit(spi, &t);
    lcd_unlock();
}

void display_draw_balloon_text_at(spi_device_handle_t spi, const char *text, int start_x, uint16_t text_color)
{
    if (text == NULL) {
        display_draw_balloon(spi, NULL);
        return;
    }

    lcd_lock();
    uint16_t bg_be = ((uint16_t)(COLOR_WHITE >> 8)) | ((uint16_t)(COLOR_WHITE << 8));
    for (int y = 0; y < 24; y++) {
        for (int x = 0; x < 280; x++) {
            s_balloon_canvas[y][x] = bg_be;
        }
    }

    if (text[0] != '\0') {
        draw_string_to_canvas(s_balloon_canvas, start_x, text, text_color, COLOR_WHITE);
    }

    if (!g_balloon_active) {
        g_balloon_active = true;
        g_janken_ui_visible = false;
        // 吹き出しのしっぽ＋本体枠のみを1回描画（考え中・聞き取り中のほっぺ・口を邪魔しない）
        int tail_top = BUB_Y + 2;
        int tail_bottom = MOUTH_Y + 13;
        int tail_cx = MOUTH_CX;
        int tail_half_w = 16;
        for (int y = tail_bottom; y <= tail_top; y++) {
            float t = (float)(y - tail_bottom) / (float)(tail_top - tail_bottom);
            int half = (int)(tail_half_w * t);
            if (half < 1) half = 1;
            display_fill_rect_internal(spi, tail_cx - half, y, half * 2, 1, COLOR_WHITE);
        }
        draw_rounded_rect(spi, BUB_X, BUB_Y, BUB_W, BUB_H, BUB_RADIUS, COLOR_WHITE, BUB_BORDER);
    }
    if (text != g_last_balloon_text) {
        strncpy(g_last_balloon_text, text, sizeof(g_last_balloon_text) - 1);
        g_last_balloon_text[sizeof(g_last_balloon_text) - 1] = '\0';
    }

    int win_y = BUB_Y + (BUB_H - 24) / 2;
    int win_x = BUB_X + 14;
    lcd_set_window(spi, win_x, win_y, win_x + 280 - 1, win_y + 24 - 1);
    gpio_set_level(LCD_DC_PIN, 1);
    spi_transaction_t t = {
        .length = 280 * 24 * 2 * 8,
        .tx_buffer = s_balloon_canvas
    };
    spi_device_polling_transmit(spi, &t);
    lcd_unlock();
}

void display_draw_balloon_colored(spi_device_handle_t spi, const char *text, uint16_t text_color)
{
    if (text == NULL) {
        display_draw_balloon(spi, NULL);
        return;
    }

    int char_count = 0;
    int i = 0;
    while (text[i] != '\0') {
        int read_len = 0;
        uint32_t unicode = 0;
        get_utf8_char_bitmap(&text[i], &read_len, &unicode);
        if (read_len == 0) break;
        char_count++;
        i += read_len;
    }

    int text_w = char_count * 8 * FONT_SCALE;
    int start_x = (text_w <= 280) ? ((280 - text_w) / 2) : (280 - text_w);
    display_draw_balloon_text_at(spi, text, start_x, text_color);
}

// ══════════════════════════════════════════════════════════════
//  考え中アニメーション:
//  上目づかいのジト目(半目)で斜め上を見て「うーん…」と考え込む顔
//  ・目・口ともに黒背景一括SPI転送 + ほっぺ/吹き出し領域と完全非干渉 → ちらつき0%
// ══════════════════════════════════════════════════════════════

// 目のキャンバス: y = EYE_Y(85) - 25 = 60 .. 109 (ほっぺ上端 y=110 に一切触れない!)
#define THINK_EYE_W 72
#define THINK_EYE_H 50
static uint16_t s_think_eye_canvas[THINK_EYE_W * THINK_EYE_H];

// 口のキャンバス: y = MOUTH_Y(155) - 11 = 144 .. 165 (ほっぺ下端140 / しっぽ168 に一切触れない!)
#define THINK_MOUTH_W 72
#define THINK_MOUTH_H 22
static uint16_t s_think_mouth_canvas[THINK_MOUTH_W * THINK_MOUTH_H];

static bool    s_thinking_active = false;
static int64_t s_thinking_last_ms = 0;

// ── 考え中・聞き取り中 連動ほっぺた描画 (ちらつきゼロの一括 SPI 転送) ──
// 左ほっぺ: x=58..101, 右ほっぺ: x=218..261, y=110..151
// (目キャンバス y=60..109 / 口キャンバス x=124..195 / じゃんけん手 x>=262 / 吹き出し y>=168 と完全非干渉!)
#define ANIM_CHEEK_W  44
#define ANIM_CHEEK_H  42
#define ANIM_CHEEK_Y0 110

static void draw_anim_cheek_box(spi_device_handle_t spi, int box_cx,
                                int dx, int dy, int rx, int ry)
{
    int x0 = box_cx - ANIM_CHEEK_W / 2;
    int y0 = ANIM_CHEEK_Y0;
    int cx = ANIM_CHEEK_W / 2 + dx;
    int cy = (CHEEK_Y - ANIM_CHEEK_Y0) + dy; // dy=0 -> cy=15 (画面 Y=125)

    if (rx < 10) rx = 10;
    if (rx > 17) rx = 17;
    if (ry < 10) ry = 10;
    if (ry > 17) ry = 17;
    if (cx < rx) cx = rx;
    if (cx > ANIM_CHEEK_W - 1 - rx) cx = ANIM_CHEEK_W - 1 - rx;
    if (cy < ry) cy = ry;
    if (cy > ANIM_CHEEK_H - 1 - ry) cy = ANIM_CHEEK_H - 1 - ry;

    uint16_t fg_be = (uint16_t)((COLOR_HOTPINK >> 8) | (COLOR_HOTPINK << 8));
    memset(s_think_eye_canvas, 0, (size_t)(ANIM_CHEEK_W * ANIM_CHEEK_H) * 2);

    for (int row = 0; row < ANIM_CHEEK_H; row++) {
        int ddy = row - cy;
        float t = 1.0f - (float)(ddy * ddy) / (float)(ry * ry);
        if (t > 0.0f) {
            int hw = (int)(rx * sqrtf(t));
            int xl = cx - hw;
            int xr = cx + hw;
            if (xl < 0) xl = 0;
            if (xr >= ANIM_CHEEK_W) xr = ANIM_CHEEK_W - 1;
            for (int col = xl; col <= xr; col++) {
                s_think_eye_canvas[row * ANIM_CHEEK_W + col] = fg_be;
            }
        }
    }

    lcd_set_window(spi, x0, y0, x0 + ANIM_CHEEK_W - 1, y0 + ANIM_CHEEK_H - 1);
    gpio_set_level(LCD_DC_PIN, 1);
    spi_transaction_t tr = {
        .length = (size_t)(ANIM_CHEEK_W * ANIM_CHEEK_H) * 2 * 8,
        .tx_buffer = s_think_eye_canvas
    };
    spi_device_polling_transmit(spi, &tr);
}

static void draw_think_jitome_box(spi_device_handle_t spi, int box_cx, int box_cy,
                                  int gx, int gy, int rx, int ry, int lid_cut)
{
    int x0 = box_cx - THINK_EYE_W / 2;
    int y0 = box_cy - THINK_EYE_H / 2;
    int cx = THINK_EYE_W / 2 + gx;
    int cy = THINK_EYE_H / 2 + gy;

    uint16_t fg_be = (uint16_t)((COLOR_WHITE >> 8) | (COLOR_WHITE << 8));
    uint16_t bg_be = 0x0000;

    // 上まぶたライン: cy - lid_cut より上を水平に黒く隠すことで可愛いジト目(半目)になる
    int lid_y = cy - lid_cut;

    for (int row = 0; row < THINK_EYE_H; row++) {
        int dy = row - cy;
        bool below_lid = (row >= lid_y);
        int half_w = -1;
        if (below_lid && ry > 0) {
            float t = 1.0f - (float)(dy * dy) / (float)(ry * ry);
            if (t > 0.0f) half_w = (int)(rx * sqrtf(t));
        }
        int xl = cx - half_w;
        int xr = cx + half_w;
        for (int col = 0; col < THINK_EYE_W; col++) {
            bool in = (half_w >= 0 && col >= xl && col <= xr);
            s_think_eye_canvas[row * THINK_EYE_W + col] = in ? fg_be : bg_be;
        }
    }

    lcd_set_window(spi, x0, y0, x0 + THINK_EYE_W - 1, y0 + THINK_EYE_H - 1);
    gpio_set_level(LCD_DC_PIN, 1);
    spi_transaction_t t = {
        .length = (size_t)(THINK_EYE_W * THINK_EYE_H) * 2 * 8,
        .tx_buffer = s_think_eye_canvas
    };
    spi_device_polling_transmit(spi, &t);
}

static void draw_think_mouth_box(spi_device_handle_t spi, int gx)
{
    int x0 = MOUTH_CX - THINK_MOUTH_W / 2;
    int y0 = MOUTH_Y - THINK_MOUTH_H / 2;
    int cx = THINK_MOUTH_W / 2 + (gx / 2);
    int cy = THINK_MOUTH_H / 2;

    uint16_t fg_be = (uint16_t)((COLOR_WHITE >> 8) | (COLOR_WHITE << 8));
    memset(s_think_mouth_canvas, 0, sizeof(s_think_mouth_canvas));

    // 「うーん…」と考え込む小さなゆるやか波口 (幅 28px, 太さ 4px)
    const int half_len = 14;
    for (int dx = -half_len; dx <= half_len; dx++) {
        float u = (float)dx / (float)half_len; // -1.0 .. +1.0
        int dy = (int)roundf(sinf(u * (float)M_PI) * 2.2f);
        int px = cx + dx;
        for (int th = -2; th <= 1; th++) {
            int py = cy + dy + th;
            if (px >= 0 && px < THINK_MOUTH_W && py >= 0 && py < THINK_MOUTH_H) {
                s_think_mouth_canvas[py * THINK_MOUTH_W + px] = fg_be;
            }
        }
    }

    lcd_set_window(spi, x0, y0, x0 + THINK_MOUTH_W - 1, y0 + THINK_MOUTH_H - 1);
    gpio_set_level(LCD_DC_PIN, 1);
    spi_transaction_t t = {
        .length = (size_t)(THINK_MOUTH_W * THINK_MOUTH_H) * 2 * 8,
        .tx_buffer = s_think_mouth_canvas
    };
    spi_device_polling_transmit(spi, &t);
}

void display_draw_thinking(spi_device_handle_t spi, int64_t now_ms)
{
    if (s_thinking_active && (now_ms - s_thinking_last_ms) < 33) {
        return;
    }
    s_thinking_last_ms = now_ms;

    lcd_lock();

    if (!s_thinking_active) {
        s_thinking_active = true;
        s_mood_active = false;
        // 目・ほっぺ・口のみ綺麗にクリア (左右マージン x<=55 / じゃんけん手カード x>=260 とは完全非干渉!)
        display_fill_rect_internal(spi, 58, 56, 200, 54, COLOR_BLACK);
        display_fill_rect_internal(spi, CHEEK_L_X - ANIM_CHEEK_W / 2, ANIM_CHEEK_Y0, ANIM_CHEEK_W, ANIM_CHEEK_H, COLOR_BLACK);
        display_fill_rect_internal(spi, CHEEK_R_X - ANIM_CHEEK_W / 2, ANIM_CHEEK_Y0, ANIM_CHEEK_W, ANIM_CHEEK_H, COLOR_BLACK);
        display_fill_rect_internal(spi, MOUTH_CX - 38, MOUTH_Y - 12, 76, 24, COLOR_BLACK);
        g_tilt_f = 0.0f;
        g_prev_tilt_f = 0.0f;
    }

    // 1. 視線: 右上をじっくり見つめて考える → 左上へスーッと移してじっくり考える
    float phase = (float)(now_ms % 3200) / 3200.0f * 2.0f * (float)M_PI;
    float eased = tanhf(sinf(phase) * 2.2f);  // 端でじっくり止まるイージング
    int gx = (int)(eased * 10.0f);            // 左右 -10..+10px
    int gy = -4;                              // 少し上目づかい

    // 2. まぶた: 普段は可愛い半目(ジト目: 上40%カット)、たまにさらに少し細めて「うーん…」
    float lid_breath = sinf((float)(now_ms % 1800) / 1800.0f * 2.0f * (float)M_PI);
    int lid_cut = 3 + (int)(lid_breath * 1.5f); // cy-3付近で上まぶた水平カット → 半目ジト目

    // 3. 左右のジト目・連動ほっぺた・「うーん…」波口をちらつきゼロの一括SPI転送で描画
    draw_think_jitome_box(spi, EYE_L_X, EYE_Y, gx, gy, 21, 21, lid_cut);
    draw_think_jitome_box(spi, EYE_R_X, EYE_Y, gx, gy, 21, 21, lid_cut);

    // ほっぺたも視線の左右移動・首かしげ・呼吸に付随して自然に揺れる!
    int cheek_dx = (int)roundf(eased * 4.0f);                           // 左右 -4..+4px
    int l_cheek_dy = (int)roundf(2.5f - eased * 2.5f + lid_breath * 1.0f); // 左側: 右見上げ時に下がる
    int r_cheek_dy = (int)roundf(2.5f + eased * 2.5f + lid_breath * 1.0f); // 右側: 対称にわずかに上下
    draw_anim_cheek_box(spi, CHEEK_L_X, cheek_dx, l_cheek_dy, CHEEK_R, CHEEK_R);
    draw_anim_cheek_box(spi, CHEEK_R_X, cheek_dx, r_cheek_dy, CHEEK_R, CHEEK_R);

    draw_think_mouth_box(spi, gx);

    lcd_unlock();
}

void display_clear_thinking_ex(spi_device_handle_t spi, bool restore_face)
{
    if (!s_thinking_active) return;
    s_thinking_active = false;
    lcd_lock();
    g_tilt_f = 0.0f;
    g_prev_tilt_f = 0.0f;
    g_prev_tilt_f_mouth = 0.0f;
    g_prev_eye_h = EYE_H;
    g_tilt_changed = false;
    // 考え中アニメで左右・上下にズレたほっぺたの残像を必ず完全消去!
    display_fill_rect_internal(spi, CHEEK_L_X - ANIM_CHEEK_W / 2, ANIM_CHEEK_Y0, ANIM_CHEEK_W, ANIM_CHEEK_H, COLOR_BLACK);
    display_fill_rect_internal(spi, CHEEK_R_X - ANIM_CHEEK_W / 2, ANIM_CHEEK_Y0, ANIM_CHEEK_W, ANIM_CHEEK_H, COLOR_BLACK);
    draw_cheeks(spi);
    if (restore_face) {
        display_fill_rect_internal(spi, 58, 56, 200, 54, COLOR_BLACK);
        display_fill_rect_internal(spi, MOUTH_CX - 38, MOUTH_Y - 12, 76, 24, COLOR_BLACK);
        display_draw_eyes(spi, 100);
        display_draw_mouth(spi, false);
    }
    lcd_unlock();
}

void display_clear_thinking(spi_device_handle_t spi)
{
    display_clear_thinking_ex(spi, true);
}

// ══════════════════════════════════════════════════════════════
//  バッテリー残量ステータスアイコン (画面右上: WiFi アイコンの右隣)
//  x=282..317, y=0..21 (36x22 キャンバス一括転送 → ちらつき 0%)
// ══════════════════════════════════════════════════════════════

static inline uint16_t to_be565(uint16_t c)
{
    return (uint16_t)((c >> 8) | (c << 8));
}

static inline void canvas_px(uint16_t *buf, int cw, int ch, int x, int y, uint16_t col_be)
{
    if (x >= 0 && x < cw && y >= 0 && y < ch) {
        buf[y * cw + x] = col_be;
    }
}

static void canvas_rect(uint16_t *buf, int cw, int ch, int x, int y, int w, int h, uint16_t col_be)
{
    for (int py = y; py < y + h; py++) {
        if (py < 0 || py >= ch) continue;
        for (int px = x; px < x + w; px++) {
            if (px >= 0 && px < cw) buf[py * cw + px] = col_be;
        }
    }
}

static void canvas_circle(uint16_t *buf, int cw, int ch, int cx, int cy, int r, uint16_t col_be)
{
    int r2 = r * r;
    for (int dy = -r; dy <= r; dy++) {
        int py = cy + dy;
        if (py < 0 || py >= ch) continue;
        for (int dx = -r; dx <= r; dx++) {
            if (dx * dx + dy * dy <= r2) {
                int px = cx + dx;
                if (px >= 0 && px < cw) buf[py * cw + px] = col_be;
            }
        }
    }
}

static void canvas_line(uint16_t *buf, int cw, int ch, int x0, int y0, int x1, int y1, int thick, uint16_t col_be)
{
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    while (1) {
        if (thick <= 1) {
            canvas_px(buf, cw, ch, x0, y0, col_be);
        } else {
            canvas_rect(buf, cw, ch, x0, y0, thick, thick, col_be);
        }
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

static void spi_blit(spi_device_handle_t spi, int x0, int y0, int w, int h, const uint16_t *buf)
{
    lcd_set_window(spi, x0, y0, x0 + w - 1, y0 + h - 1);
    gpio_set_level(LCD_DC_PIN, 1);
    spi_transaction_t t = {
        .length = (size_t)(w * h) * 2 * 8,
        .tx_buffer = buf
    };
    spi_device_polling_transmit(spi, &t);
}

static bool s_clock_inited = false;
static bool s_clock_valid  = false;
static int  s_clock_mon    = 1;
static int  s_clock_day    = 1;
static int  s_clock_wday   = 0;
static int  s_clock_h      = 0;
static int  s_clock_m      = 0;

static void canvas_draw_ascii_scaled(uint16_t *buf, int cw, int ch,
                                     int x0, int y0, const char *str,
                                     int scale, uint16_t fg_be)
{
    int cx = x0;
    while (*str) {
        unsigned char c = (unsigned char)*str++;
        if (c > 127) c = ' ';
        for (int r = 0; r < 8; r++) {
            uint8_t line = font8x8_basic[c][r];
            for (int col = 0; col < 8; col++) {
                if ((line >> col) & 1) {
                    canvas_rect(buf, cw, ch,
                                cx + col * scale, y0 + r * scale,
                                scale, scale, fg_be);
                }
            }
        }
        cx += 8 * scale;
    }
}

static void canvas_draw_wday_kanji8x8(uint16_t *buf, int cw, int ch,
                                      int x0, int y0, int wday, uint16_t fg_be)
{
    // 日(0), 月(1), 火(2), 水(3), 木(4), 金(5), 土(6) のくっきり 8x8 ビットマップ (MSB=左端)
    static const uint8_t k_wday_bmp[7][8] = {
        {0x7E, 0x42, 0x42, 0x7E, 0x42, 0x42, 0x7E, 0x00}, // 日
        {0x3E, 0x22, 0x3E, 0x22, 0x3E, 0x22, 0x42, 0x86}, // 月
        {0x10, 0x92, 0x54, 0x10, 0x10, 0x28, 0x44, 0x82}, // 火
        {0x10, 0x12, 0xF4, 0x18, 0x28, 0x44, 0x92, 0x30}, // 水
        {0x10, 0x10, 0xFE, 0x10, 0x38, 0x54, 0x92, 0x10}, // 木
        {0x10, 0x28, 0x44, 0xBE, 0x10, 0x7C, 0x54, 0xFE}, // 金
        {0x10, 0x10, 0x7C, 0x10, 0x10, 0x10, 0xFE, 0x00}, // 土
    };
    if (wday < 0 || wday > 6) wday = 0;
    for (int r = 0; r < 8; r++) {
        uint8_t row = k_wday_bmp[wday][r];
        for (int c = 0; c < 8; c++) {
            if ((row >> (7 - c)) & 1) {
                canvas_rect(buf, cw, ch, x0 + c, y0 + r, 1, 1, fg_be);
            }
        }
    }
}

static void overlay_clock_on_canvas(uint16_t *buf, int cw, int ch,
                                    int ox, int oy, bool draw_bg)
{
    (void)s_clock_mon;
    (void)s_clock_day;
    (void)s_clock_wday;
    (void)canvas_draw_wday_kanji8x8;
    if (!s_clock_inited) return;
    if (draw_bg) {
        // シーン背景の上でもくっきり読める左詰めスリム角丸ダークバッジ (x=4..87, y=2..20)
        canvas_rect(buf, cw, ch, 5 - ox, 2 - oy, 82, 19, 0x0000);
        canvas_rect(buf, cw, ch, 4 - ox, 3 - oy, 84, 17, 0x0000);
    }
    if (s_clock_valid) {
        char hm[8];
        snprintf(hm, sizeof(hm), "%02d:%02d", s_clock_h % 24, s_clock_m % 60);
        // 時:分 のみ左詰めでくっきり scale=2 (16px高、日付非表示ですっきり)
        canvas_draw_ascii_scaled(buf, cw, ch, 6 - ox, 3 - oy, hm, 2, to_be565(0xE7FF));
    } else {
        canvas_draw_ascii_scaled(buf, cw, ch, 6 - ox, 3 - oy, "--:--", 2, to_be565(COLOR_GRAY));
    }
}

static void display_draw_clock_internal(spi_device_handle_t spi)
{
    if (!s_clock_inited) return;
    // 84x19 キャンバス一括転送 (x=4..87, y=2..20 -> 1596px <= 3600px, ちらつき 0%)
    const int cw = 84, ch = 19;
    memset(s_think_eye_canvas, 0, (size_t)(cw * ch) * 2);
    overlay_clock_on_canvas(s_think_eye_canvas, cw, ch, 4, 2, false);
    spi_blit(spi, 4, 2, cw, ch, s_think_eye_canvas);
}

void display_draw_clock(spi_device_handle_t spi, int month, int day, int wday, int hour, int min, bool valid)
{
    // 画面左上詰め (x=4..87, y=2..32 — 録音赤丸 x=92..109、左目 y>=56、サーバーアイコン x>=222 と完全非干渉!)
    lcd_lock();
    s_clock_inited = true;
    s_clock_valid  = valid;
    s_clock_mon    = month;
    s_clock_day    = day;
    s_clock_wday   = wday;
    s_clock_h      = hour;
    s_clock_m      = min;
    display_draw_clock_internal(spi);
    lcd_unlock();
}

void display_draw_timer_badge(spi_device_handle_t spi, int mode, const char *text)
{
    // 80x19 キャンバス (x=114..193, y=2..20 — 録音赤丸 x=92..109 と カメラアイコン x=196..219 の間の空き領域)
    // mode: 0=非表示, 1=タイマー(シアン＋目覚まし時計アイコン), 2=ストップウォッチ(ライム＋ストップウォッチアイコン),
    //       3=アラーム/お知らせ予約(ゴールド＋目覚まし時計アイコン)
    const int cw = 80, ch = 19;
    lcd_lock();
    memset(s_think_eye_canvas, 0, (size_t)(cw * ch) * 2);

    if (mode != 0 && text && text[0]) {
        uint16_t c_bg = to_be565(mode == 1 ? 0x0192 : (mode == 2 ? 0x0260 : 0x41C0));
        uint16_t c_bd = to_be565(mode == 1 ? 0x07FF : (mode == 2 ? 0x07E0 : 0xFD20));
        uint16_t c_fg = to_be565(COLOR_WHITE);
        uint16_t c_gold  = to_be565(0xFFE0);
        uint16_t c_red   = to_be565(0xF800);
        uint16_t c_black = 0x0000;

        int len = (int)strlen(text);
        int text_w = len * 8;
        const int icon_w = 13;
        const int icon_gap = 4;
        int pill_w = 5 + icon_w + icon_gap + text_w + 5;
        if (pill_w > cw - 2) pill_w = cw - 2;
        int px = (cw - pill_w) / 2;

        // 角丸ピル背景 & 枠線
        canvas_rect(s_think_eye_canvas, cw, ch, px + 1, 2, pill_w - 2, 15, c_bg);
        canvas_rect(s_think_eye_canvas, cw, ch, px + 1, 1, pill_w - 2, 1, c_bd);
        canvas_rect(s_think_eye_canvas, cw, ch, px + 1, 17, pill_w - 2, 1, c_bd);
        canvas_rect(s_think_eye_canvas, cw, ch, px, 2, 1, 15, c_bd);
        canvas_rect(s_think_eye_canvas, cw, ch, px + pill_w - 1, 2, 1, 15, c_bd);

        // 時計 / ストップウォッチ / 目覚ましアイコン (13x13, 中心 cx, cy)
        int ix = px + 5;
        int cx = ix + 6;
        int cy = 10;
        uint16_t c_ring   = (mode == 3) ? c_gold : c_bd;
        uint16_t c_accent = (mode == 1) ? c_gold : ((mode == 2) ? c_fg : c_red);

        if (mode == 2) {
            // ストップウォッチ: 上部リューズボタン＋右斜めラップボタン
            canvas_px(s_think_eye_canvas, cw, ch, cx, cy - 6, c_accent);
            canvas_rect(s_think_eye_canvas, cw, ch, cx - 2, cy - 7, 5, 1, c_accent);
            canvas_px(s_think_eye_canvas, cw, ch, cx + 4, cy - 4, c_accent);
            canvas_px(s_think_eye_canvas, cw, ch, cx + 5, cy - 5, c_accent);
        } else {
            // タイマー／アラーム: 左右のかわいいツインベル＋小さな足
            canvas_rect(s_think_eye_canvas, cw, ch, cx - 5, cy - 6, 3, 2, c_accent);
            canvas_px(s_think_eye_canvas, cw, ch, cx - 4, cy - 7, c_accent);
            canvas_rect(s_think_eye_canvas, cw, ch, cx + 3, cy - 6, 3, 2, c_accent);
            canvas_px(s_think_eye_canvas, cw, ch, cx + 4, cy - 7, c_accent);
            canvas_px(s_think_eye_canvas, cw, ch, cx - 4, cy + 5, c_ring);
            canvas_px(s_think_eye_canvas, cw, ch, cx + 4, cy + 5, c_ring);
        }

        // 丸い文字盤リング＋黒背景
        canvas_circle(s_think_eye_canvas, cw, ch, cx, cy, 5, c_ring);
        canvas_circle(s_think_eye_canvas, cw, ch, cx, cy, 4, c_black);

        // 文字盤の針 (秒の偶奇／4拍でチクタク動く!)
        int sec_dig = (len > 0 && text[len - 1] >= '0' && text[len - 1] <= '9') ? (text[len - 1] - '0') : 0;
        if (mode == 2) {
            static const int sw_dx[4] = {  0,  3,  0, -3 };
            static const int sw_dy[4] = { -3,  0,  3,  0 };
            int d = sec_dig & 3;
            canvas_line(s_think_eye_canvas, cw, ch, cx, cy, cx + sw_dx[d], cy + sw_dy[d], 1, c_gold);
            canvas_px(s_think_eye_canvas, cw, ch, cx, cy, c_fg);
        } else {
            // 12時方向の長い針
            canvas_rect(s_think_eye_canvas, cw, ch, cx, cy - 3, 1, 4, c_fg);
            // もう1本の針 (タイマー時は1秒ごとに2時⇔3時でチクタク!)
            if (mode == 1 && (sec_dig & 1)) {
                canvas_line(s_think_eye_canvas, cw, ch, cx, cy, cx + 2, cy - 2, 1, c_gold);
            } else {
                canvas_rect(s_think_eye_canvas, cw, ch, cx, cy, 3, 1, c_gold);
            }
            canvas_px(s_think_eye_canvas, cw, ch, cx, cy, c_fg);
        }

        // 時刻テキスト (MM:SS / HH:MM)
        canvas_draw_ascii_scaled(s_think_eye_canvas, cw, ch, ix + icon_w + icon_gap, 6, text, 1, c_fg);
    }

    spi_blit(spi, 114, 2, cw, ch, s_think_eye_canvas);
    lcd_unlock();
}

static void display_draw_camera_icon_internal(spi_device_handle_t spi, int status)
{
    // 24x22 キャンバス (x=196..219, y=0..21 — サーバーアイコン x=222..245 のすぐ左隣!)
    // status: 0=未使用(完全非表示), 1=顔認識中(シアン＋緑LED), 2=高速ゲーム/視覚スナップ(白枠＋シアンレンズ＋赤LIVE LED)
    const int cw = 24, ch = 22;
    s_cam_icon_status = status;
    memset(s_think_eye_canvas, 0, (size_t)(cw * ch) * 2);

    if (status > 0) {
        uint16_t c_body = to_be565(status == 2 ? COLOR_WHITE : 0xAD55);
        uint16_t c_fill = to_be565(status == 2 ? 0x0250 : 0x18E3);
        uint16_t c_lens = to_be565(0x07FF); // 明るいシアンレンズ
        uint16_t c_led  = to_be565(status == 2 ? 0xF800 : COLOR_LIME); // 高速/撮影=赤LIVE, 顔認識=緑
        uint16_t c_wht  = to_be565(COLOR_WHITE);

        // カメラ上部のファインダー突起
        canvas_rect(s_think_eye_canvas, cw, ch, 8, 4, 8, 2, c_body);
        // カメラ本体 (x=2..21, y=6..18)
        canvas_rect(s_think_eye_canvas, cw, ch, 2, 6, 20, 13, c_body);
        canvas_rect(s_think_eye_canvas, cw, ch, 4, 8, 16, 9, c_fill);
        // レンズ (中央) + ハイライト
        canvas_circle(s_think_eye_canvas, cw, ch, 12, 12, 4, c_lens);
        canvas_circle(s_think_eye_canvas, cw, ch, 12, 12, 2, c_fill);
        canvas_px(s_think_eye_canvas, cw, ch, 11, 11, c_wht);
        // 稼働中インジケータ LED (本体右上)
        canvas_rect(s_think_eye_canvas, cw, ch, 17, 8, 2, 2, c_led);
    }
    spi_blit(spi, 196, 0, cw, ch, s_think_eye_canvas);
}

void display_draw_camera_icon(spi_device_handle_t spi, int status)
{
    lcd_lock();
    display_draw_camera_icon_internal(spi, status);
    lcd_unlock();
}

void display_draw_server_icon(spi_device_handle_t spi, int mode)
{
    // 24x22 キャンバス (x=222..245, y=0..21 — WiFiアイコンの左隣!)
    const int cw = 24, ch = 22;
    lcd_lock();
    memset(s_think_eye_canvas, 0, (size_t)(cw * ch) * 2);

    uint16_t c_border = to_be565(mode == 0 ? COLOR_GRAY : (mode == 3 ? 0xF800 : (mode == 2 ? 0x07FF : COLOR_LIME)));
    uint16_t c_fill   = to_be565(mode == 0 ? 0x2104     : (mode == 3 ? 0x5000 : (mode == 2 ? 0x039F : 0x03A0)));
    uint16_t c_led    = to_be565(mode == 0 ? 0xF800     : (mode == 3 ? 0xFFE0 : (mode == 2 ? 0x07FF : 0x07E0)));
    uint16_t c_white  = to_be565(COLOR_WHITE);
    uint16_t c_red    = to_be565(0xF800);
    uint16_t c_yellow = to_be565(0xFFE0);

    // サーバーラック 2段アイコン (x=3..20, 上段 y=4..10, 下段 y=12..18)
    // 上段ボックス
    canvas_rect(s_think_eye_canvas, cw, ch, 3, 4, 18, 7, c_fill);
    canvas_rect(s_think_eye_canvas, cw, ch, 3, 4, 18, 1, c_border);
    canvas_rect(s_think_eye_canvas, cw, ch, 3, 10, 18, 1, c_border);
    canvas_rect(s_think_eye_canvas, cw, ch, 3, 4, 1, 7, c_border);
    canvas_rect(s_think_eye_canvas, cw, ch, 20, 4, 1, 7, c_border);
    canvas_rect(s_think_eye_canvas, cw, ch, 6, 7, 6, 1, c_white);
    canvas_rect(s_think_eye_canvas, cw, ch, 16, 6, 2, 2, c_led);

    // 下段ボックス
    canvas_rect(s_think_eye_canvas, cw, ch, 3, 12, 18, 7, c_fill);
    canvas_rect(s_think_eye_canvas, cw, ch, 3, 12, 18, 1, c_border);
    canvas_rect(s_think_eye_canvas, cw, ch, 3, 18, 18, 1, c_border);
    canvas_rect(s_think_eye_canvas, cw, ch, 3, 12, 1, 7, c_border);
    canvas_rect(s_think_eye_canvas, cw, ch, 20, 12, 1, 7, c_border);
    canvas_rect(s_think_eye_canvas, cw, ch, 6, 15, 6, 1, c_white);
    canvas_rect(s_think_eye_canvas, cw, ch, 16, 14, 2, 2, c_led);

    // 未接続時は右下に赤い×マーク、サーバーエラー時(mode=3)は赤丸＋黄色の「!」バッジ
    if (mode == 0) {
        canvas_line(s_think_eye_canvas, cw, ch, 13, 11, 21, 19, 2, c_red);
        canvas_line(s_think_eye_canvas, cw, ch, 21, 11, 13, 19, 2, c_red);
    } else if (mode == 3) {
        canvas_circle(s_think_eye_canvas, cw, ch, 18, 15, 5, c_red);
        canvas_rect(s_think_eye_canvas, cw, ch, 17, 11, 2, 5, c_yellow);
        canvas_rect(s_think_eye_canvas, cw, ch, 17, 17, 2, 2, c_yellow);
    }

    spi_blit(spi, 222, 0, cw, ch, s_think_eye_canvas);
    lcd_unlock();
}

// ── バッテリーアイコン内表示用の大きく太い 6x9 ボールド数字フォント ('0'-'9', 'U','S','B' — %なしで見やすく!) ──
static const uint8_t *get_bat_glyph6x9(char c, int *out_w)
{
    // MSB(bit5)=左端 .. bit0=右端 (6px幅, '1'のみ5px幅)
    static const uint8_t g_0[9] = {0x1E, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x1E};
    static const uint8_t g_1[9] = {0x0C, 0x1C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x1E};
    static const uint8_t g_2[9] = {0x1E, 0x33, 0x03, 0x06, 0x0C, 0x18, 0x30, 0x33, 0x3F};
    static const uint8_t g_3[9] = {0x1E, 0x33, 0x03, 0x03, 0x1E, 0x03, 0x03, 0x33, 0x1E};
    static const uint8_t g_4[9] = {0x06, 0x0E, 0x1E, 0x36, 0x36, 0x3F, 0x06, 0x06, 0x06};
    static const uint8_t g_5[9] = {0x3F, 0x30, 0x30, 0x3E, 0x03, 0x03, 0x03, 0x33, 0x1E};
    static const uint8_t g_6[9] = {0x1E, 0x33, 0x30, 0x3E, 0x33, 0x33, 0x33, 0x33, 0x1E};
    static const uint8_t g_7[9] = {0x3F, 0x33, 0x03, 0x06, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C};
    static const uint8_t g_8[9] = {0x1E, 0x33, 0x33, 0x33, 0x1E, 0x33, 0x33, 0x33, 0x1E};
    static const uint8_t g_9[9] = {0x1E, 0x33, 0x33, 0x33, 0x1F, 0x03, 0x03, 0x33, 0x1E};
    static const uint8_t g_U[9] = {0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x1E};
    static const uint8_t g_S[9] = {0x1E, 0x33, 0x30, 0x1C, 0x06, 0x03, 0x03, 0x33, 0x1E};
    static const uint8_t g_B[9] = {0x3E, 0x33, 0x33, 0x33, 0x3E, 0x33, 0x33, 0x33, 0x3E};

    *out_w = 6;
    switch (c) {
        case '0': return g_0;
        case '1': *out_w = 5; return g_1;
        case '2': return g_2;
        case '3': return g_3;
        case '4': return g_4;
        case '5': return g_5;
        case '6': return g_6;
        case '7': return g_7;
        case '8': return g_8;
        case '9': return g_9;
        case 'U': return g_U;
        case 'S': return g_S;
        case 'B': return g_B;
        default:  *out_w = 3; return NULL;
    }
}

static int measure_bat_text_w(const char *s)
{
    int w = 0;
    for (int i = 0; s[i]; i++) {
        int gw = 0;
        get_bat_glyph6x9(s[i], &gw);
        if (i > 0) w += 1;
        w += gw;
    }
    return w;
}

static void draw_bat_text(uint16_t *buf, int cw, int ch, int x0, int y0,
                          const char *s, uint16_t fg_be, uint16_t outline_be)
{
    // 1px 黒フチ付き 6x9 ボールド数字（%記号なしで大きくクッキリ表示！）
    int cx = x0;
    for (int i = 0; s[i]; i++) {
        int gw = 0;
        const uint8_t *g = get_bat_glyph6x9(s[i], &gw);
        if (g) {
            int msb = (gw == 5) ? 4 : 5;
            for (int r = 0; r < 9; r++) {
                for (int c = 0; c < gw; c++) {
                    if ((g[r] >> (msb - c)) & 1) {
                        int px = cx + c, py = y0 + r;
                        canvas_rect(buf, cw, ch, px - 1, py, 1, 1, outline_be);
                        canvas_rect(buf, cw, ch, px + 1, py, 1, 1, outline_be);
                        canvas_rect(buf, cw, ch, px, py - 1, 1, 1, outline_be);
                        canvas_rect(buf, cw, ch, px, py + 1, 1, 1, outline_be);
                    }
                }
            }
        }
        cx += gw + 1;
    }
    cx = x0;
    for (int i = 0; s[i]; i++) {
        int gw = 0;
        const uint8_t *g = get_bat_glyph6x9(s[i], &gw);
        if (g) {
            int msb = (gw == 5) ? 4 : 5;
            for (int r = 0; r < 9; r++) {
                for (int c = 0; c < gw; c++) {
                    if ((g[r] >> (msb - c)) & 1) {
                        canvas_rect(buf, cw, ch, cx + c, y0 + r, 1, 1, fg_be);
                    }
                }
            }
        }
        cx += gw + 1;
    }
}

static void draw_mini_bolt(uint16_t *buf, int cw, int ch, int ox, int oy, uint16_t col_be)
{
    // バッテリー内にぴったり収まる 7x11px サンダーマーク (⚡)
    static const uint8_t k_bolt[11] = {
        0x18, // ...##..
        0x1C, // ..###..
        0x0E, // .###...
        0x07, // ###....
        0x3F, // ######.
        0x7F, // #######
        0x78, // ...####
        0x38, // ...###.
        0x1C, // ..###..
        0x0C, // ..##...
        0x04, // ..#....
    };
    for (int r = 0; r < 11; r++) {
        for (int c = 0; c < 7; c++) {
            if ((k_bolt[r] >> c) & 1) {
                canvas_rect(buf, cw, ch, ox + c, oy + r, 1, 1, col_be);
            }
        }
    }
}

void display_draw_battery_icon(spi_device_handle_t spi, int pct, bool charging, bool vbus, bool battery_present)
{
    // 40x22 キャンバス (x=279..318, y=0..21 — WiFiアイコン x=250..277 と完全非干渉、1行スリム表示!)
    // バッテリー本体の中に残量%(5x7黒フチ文字)と充電中サンダーマーク(⚡)をスマートに統合表示
    const int cw = 40, ch = 22;
    lcd_lock();
    memset(s_think_eye_canvas, 0, (size_t)(cw * ch) * 2);

    uint16_t c_black  = to_be565(COLOR_BLACK);
    uint16_t c_white  = to_be565(COLOR_WHITE);
    uint16_t c_dim    = to_be565(0x2945);
    uint16_t c_green  = to_be565(0x05A0); // 白文字が映える鮮やかなグリーン
    uint16_t c_chg_g  = to_be565(0x0660); // 充電中グリーン
    uint16_t c_yellow = to_be565(0xFFE0);
    uint16_t c_orange = to_be565(0xEA60);
    uint16_t c_red    = to_be565(0xD800);
    uint16_t c_cyan   = to_be565(0x059F);

    // 充電中判定: 充電電流あり または USB(VBUS)給電中 (ケーブルを外すと即 false → サンダーマーク消去)
    bool show_bolt = charging || vbus;

    // 電池本体枠: x=1..36 (幅36), y=3..19 (高さ17), 端子突起: x=37..39, y=8..14
    // 内部領域: x=3..34 (幅32), y=5..17 (高さ13)
    uint16_t border_col = show_bolt ? c_yellow : c_white;
    canvas_rect(s_think_eye_canvas, cw, ch, 1, 3, 36, 1, border_col);
    canvas_rect(s_think_eye_canvas, cw, ch, 1, 19, 36, 1, border_col);
    canvas_rect(s_think_eye_canvas, cw, ch, 1, 3, 1, 17, border_col);
    canvas_rect(s_think_eye_canvas, cw, ch, 36, 3, 1, 17, border_col);
    canvas_rect(s_think_eye_canvas, cw, ch, 37, 8, 3, 7, border_col);
    // 内部ダーク背景
    canvas_rect(s_think_eye_canvas, cw, ch, 3, 5, 32, 13, c_dim);

    char pct_str[8] = "";
    if (battery_present && pct >= 0) {
        if (pct > 100) pct = 100;
        int fill_w = (pct * 32 + 50) / 100;
        if (pct > 0 && fill_w < 1) fill_w = 1;
        if (fill_w > 32) fill_w = 32;

        uint16_t fill_col = c_green;
        if (show_bolt)     fill_col = c_chg_g;
        else if (pct < 20) fill_col = c_red;
        else if (pct < 45) fill_col = c_orange;

        if (fill_w > 0) {
            canvas_rect(s_think_eye_canvas, cw, ch, 3, 5, fill_w, 13, fill_col);
        }
        // % 記号なしで大きく見やすく数字のみ表示 (例: "100", "85")
        snprintf(pct_str, sizeof(pct_str), "%d", pct);
    } else if (vbus) {
        canvas_rect(s_think_eye_canvas, cw, ch, 3, 5, 32, 13, c_cyan);
        snprintf(pct_str, sizeof(pct_str), "USB");
    }

    // バッテリーアイコン内部 (x=3..34, 幅32, y=5..17, 高13) に 6x9 ボールド数字 (+ 充電時は⚡) を中央配置
    int text_w = pct_str[0] ? measure_bat_text_w(pct_str) : 0;
    if (show_bolt) {
        const int bolt_w = 7;
        int gap = 2;
        int total_w = text_w + (text_w > 0 ? gap : 0) + bolt_w;
        int start_x = 3 + (32 - total_w) / 2;
        if (start_x < 3) start_x = 3;
        if (text_w > 0) {
            draw_bat_text(s_think_eye_canvas, cw, ch, start_x, 7, pct_str, c_white, c_black);
        }
        int bx = start_x + text_w + (text_w > 0 ? gap : 0);
        // 黒フチ付き黄色サンダーマーク (⚡)
        draw_mini_bolt(s_think_eye_canvas, cw, ch, bx - 1, 6, c_black);
        draw_mini_bolt(s_think_eye_canvas, cw, ch, bx + 1, 6, c_black);
        draw_mini_bolt(s_think_eye_canvas, cw, ch, bx, 5, c_black);
        draw_mini_bolt(s_think_eye_canvas, cw, ch, bx, 7, c_black);
        draw_mini_bolt(s_think_eye_canvas, cw, ch, bx, 6, c_yellow);
    } else if (text_w > 0) {
        int start_x = 3 + (32 - text_w) / 2;
        draw_bat_text(s_think_eye_canvas, cw, ch, start_x, 7, pct_str, c_white, c_black);
    }

    spi_blit(spi, 279, 0, cw, ch, s_think_eye_canvas);
    lcd_unlock();
}

// ══════════════════════════════════════════════════════════════
//  気分 (Mood) アニメーション:
//  HAPPY (笑顔) / SAD (涙ぽろぽろ) / ANGRY (怒り眉＋💢) / WHISTLE (口笛♪)
// ══════════════════════════════════════════════════════════════

static display_mood_t s_mood_last   = DISPLAY_MOOD_NORMAL;
static int64_t        s_mood_last_ms = 0;

static void draw_mood_eyes_happy(spi_device_handle_t spi, int box_cx, int box_cy, int bounce_y)
{
    // プレビュー採用デザイン C: すっきり綺麗な真円弧のにっこり目 (◠ ◠)
    uint16_t fg_be = to_be565(COLOR_WHITE);
    memset(s_think_eye_canvas, 0, sizeof(s_think_eye_canvas));
    int cx = THINK_EYE_W / 2;
    int cy = THINK_EYE_H / 2 + bounce_y;

    for (int dx = -18; dx <= 18; dx++) {
        float u = (float)dx / 18.0f;
        float s = 1.0f - u * u;
        int dy = -(int)roundf(12.0f * sqrtf(s > 0.0f ? s : 0.0f)) + 6;
        canvas_circle(s_think_eye_canvas, THINK_EYE_W, THINK_EYE_H, cx + dx, cy + dy, 3, fg_be);
    }
    spi_blit(spi, box_cx - THINK_EYE_W / 2, box_cy - THINK_EYE_H / 2,
             THINK_EYE_W, THINK_EYE_H, s_think_eye_canvas);
}

static void canvas_thick_line(uint16_t *buf, int cw, int ch, int x0, int y0, int x1, int y1, int r, uint16_t col_be)
{
    int steps = abs(x1 - x0);
    if (abs(y1 - y0) > steps) steps = abs(y1 - y0);
    if (steps < 1) steps = 1;
    steps *= 2;
    for (int i = 0; i <= steps; i++) {
        float t = (float)i / (float)steps;
        int x = (int)roundf((float)x0 + (float)(x1 - x0) * t);
        int y = (int)roundf((float)y0 + (float)(y1 - y0) * t);
        canvas_circle(buf, cw, ch, x, y, r, col_be);
    }
}

static void draw_mood_eyes_sad(spi_device_handle_t spi, int box_cx, int box_cy, bool is_left, int64_t now_ms)
{
    // プレビュー採用デザイン S1: ぎゅっと閉じた > < えーん泣き顔 ＋ ぽろぽろ水色しずく涙
    uint16_t fg_be    = to_be565(COLOR_WHITE);
    uint16_t tear_be  = to_be565(0x6F3F); // やさしい水色しずく
    uint16_t tear2_be = to_be565(0x2E5F); // 濃い水色しずく
    memset(s_think_eye_canvas, 0, sizeof(s_think_eye_canvas));

    int cx = THINK_EYE_W / 2;
    int cy = THINK_EYE_H / 2;
    int quiver = (int)roundf(sinf((float)(now_ms % 600) / 600.0f * 2.0f * (float)M_PI) * 1.0f);

    if (is_left) {
        // 左目: ぎゅっと閉じた「>」
        canvas_thick_line(s_think_eye_canvas, THINK_EYE_W, THINK_EYE_H, cx - 16, cy - 12 + quiver, cx + 14, cy + quiver, 3, fg_be);
        canvas_thick_line(s_think_eye_canvas, THINK_EYE_W, THINK_EYE_H, cx + 14, cy + quiver, cx - 16, cy + 12 + quiver, 3, fg_be);
        // 目尻に溜まるうるうる粒
        canvas_circle(s_think_eye_canvas, THINK_EYE_W, THINK_EYE_H, cx - 16, cy + 18, 3, tear_be);
        canvas_px(s_think_eye_canvas, THINK_EYE_W, THINK_EYE_H, cx - 17, cy + 17, fg_be);
    } else {
        // 右目: ぎゅっと閉じた「<」
        canvas_thick_line(s_think_eye_canvas, THINK_EYE_W, THINK_EYE_H, cx + 16, cy - 12 + quiver, cx - 14, cy + quiver, 3, fg_be);
        canvas_thick_line(s_think_eye_canvas, THINK_EYE_W, THINK_EYE_H, cx - 14, cy + quiver, cx + 16, cy + 12 + quiver, 3, fg_be);
        canvas_circle(s_think_eye_canvas, THINK_EYE_W, THINK_EYE_H, cx + 16, cy + 18, 3, tear_be);
        canvas_px(s_think_eye_canvas, THINK_EYE_W, THINK_EYE_H, cx + 15, cy + 17, fg_be);
    }

    spi_blit(spi, box_cx - THINK_EYE_W / 2, box_cy - THINK_EYE_H / 2,
             THINK_EYE_W, THINK_EYE_H, s_think_eye_canvas);

    // 目の下をぽろぽろ落ちる艶のあるしずく涙 (x=box_cx-12..+12, y=110..143 — 頬に一切触れない!)
    const int tw = 24, th = 34;
    memset(s_think_eye_canvas, 0, (size_t)(tw * th) * 2);
    int phase1 = (int)((now_ms / 34) % th);
    int phase2 = (int)(((now_ms / 34) + th / 2) % th);
    int tx1 = is_left ? 8 : 15;
    int tx2 = is_left ? 16 : 7;
    // しずく涙 1
    canvas_circle(s_think_eye_canvas, tw, th, tx1, phase1, 4, tear_be);
    canvas_rect(s_think_eye_canvas, tw, th, tx1 - 2, phase1 - 5, 5, 2, tear_be);
    canvas_rect(s_think_eye_canvas, tw, th, tx1 - 1, phase1 - 7, 3, 2, tear_be);
    canvas_px(s_think_eye_canvas, tw, th, tx1 - 1, phase1 - 1, fg_be);
    // しずく涙 2
    canvas_circle(s_think_eye_canvas, tw, th, tx2, phase2, 3, tear2_be);
    canvas_rect(s_think_eye_canvas, tw, th, tx2 - 1, phase2 - 4, 3, 2, tear_be);
    canvas_px(s_think_eye_canvas, tw, th, tx2 - 1, phase2 - 1, fg_be);
    spi_blit(spi, box_cx - tw / 2, 110, tw, th, s_think_eye_canvas);
}

static void draw_mood_eyes_angry(spi_device_handle_t spi, int box_cx, int box_cy, bool is_left)
{
    // プレビュー採用デザイン A2: ノーマルの可愛い丸楕円目 ＋ すぐ上にキリッと怒り眉 (\ /)
    (void)box_cy;
    uint16_t fg_be = to_be565(COLOR_WHITE);
    memset(s_think_eye_canvas, 0, sizeof(s_think_eye_canvas));

    // キャンバス上端を y=56 に配置 (56..105: ほっぺ y>=110 や上部スカイ y<=55 に一切干渉しない!)
    int cx = THINK_EYE_W / 2;
    int ey = 31; // 画面 y = 56 + 31 = 87
    const float rx = 17.0f, ry = 18.0f;

    // 1. ノーマルの可愛い丸楕円目 (rx=17, ry=18)
    for (int row = 0; row < THINK_EYE_H; row++) {
        float dy = (float)(row - ey);
        for (int col = 0; col < THINK_EYE_W; col++) {
            float dx = (float)(col - cx);
            if ((dx * dx) / (rx * rx) + (dy * dy) / (ry * ry) <= 1.0f) {
                s_think_eye_canvas[row * THINK_EYE_W + col] = fg_be;
            }
        }
    }

    // 2. すぐ上のキリッと可愛い怒り眉 (\ /)
    if (is_left) {
        canvas_thick_line(s_think_eye_canvas, THINK_EYE_W, THINK_EYE_H, cx - 18, 4, cx + 16, 13, 3, fg_be);
    } else {
        canvas_thick_line(s_think_eye_canvas, THINK_EYE_W, THINK_EYE_H, cx + 18, 4, cx - 16, 13, 3, fg_be);
    }

    spi_blit(spi, box_cx - THINK_EYE_W / 2, 56, THINK_EYE_W, THINK_EYE_H, s_think_eye_canvas);
}

static void draw_angry_mark(spi_device_handle_t spi, int64_t now_ms)
{
    // おでこ右上に脈打つ洗練された丸カーブの赤い怒りマーク 💢 (x=224..245, y=34..55)
    const int cw = 22, ch = 22;
    memset(s_think_eye_canvas, 0, (size_t)(cw * ch) * 2);
    uint16_t c_red = to_be565(0xF9A6); // 可愛く映えるコーラルレッド
    float pf = 0.5f + 0.5f * sinf((float)(now_ms % 640) / 640.0f * 2.0f * (float)M_PI);
    int d = 3 + (int)roundf(pf * 1.4f);
    // 4つの角に丸みのあるカーブ描線 (╭ ╮ ╰ ╯)
    for (int s = 0; s <= 5; s++) {
        int off = (s * s) / 8;
        canvas_rect(s_think_eye_canvas, cw, ch, 10 - d - off, 10 - d - s, 2, 2, c_red);
        canvas_rect(s_think_eye_canvas, cw, ch, 10 - d - s, 10 - d - off, 2, 2, c_red);
        canvas_rect(s_think_eye_canvas, cw, ch, 10 + d + off, 10 - d - s, 2, 2, c_red);
        canvas_rect(s_think_eye_canvas, cw, ch, 10 + d + s, 10 - d - off, 2, 2, c_red);
        canvas_rect(s_think_eye_canvas, cw, ch, 10 - d - off, 10 + d + s, 2, 2, c_red);
        canvas_rect(s_think_eye_canvas, cw, ch, 10 - d - s, 10 + d + off, 2, 2, c_red);
        canvas_rect(s_think_eye_canvas, cw, ch, 10 + d + off, 10 + d + s, 2, 2, c_red);
        canvas_rect(s_think_eye_canvas, cw, ch, 10 + d + s, 10 + d + off, 2, 2, c_red);
    }

    spi_blit(spi, 224, 34, cw, ch, s_think_eye_canvas);
}

// 8分音符 (♪) をキャンバス内 (x, y) へ描画
static void draw_single_note_canvas(uint16_t *buf, int cw, int ch, int x, int y, uint16_t col, bool big)
{
    int r = big ? 4 : 3;
    int stem_h = big ? 14 : 11;
    canvas_circle(buf, cw, ch, x, y, r, col);
    canvas_rect(buf, cw, ch, x + r - 1, y - stem_h, 2, stem_h, col);
    canvas_line(buf, cw, ch, x + r, y - stem_h, x + r + (big ? 7 : 5), y - stem_h + 4, 2, col);
    if (big) {
        canvas_line(buf, cw, ch, x + r, y - stem_h + 4, x + r + 5, y - stem_h + 7, 1, col);
    }
}

// 連桁8分音符 (♫) をキャンバス内 (x, y) へ描画
static void draw_beamed_note_canvas(uint16_t *buf, int cw, int ch, int x, int y, uint16_t col)
{
    canvas_circle(buf, cw, ch, x, y, 3, col);
    canvas_circle(buf, cw, ch, x + 11, y - 3, 3, col);
    canvas_rect(buf, cw, ch, x + 2, y - 13, 2, 13, col);
    canvas_rect(buf, cw, ch, x + 13, y - 16, 2, 13, col);
    canvas_line(buf, cw, ch, x + 3, y - 13, x + 14, y - 16, 2, col);
    canvas_line(buf, cw, ch, x + 3, y - 10, x + 14, y - 13, 1, col);
}

// 左右サイドキャンバス (任意高さ ch, 基準オフセット y_off_px) へふわふわ舞う音符を重ね描き
static void overlay_singing_notes_on_canvas(uint16_t *buf, int cw, int ch, bool is_left, int y_off_px, int64_t now_ms)
{
    uint16_t c_gold = to_be565(0xFFE0); // 明るいゴールド
    uint16_t c_pink = to_be565(0xF9B6); // キュートローズピンク
    uint16_t c_cyan = to_be565(0x07FF); // スカイシアン
    uint16_t c_lime = to_be565(0x4FE9); // ミントライム
    float t_sec = (float)(now_ms % 3600000LL) * 0.001f;

    // 音符1: 連桁音符 ♫ (大きくふわふわ上昇)
    float r1 = fmodf(t_sec * 26.0f + (is_left ? 0.0f : 56.0f), 116.0f);
    int y1 = 104 - (int)roundf(r1) - y_off_px;
    int x1 = (is_left ? 13 : 12) + (int)roundf(sinf(r1 * 0.11f + (is_left ? 0.0f : 1.7f)) * 5.0f);
    draw_beamed_note_canvas(buf, cw, ch, x1, y1, is_left ? c_pink : c_gold);

    // 音符2: 単音符 ♪ (位相ずらしで軽やかに上昇)
    float r2 = fmodf(t_sec * 31.0f + (is_left ? 46.0f : 12.0f), 116.0f);
    int y2 = 104 - (int)roundf(r2) - y_off_px;
    int x2 = (is_left ? 30 : 28) + (int)roundf(cosf(r2 * 0.13f + (is_left ? 0.6f : 2.3f)) * 5.0f);
    draw_single_note_canvas(buf, cw, ch, x2, y2, is_left ? c_cyan : c_pink, true);

    // 音符3: ミニ音符 ♪ + キラキラ点
    float r3 = fmodf(t_sec * 22.0f + (is_left ? 82.0f : 88.0f), 116.0f);
    int y3 = 104 - (int)roundf(r3) - y_off_px;
    int x3 = (is_left ? 18 : 22) + (int)roundf(sinf(r3 * 0.15f + 2.1f) * 6.0f);
    draw_single_note_canvas(buf, cw, ch, x3, y3, is_left ? c_gold : c_lime, false);

    // きらめくミニ十字星 (✦)
    float tw = 0.5f + 0.5f * sinf(t_sec * 5.5f + (is_left ? 0.0f : 2.4f));
    if (tw > 0.35f) {
        int sx = is_left ? 36 : 10;
        int sy = 26 + (int)roundf(sinf(t_sec * 2.4f) * 4.0f) - y_off_px;
        int sr = (tw > 0.72f) ? 3 : 2;
        uint16_t sc = is_left ? c_gold : c_cyan;
        canvas_line(buf, cw, ch, sx - sr, sy, sx + sr, sy, 1, sc);
        canvas_line(buf, cw, ch, sx, sy - sr, sx, sy + sr, 1, sc);
    }
}

void display_set_singing_notes(bool active)
{
    s_singing_notes_active = active;
}

void display_draw_singing_notes(spi_device_handle_t spi, int64_t now_ms)
{
    if (!s_singing_notes_active) return;
    if (s_singing_notes_drawn && (now_ms - s_singing_notes_last_ms) < 33) return;
    s_singing_notes_last_ms = now_ms;
    s_singing_notes_drawn = true;

    const int cw = 48, ch = 72; // 48x72 = 3456px <= 3600px (s_think_eye_canvas 共有・追加DRAM 0B)
    lcd_lock();
    // 左マージン (x=4..51, y=66..137: 時計・左目・左ほっぺ・吹き出しすべて非干渉)
    memset(s_think_eye_canvas, 0, (size_t)(cw * ch) * 2);
    overlay_singing_notes_on_canvas(s_think_eye_canvas, cw, ch, true, 10, now_ms);
    spi_blit(spi, 4, 66, cw, ch, s_think_eye_canvas);

    // 右マージン (x=268..315, y=66..137: Wi-Fi・右目・右ほっぺ・吹き出し非干渉、じゃんけん手中は保護)
    if (!s_janken_hand_visible) {
        memset(s_think_eye_canvas, 0, (size_t)(cw * ch) * 2);
        overlay_singing_notes_on_canvas(s_think_eye_canvas, cw, ch, false, 10, now_ms);
        spi_blit(spi, 268, 66, cw, ch, s_think_eye_canvas);
    }
    lcd_unlock();
}

void display_clear_singing_notes(spi_device_handle_t spi)
{
    s_singing_notes_active = false;
    if (!s_singing_notes_drawn) return;
    s_singing_notes_drawn = false;
    lcd_lock();
    display_fill_rect_internal(spi, 4, 66, 48, 72, COLOR_BLACK);
    if (!s_janken_hand_visible) {
        display_fill_rect_internal(spi, 268, 66, 48, 72, COLOR_BLACK);
    }
    lcd_unlock();
}

// ── インターネット検索中アニメーション (回転する地球儀🌐 + スキャン虫眼鏡🔍 + ミーボ本来の可愛い目) ──
static void draw_web_search_eye_box(spi_device_handle_t spi, int box_cx, int scan_x, int scan_y, int ry)
{
    memset(s_think_eye_canvas, 0, sizeof(s_think_eye_canvas));
    uint16_t c_white = to_be565(COLOR_WHITE);
    int cx = THINK_EYE_W / 2 + scan_x;
    int cy = THINK_EYE_H / 2 + scan_y;
    const int rx = 21; // ミーボ本来のまんまる白目 (黒目・青い瞳は描かず可愛さをそのまま維持!)

    if (ry <= 2) {
        // まばたき閉じ瞬間: やさしい白ライン
        for (int dx = -rx; dx <= rx; dx++) {
            canvas_circle(s_think_eye_canvas, THINK_EYE_W, THINK_EYE_H, cx + dx, cy, 2, c_white);
        }
    } else {
        for (int row = 0; row < THINK_EYE_H; row++) {
            int dy = row - cy;
            float t = 1.0f - (float)(dy * dy) / (float)(ry * ry);
            if (t <= 0.0f) continue;
            int hw = (int)(rx * sqrtf(t));
            int xl = cx - hw;
            int xr = cx + hw;
            if (xl < 0) xl = 0;
            if (xr >= THINK_EYE_W) xr = THINK_EYE_W - 1;
            for (int col = xl; col <= xr; col++) {
                s_think_eye_canvas[row * THINK_EYE_W + col] = c_white;
            }
        }
    }

    spi_blit(spi, box_cx - THINK_EYE_W / 2, EYE_Y - THINK_EYE_H / 2,
             THINK_EYE_W, THINK_EYE_H, s_think_eye_canvas);
}

static void draw_web_search_mouth_idle(spi_device_handle_t spi, int scan_x)
{
    memset(s_think_mouth_canvas, 0, sizeof(s_think_mouth_canvas));
    uint16_t c_white = to_be565(COLOR_WHITE);
    int cx = THINK_MOUTH_W / 2 + (scan_x / 2);
    int cy = THINK_MOUTH_H / 2;
    // ミーボらしい可愛くやさしい控えめ笑顔ライン (不気味な黒抜きO口は廃止)
    for (int dx = -12; dx <= 12; dx++) {
        float u = (float)dx / 12.0f;
        int dy = (int)roundf(2.5f * (1.0f - u * u)) - 1;
        canvas_circle(s_think_mouth_canvas, THINK_MOUTH_W, THINK_MOUTH_H, cx + dx, cy + dy, 2, c_white);
    }
    spi_blit(spi, MOUTH_CX - THINK_MOUTH_W / 2, MOUTH_Y - THINK_MOUTH_H / 2,
             THINK_MOUTH_W, THINK_MOUTH_H, s_think_mouth_canvas);
}

void display_draw_web_search(spi_device_handle_t spi, int64_t now_ms, int mouth_pct)
{
    if (s_web_search_active && (now_ms - s_web_search_last_ms) < 33) return;
    s_web_search_last_ms = now_ms;
    s_web_search_active = true;
    s_mood_active = false;

    float t_sec = (float)(now_ms % 3600000LL) * 0.001f;
    int scan_x = (int)roundf(sinf(t_sec * 2.2f) * 4.0f);
    int scan_y = (int)roundf(cosf(t_sec * 1.4f) * 1.5f) - 1;
    int cheek_dy = 3 + (int)roundf(sinf(t_sec * 2.8f) * 1.2f);

    // 約3.1秒ごとに自然なまばたき (ミーボ本来の表情の可愛さをキープ!)
    int bphase = (int)(now_ms % 3100);
    int eye_ry = 20;
    if (bphase < 110) {
        eye_ry = 20 - (bphase * 19 / 110);
    } else if (bphase < 220) {
        eye_ry = 1 + ((bphase - 110) * 19 / 110);
    }

    lcd_lock();

    // 1. ミーボ本来の白い目 (やさしく左右に視線移動＋まばたき) ＋本来のピンクほっぺた
    draw_web_search_eye_box(spi, EYE_L_X, scan_x, scan_y, eye_ry);
    draw_web_search_eye_box(spi, EYE_R_X, scan_x, scan_y, eye_ry);
    draw_anim_cheek_box(spi, CHEEK_L_X, scan_x / 2, cheek_dy, CHEEK_R, CHEEK_R);
    draw_anim_cheek_box(spi, CHEEK_R_X, scan_x / 2, cheek_dy, CHEEK_R, CHEEK_R);

    // 2. 左マージン (x=4..51, y=66..137): 回転するインターネット地球儀 🌐 + 電波パルス
    const int cw = 48, ch = 72;
    memset(s_think_eye_canvas, 0, (size_t)(cw * ch) * 2);
    uint16_t c_sky   = to_be565(0x3E5F); // スカイブルー
    uint16_t c_cyan  = to_be565(0x07FF); // 明るいシアン
    uint16_t c_deep  = to_be565(0x0250); // 深い海ブルー
    uint16_t c_gold  = to_be565(0xFFE0); // 虫眼鏡ゴールド
    uint16_t c_white = to_be565(COLOR_WHITE);

    const int gx = 24, gy = 46, gr = 16;
    canvas_circle(s_think_eye_canvas, cw, ch, gx, gy, gr, c_deep);
    // 地球儀の外周リング・赤道・緯線
    for (int deg = 0; deg < 360; deg += 4) {
        float rad = (float)deg * (float)M_PI / 180.0f;
        int px = gx + (int)roundf(cosf(rad) * (float)gr);
        int py = gy + (int)roundf(sinf(rad) * (float)gr);
        canvas_rect(s_think_eye_canvas, cw, ch, px, py, 2, 2, c_cyan);
    }
    canvas_line(s_think_eye_canvas, cw, ch, gx - gr + 1, gy, gx + gr - 1, gy, 1, c_sky);
    canvas_line(s_think_eye_canvas, cw, ch, gx - 13, gy - 8, gx + 13, gy - 8, 1, c_sky);
    canvas_line(s_think_eye_canvas, cw, ch, gx - 13, gy + 8, gx + 13, gy + 8, 1, c_sky);

    // 回転する経線 (2本の楕円アークが滑らかに回転!)
    for (int m = 0; m < 2; m++) {
        float phase = fmodf(t_sec * 1.4f + (float)m * 0.5f, 1.0f);
        float rx_m = cosf(phase * (float)M_PI) * (float)(gr - 1);
        for (int dy = -gr + 2; dy <= gr - 2; dy += 2) {
            float u = (float)dy / (float)gr;
            float span = sqrtf(fmaxf(0.0f, 1.0f - u * u));
            int lx = gx + (int)roundf(rx_m * span);
            canvas_px(s_think_eye_canvas, cw, ch, lx, gy + dy, c_cyan);
            canvas_px(s_think_eye_canvas, cw, ch, lx + 1, gy + dy, c_cyan);
        }
    }
    // 地球儀の上へ広がる電波パルス (3段階リング)
    int pulse_step = (int)(now_ms / 240) % 3;
    for (int k = 0; k < 3; k++) {
        uint16_t rc = (k == pulse_step) ? c_white : c_sky;
        int rr = 6 + k * 5;
        for (int a = -rr; a <= rr; a++) {
            int b = (int)roundf(sqrtf(fmaxf(0.0f, (float)(rr * rr - a * a))));
            if (b > 0 && abs(a) <= (rr * 7) / 10) {
                canvas_px(s_think_eye_canvas, cw, ch, gx + a, 24 - b, rc);
                canvas_px(s_think_eye_canvas, cw, ch, gx + a, 25 - b, rc);
            }
        }
    }
    spi_blit(spi, 4, 66, cw, ch, s_think_eye_canvas);

    // 3. 右マージン (x=268..315, y=66..137): ウェブデータ行の上を周回スキャンする虫眼鏡 🔍
    if (!s_janken_hand_visible) {
        memset(s_think_eye_canvas, 0, (size_t)(cw * ch) * 2);
        int active_row = (int)(now_ms / 220) % 4;
        for (int r = 0; r < 4; r++) {
            int ly = 14 + r * 13;
            int lw = (r % 2 == 0) ? 30 : 22;
            uint16_t lc = (r == active_row) ? c_cyan : c_deep;
            canvas_rect(s_think_eye_canvas, cw, ch, 8, ly, lw, 3, lc);
            if (r == active_row) {
                canvas_rect(s_think_eye_canvas, cw, ch, 8 + lw + 3, ly, 4, 3, c_white);
            }
        }
        // 滑らかに周回する虫眼鏡 🔍
        int mx = 22 + (int)roundf(cosf(t_sec * 2.8f) * 8.0f);
        int my = 32 + (int)roundf(sinf(t_sec * 2.8f) * 11.0f);
        canvas_circle(s_think_eye_canvas, cw, ch, mx, my, 10, c_gold);
        canvas_circle(s_think_eye_canvas, cw, ch, mx, my, 7, c_deep);
        // レンズ内のキラキラ反射
        canvas_line(s_think_eye_canvas, cw, ch, mx - 4, my - 2, mx - 1, my - 4, 2, c_white);
        // 虫眼鏡の柄 (右下へ)
        canvas_line(s_think_eye_canvas, cw, ch, mx + 7, my + 7, mx + 14, my + 14, 3, c_gold);

        spi_blit(spi, 268, 66, cw, ch, s_think_eye_canvas);
    }

    // 4. 口 (アナウンス発話中は口パク、待機中はミーボらしいやさしい口元)
    if (mouth_pct < 0) {
        draw_web_search_mouth_idle(spi, scan_x);
    }
    lcd_unlock();

    if (mouth_pct >= 0) {
        display_draw_mouth_open(spi, mouth_pct);
    }
}

void display_clear_web_search_ex(spi_device_handle_t spi, bool restore_face)
{
    if (!s_web_search_active) return;
    s_web_search_active = false;
    lcd_lock();
    display_fill_rect_internal(spi, 4, 66, 48, 72, COLOR_BLACK);
    if (!s_janken_hand_visible) {
        display_fill_rect_internal(spi, 268, 66, 48, 72, COLOR_BLACK);
    }
    if (restore_face) {
        display_fill_rect_internal(spi, EYE_L_X - THINK_EYE_W / 2, EYE_Y - THINK_EYE_H / 2,
                                   THINK_EYE_W, THINK_EYE_H, COLOR_BLACK);
        display_fill_rect_internal(spi, EYE_R_X - THINK_EYE_W / 2, EYE_Y - THINK_EYE_H / 2,
                                   THINK_EYE_W, THINK_EYE_H, COLOR_BLACK);
        display_fill_rect_internal(spi, MOUTH_CX - THINK_MOUTH_W / 2, MOUTH_Y - THINK_MOUTH_H / 2,
                                   THINK_MOUTH_W, THINK_MOUTH_H, COLOR_BLACK);
        draw_cheeks(spi);
    }
    lcd_unlock();
    if (restore_face) {
        display_draw_eyes(spi, 100);
        display_draw_mouth(spi, false);
    }
}

void display_clear_web_search(spi_device_handle_t spi)
{
    display_clear_web_search_ex(spi, true);
}

static void draw_whistle_notes(spi_device_handle_t spi, int64_t now_ms)
{
    // 右マージン (x=268..315, y=72..143) に下端外から上端外へ途切れずふわふわ浮かぶ音符 ♪
    const int cw = 48, ch = 72;
    memset(s_think_eye_canvas, 0, (size_t)(cw * ch) * 2);
    uint16_t c1 = to_be565(0xFFE0); // 黄色
    uint16_t c2 = to_be565(0x07FF); // 水色
    float t_sec = (float)(now_ms % 3600000LL) * 0.001f;

    float rise1 = fmodf(t_sec * 30.0f, 88.0f);
    int y1 = 76 - (int)roundf(rise1);
    int x1 = 16 + (int)roundf(sinf(rise1 * 0.14f) * 6.0f);
    canvas_circle(s_think_eye_canvas, cw, ch, x1, y1, 4, c1);
    canvas_rect(s_think_eye_canvas, cw, ch, x1 + 3, y1 - 14, 2, 14, c1);
    canvas_line(s_think_eye_canvas, cw, ch, x1 + 4, y1 - 14, x1 + 11, y1 - 10, 2, c1);

    float rise2 = fmodf(t_sec * 30.0f + 44.0f, 88.0f);
    int y2 = 76 - (int)roundf(rise2);
    int x2 = 30 + (int)roundf(cosf(rise2 * 0.13f) * 5.0f);
    canvas_circle(s_think_eye_canvas, cw, ch, x2, y2, 3, c2);
    canvas_rect(s_think_eye_canvas, cw, ch, x2 + 2, y2 - 11, 2, 11, c2);
    canvas_line(s_think_eye_canvas, cw, ch, x2 + 3, y2 - 11, x2 + 9, y2 - 8, 2, c2);

    spi_blit(spi, 268, 72, cw, ch, s_think_eye_canvas);
}

static void draw_mood_mouth(spi_device_handle_t spi, display_mood_t mood, int64_t now_ms)
{
    uint16_t fg_be = to_be565(COLOR_WHITE);
    memset(s_think_mouth_canvas, 0, sizeof(s_think_mouth_canvas));
    int cx = THINK_MOUTH_W / 2;
    int cy = THINK_MOUTH_H / 2;

    if (mood == DISPLAY_MOOD_HAPPY) {
        // 目のバランスにぴったり合う、のびやかで可愛い U字スマイル口 (幅44px, 深さ8px, r=2)
        for (int dx = -22; dx <= 22; dx++) {
            float u = (float)dx / 22.0f;
            int dy = (int)roundf(8.0f * (1.0f - u * u)) - 4;
            canvas_circle(s_think_mouth_canvas, THINK_MOUTH_W, THINK_MOUTH_H, cx + dx, cy + dy, 2, fg_be);
        }
    } else if (mood == DISPLAY_MOOD_SAD) {
        // 小さくて愛おしい、かすかに震えるしょんぼり丸口 (幅24px, r=2丸キャップ)
        int quiver = (int)roundf(sinf((float)(now_ms % 500) / 500.0f * 2.0f * (float)M_PI) * 0.8f);
        for (int dx = -12; dx <= 12; dx++) {
            float u = (float)dx / 12.0f;
            int dy = (int)roundf(-4.5f * (1.0f - u * u)) + 3 + quiver;
            canvas_circle(s_think_mouth_canvas, THINK_MOUTH_W, THINK_MOUTH_H, cx + dx, cy + dy, 2, fg_be);
        }
    } else if (mood == DISPLAY_MOOD_ANGRY) {
        // 可愛い「ぷんぷん」むくれ口 (幅24px, きゅっと結んだ逆カーブ・丸キャップ)
        for (int dx = -12; dx <= 12; dx++) {
            float u = (float)dx / 12.0f;
            int dy = (int)roundf(-4.5f * (1.0f - u * u)) + 3;
            canvas_circle(s_think_mouth_canvas, THINK_MOUTH_W, THINK_MOUTH_H, cx + dx, cy + dy, 2, fg_be);
        }
    } else if (mood == DISPLAY_MOOD_WHISTLE) {
        // 口笛を吹くかわいいすぼめた丸口 (😙「うー」口) ＋ 右へふわっと吹き出る息ライン (音符♪へ連動!)
        float ph = (float)(now_ms % 800) / 800.0f * 2.0f * (float)M_PI;
        int shift = (int)roundf(sinf(ph) * 2.0f);
        int pulse = (sinf(ph * 2.0f) > 0.15f) ? 1 : 0;
        int mx = cx - 2 + shift;
        int my = cy;
        // 外側のくっきりすぼめた丸い唇 (r=7..8, 内側黒穴 r=3..4)
        canvas_circle(s_think_mouth_canvas, THINK_MOUTH_W, THINK_MOUTH_H, mx, my, 7 + pulse, fg_be);
        canvas_circle(s_think_mouth_canvas, THINK_MOUTH_W, THINK_MOUTH_H, mx, my, 3 + pulse, 0x0000);
        // ほっぺ側にふわっと流れる口笛の息ライン (~ ~)
        uint16_t c_air1 = to_be565(0x7FFF); // ペールシアン
        uint16_t c_air2 = to_be565(0xFFE0); // やわらかいゴールド
        float t_sec = (float)(now_ms % 3600000LL) * 0.001f;
        float drift1 = fmodf(t_sec * 20.0f, 16.0f);
        int ax1 = mx + 12 + (int)roundf(drift1);
        int ay1 = my - 3 + (int)roundf(sinf(drift1 * 0.45f) * 2.0f);
        if (ax1 + 5 < THINK_MOUTH_W) {
            canvas_line(s_think_mouth_canvas, THINK_MOUTH_W, THINK_MOUTH_H, ax1, ay1, ax1 + 5, ay1 - 1, 1, c_air1);
        }
        float drift2 = fmodf(t_sec * 20.0f + 8.0f, 16.0f);
        int ax2 = mx + 12 + (int)roundf(drift2);
        int ay2 = my + 3 + (int)roundf(cosf(drift2 * 0.45f) * 2.0f);
        if (ax2 + 4 < THINK_MOUTH_W) {
            canvas_line(s_think_mouth_canvas, THINK_MOUTH_W, THINK_MOUTH_H, ax2, ay2, ax2 + 4, ay2 + 1, 1, c_air2);
        }
    }

    spi_blit(spi, MOUTH_CX - THINK_MOUTH_W / 2, MOUTH_Y - THINK_MOUTH_H / 2,
             THINK_MOUTH_W, THINK_MOUTH_H, s_think_mouth_canvas);
}

void display_draw_mood(spi_device_handle_t spi, display_mood_t mood, int64_t now_ms, bool mouth_busy)
{
    if (mood == DISPLAY_MOOD_NORMAL) {
        display_clear_mood(spi);
        return;
    }
    if (s_mood_active && s_mood_last == mood && (now_ms - s_mood_last_ms) < 32) {
        return;
    }
    s_mood_last_ms = now_ms;

    lcd_lock();
    if (!s_mood_active || s_mood_last != mood) {
        // 前の気分パーツ（涙・💢・音符）を綺麗に掃除 (じゃんけん手カード表示中は右マージンを絶対に消さない!)
        display_fill_rect_internal(spi, EYE_L_X - 14, 110, 28, 34, COLOR_BLACK);
        display_fill_rect_internal(spi, EYE_R_X - 14, 110, 28, 34, COLOR_BLACK);
        display_fill_rect_internal(spi, 224, 34, 22, 22, COLOR_BLACK);
        if (!s_janken_hand_visible) {
            display_fill_rect_internal(spi, 268, 72, 48, 72, COLOR_BLACK);
        }
        s_mood_active = true;
        s_mood_last = mood;
        // 前のアニメーションでズレたほっぺた残像を左右とも完全掃除してから定位置へ描画!
        display_fill_rect_internal(spi, CHEEK_L_X - ANIM_CHEEK_W / 2, ANIM_CHEEK_Y0, ANIM_CHEEK_W, ANIM_CHEEK_H, COLOR_BLACK);
        display_fill_rect_internal(spi, CHEEK_R_X - ANIM_CHEEK_W / 2, ANIM_CHEEK_Y0, ANIM_CHEEK_W, ANIM_CHEEK_H, COLOR_BLACK);
        draw_cheeks(spi);
    }

    if (mood == DISPLAY_MOOD_HAPPY) {
        int bounce = (int)(sinf((float)(now_ms % 900) / 900.0f * 2.0f * (float)M_PI) * 2.0f);
        draw_mood_eyes_happy(spi, EYE_L_X, EYE_Y, bounce);
        draw_mood_eyes_happy(spi, EYE_R_X, EYE_Y, bounce);
    } else if (mood == DISPLAY_MOOD_SAD) {
        draw_mood_eyes_sad(spi, EYE_L_X, EYE_Y, true, now_ms);
        draw_mood_eyes_sad(spi, EYE_R_X, EYE_Y, false, now_ms);
    } else if (mood == DISPLAY_MOOD_ANGRY) {
        draw_mood_eyes_angry(spi, EYE_L_X, EYE_Y, true);
        draw_mood_eyes_angry(spi, EYE_R_X, EYE_Y, false);
        draw_angry_mark(spi, now_ms);
    } else if (mood == DISPLAY_MOOD_WHISTLE) {
        int bounce = (int)(sinf((float)(now_ms % 700) / 700.0f * 2.0f * (float)M_PI) * 2.0f);
        draw_mood_eyes_happy(spi, EYE_L_X, EYE_Y, bounce);
        draw_mood_eyes_happy(spi, EYE_R_X, EYE_Y, bounce);
        if (!s_janken_hand_visible) {
            draw_whistle_notes(spi, now_ms);
        }
    }

    if (!mouth_busy) {
        draw_mood_mouth(spi, mood, now_ms);
    }
    lcd_unlock();
}

void display_clear_mood_ex(spi_device_handle_t spi, bool restore_face)
{
    if (!s_mood_active) return;
    s_mood_active = false;
    s_mood_last = DISPLAY_MOOD_NORMAL;
    lcd_lock();
    display_fill_rect_internal(spi, EYE_L_X - 14, 110, 28, 34, COLOR_BLACK);
    display_fill_rect_internal(spi, EYE_R_X - 14, 110, 28, 34, COLOR_BLACK);
    display_fill_rect_internal(spi, 224, 34, 22, 22, COLOR_BLACK);
    if (!s_janken_hand_visible) {
        display_fill_rect_internal(spi, 268, 72, 48, 72, COLOR_BLACK);
    }
    if (restore_face) {
        display_fill_rect_internal(spi, 58, 56, 200, 54, COLOR_BLACK);
        display_fill_rect_internal(spi, MOUTH_CX - 38, MOUTH_Y - 12, 76, 24, COLOR_BLACK);
        draw_cheeks(spi);
        display_draw_eyes(spi, 100);
        display_draw_mouth(spi, false);
    }
    lcd_unlock();
}

void display_clear_mood(spi_device_handle_t spi)
{
    display_clear_mood_ex(spi, true);
}

// ══════════════════════════════════════════════════════════════
//  特別イベント・天気・時間帯シーンアニメーション (ちらつき 0%)
//  上部スカイ (x=0..217, y=0..55 — サーバー/WiFi/バッテリーアイコン x>=222 と完全非干渉!)
//  左右マージン (x=4..55 / x=264..315, y=56..235 — 吹き出し表示中は y<=165 で自動クリップ)
//  顔の下エリア (x=56..263, y=176..235 — 吹き出し非表示時は顔の下まで全面演出!)
// ══════════════════════════════════════════════════════════════

static bool            s_scene_active = false;
static display_scene_t s_scene_last   = DISPLAY_SCENE_NONE;
static int64_t         s_scene_last_ms = 0;
static int64_t         s_scene_start_ms = 0;
static bool            s_scene_had_bottom = false;

// 台風シーン専用: ぐるぐる目が回る渦巻き目 (@_@)
static void draw_typhoon_dizzy_eye(spi_device_handle_t spi, int box_cx, int box_cy, float angle_off)
{
    uint16_t fg_be = to_be565(COLOR_WHITE);
    uint16_t cy_be = to_be565(0x07FF);
    memset(s_think_eye_canvas, 0, sizeof(s_think_eye_canvas));
    int cx = THINK_EYE_W / 2;
    int cy = THINK_EYE_H / 2;

    for (float th = 0.0f; th < 4.4f * (float)M_PI; th += 0.10f) {
        float r = 1.6f * th;
        int px = cx + (int)(cosf(th + angle_off) * r);
        int py = cy + (int)(sinf(th + angle_off) * r);
        uint16_t col = (th > 3.2f * (float)M_PI) ? cy_be : fg_be;
        canvas_rect(s_think_eye_canvas, THINK_EYE_W, THINK_EYE_H, px - 1, py - 1, 3, 3, col);
    }
    spi_blit(spi, box_cx - THINK_EYE_W / 2, box_cy - THINK_EYE_H / 2,
             THINK_EYE_W, THINK_EYE_H, s_think_eye_canvas);
}

static volatile int s_eating_food_id = 1; // 0:🍙 1:⚡ 2:🍔 3:🍰 4:🍣 5:🍜 6:🍩 7:🍕 8:🍛 9:🍎
static bool         s_eating_mouth_active = false;
static int64_t      s_eating_mouth_start_ms = 0;

void display_set_eating_food(int food_id)
{
    if (food_id < 0 || food_id > 9) food_id = 1;
    s_eating_food_id = food_id;
    s_eating_mouth_active = false;
}

// ── 有名な食べ物アイコン＆電気スナック⚡ 共通ピクセルアート描画ヘルパー ──
// food_id: 0=おにぎり🍙, 1=電気ボルト⚡(ミーボの本物の食べ物!), 2=ハンバーガー🍔,
//          3=ショートケーキ🍰, 4=お寿司🍣, 5=ラーメン🍜, 6=ドーナツ🍩,
//          7=ピザ🍕, 8=カレー🍛, 9=りんご🍎
static void draw_food_icon_canvas(uint16_t *buf, int cw, int ch, int cx, int cy, int food_id, float t_sec)
{
    uint16_t c_white  = to_be565(0xFFFF);
    uint16_t c_rice   = to_be565(0xF7BE);
    uint16_t c_nori   = to_be565(0x18E3);
    uint16_t c_red    = to_be565(0xF800);
    uint16_t c_tuna   = to_be565(0xF9A6);
    uint16_t c_pink   = to_be565(0xFB56);
    uint16_t c_gold   = to_be565(0xFFE0);
    uint16_t c_bun    = to_be565(0xEC64);
    uint16_t c_patty  = to_be565(0x71C0);
    uint16_t c_green  = to_be565(0x07E0);
    uint16_t c_cyan   = to_be565(0x07FF);
    uint16_t c_cream  = to_be565(0xFFF6);
    uint16_t c_orange = to_be565(0xFD20);

    switch (food_id % 10) {
    case 0: {
        // おにぎり 🍙 (ふっくら丸三角ごはん＋黒海苔＋梅干し)
        for (int dy = -8; dy <= 7; dy++) {
            int half = 2 + ((dy + 8) * 8) / 15;
            if (dy == -8) half = 2;
            if (dy >= 6) half -= (dy - 5);
            canvas_rect(buf, cw, ch, cx - half, cy + dy, half * 2 + 1, 1, c_rice);
        }
        canvas_rect(buf, cw, ch, cx - 5, cy + 2, 11, 6, c_nori);
        canvas_circle(buf, cw, ch, cx, cy - 3, 2, c_red);
        canvas_px(buf, cw, ch, cx - 3, cy - 1, c_white);
        break;
    }
    case 1: {
        // 電気ボルトスナック ⚡ (ミーボの本物の食べ物! 金＋白コア＋シアン放電)
        canvas_line(buf, cw, ch, cx + 2, cy - 9, cx - 4, cy,     3, c_gold);
        canvas_line(buf, cw, ch, cx - 4, cy,     cx + 3, cy,     3, c_gold);
        canvas_line(buf, cw, ch, cx + 3, cy,     cx - 2, cy + 9, 3, c_gold);
        canvas_line(buf, cw, ch, cx + 2, cy - 8, cx - 3, cy,     1, c_white);
        canvas_line(buf, cw, ch, cx - 3, cy,     cx + 2, cy,     1, c_white);
        canvas_line(buf, cw, ch, cx + 2, cy,     cx - 2, cy + 8, 1, c_white);
        int sp = (int)roundf(sinf(t_sec * 9.0f) * 2.0f);
        canvas_px(buf, cw, ch, cx - 7, cy - 5 + sp, c_cyan);
        canvas_px(buf, cw, ch, cx + 7, cy + 4 - sp, c_cyan);
        canvas_px(buf, cw, ch, cx + 6, cy - 6, c_white);
        break;
    }
    case 2: {
        // ハンバーガー 🍔 (ごまバンズ＋レタス＋チーズ＋パティ＋下バンズ)
        for (int dy = -7; dy <= -2; dy++) {
            float u = (float)(dy + 2) / 5.0f;
            float s = 1.0f - u * u;
            int half = (int)roundf(9.0f * sqrtf(s > 0.0f ? s : 0.0f));
            canvas_rect(buf, cw, ch, cx - half, cy + dy, half * 2 + 1, 1, c_bun);
        }
        canvas_px(buf, cw, ch, cx - 4, cy - 5, c_cream);
        canvas_px(buf, cw, ch, cx + 1, cy - 6, c_cream);
        canvas_px(buf, cw, ch, cx + 5, cy - 4, c_cream);
        canvas_rect(buf, cw, ch, cx - 9, cy - 1, 19, 2, c_green);
        canvas_rect(buf, cw, ch, cx - 8, cy + 1, 17, 2, c_gold);
        canvas_rect(buf, cw, ch, cx - 9, cy + 2, 19, 3, c_patty);
        canvas_rect(buf, cw, ch, cx - 8, cy + 5, 17, 3, c_bun);
        break;
    }
    case 3: {
        // ショートケーキ 🍰 (白クリーム＋黄スポンジ＋苺クリーム層＋真っ赤ないちご)
        canvas_rect(buf, cw, ch, cx - 8, cy - 2, 17, 10, c_cream);
        canvas_rect(buf, cw, ch, cx - 7, cy + 1, 15, 2, c_pink);
        canvas_rect(buf, cw, ch, cx - 7, cy + 4, 15, 2, c_gold);
        canvas_rect(buf, cw, ch, cx - 8, cy - 3, 17, 2, c_white);
        canvas_circle(buf, cw, ch, cx, cy - 6, 3, c_red);
        canvas_px(buf, cw, ch, cx - 1, cy - 7, c_white);
        canvas_rect(buf, cw, ch, cx - 2, cy - 9, 5, 1, c_green);
        break;
    }
    case 4: {
        // お寿司 🍣 (まぐろ握り: シャリ＋鮮やかなまぐろネタ＋海苔帯)
        canvas_rect(buf, cw, ch, cx - 7, cy + 1, 15, 6, c_rice);
        canvas_rect(buf, cw, ch, cx - 9, cy - 4, 19, 6, c_tuna);
        canvas_rect(buf, cw, ch, cx - 8, cy - 5, 17, 2, c_red);
        canvas_line(buf, cw, ch, cx - 5, cy - 3, cx + 2, cy - 3, 1, c_white);
        canvas_rect(buf, cw, ch, cx - 1, cy - 4, 3, 11, c_nori);
        break;
    }
    case 5: {
        // ラーメン 🍜 (赤い丼＋金ライン＋黄金麺＋なると＋ネギ＋湯気)
        for (int dy = 1; dy <= 8; dy++) {
            int half = 9 - (dy * dy) / 14;
            if (half < 4) half = 4;
            canvas_rect(buf, cw, ch, cx - half, cy + dy, half * 2 + 1, 1, c_red);
        }
        canvas_rect(buf, cw, ch, cx - 8, cy + 2, 17, 1, c_gold);
        canvas_rect(buf, cw, ch, cx - 8, cy - 2, 17, 3, c_gold);
        canvas_circle(buf, cw, ch, cx + 4, cy - 2, 3, c_white);
        canvas_px(buf, cw, ch, cx + 4, cy - 2, c_pink);
        canvas_rect(buf, cw, ch, cx - 5, cy - 3, 4, 2, c_green);
        int st = (int)roundf(sinf(t_sec * 5.0f) * 2.0f);
        canvas_line(buf, cw, ch, cx - 4, cy - 5, cx - 4 + st, cy - 10, 1, c_white);
        canvas_line(buf, cw, ch, cx + 2, cy - 6, cx + 2 - st, cy - 11, 1, c_cream);
        break;
    }
    case 6: {
        // ドーナツ 🍩 (きつね色生地＋いちごチョコ＋カラフルスプレー)
        canvas_circle(buf, cw, ch, cx, cy, 8, c_bun);
        canvas_circle(buf, cw, ch, cx, cy - 1, 7, c_pink);
        canvas_circle(buf, cw, ch, cx, cy, 3, 0x0000);
        canvas_px(buf, cw, ch, cx - 4, cy - 4, c_gold);
        canvas_px(buf, cw, ch, cx + 4, cy - 3, c_cyan);
        canvas_px(buf, cw, ch, cx,     cy - 6, c_white);
        canvas_px(buf, cw, ch, cx - 5, cy + 1, c_orange);
        canvas_px(buf, cw, ch, cx + 4, cy + 2, c_gold);
        break;
    }
    case 7: {
        // ピザ 🍕 (こんがり耳＋とろけるチーズ三角＋サラミ＆バジル)
        for (int dy = -6; dy <= 8; dy++) {
            int half = ((8 - dy) * 9) / 14;
            if (half < 1) half = 1;
            uint16_t col = (dy <= -4) ? c_bun : c_gold;
            canvas_rect(buf, cw, ch, cx - half, cy + dy, half * 2 + 1, 1, col);
        }
        canvas_circle(buf, cw, ch, cx - 3, cy - 1, 2, c_red);
        canvas_circle(buf, cw, ch, cx + 3, cy,     2, c_red);
        canvas_circle(buf, cw, ch, cx,     cy + 4, 2, c_red);
        canvas_px(buf, cw, ch, cx + 1, cy - 2, c_green);
        break;
    }
    case 8: {
        // カレーライス 🍛 (白いお皿＋左ごはん＋右こく旨カレールー＋にんじん＆じゃがいも)
        canvas_rect(buf, cw, ch, cx - 10, cy - 1, 21, 9, c_white);
        canvas_rect(buf, cw, ch, cx - 9,  cy + 7, 19, 2, c_rice);
        canvas_rect(buf, cw, ch, cx - 8,  cy - 4, 9,  9, c_rice);    // ごはん
        canvas_rect(buf, cw, ch, cx,      cy - 2, 9,  8, c_patty);   // ルー
        canvas_rect(buf, cw, ch, cx + 2,  cy,     3,  2, c_orange);  // にんじん
        canvas_rect(buf, cw, ch, cx + 5,  cy + 2, 2,  2, c_gold);    // じゃがいも
        int st = (int)roundf(sinf(t_sec * 4.5f) * 1.5f);
        canvas_line(buf, cw, ch, cx + 3, cy - 4, cx + 3 + st, cy - 9, 1, c_cream);
        break;
    }
    default: {
        // りんご 🍎 (真っ赤なツヤりんご＋茎＋緑の葉っぱ)
        canvas_circle(buf, cw, ch, cx - 3, cy + 1, 6, c_red);
        canvas_circle(buf, cw, ch, cx + 3, cy + 1, 6, c_red);
        canvas_px(buf, cw, ch, cx - 5, cy - 2, c_white);
        canvas_px(buf, cw, ch, cx - 4, cy - 3, c_white);
        canvas_rect(buf, cw, ch, cx - 1, cy - 8, 2, 4, c_patty);
        canvas_line(buf, cw, ch, cx + 1, cy - 7, cx + 5, cy - 9, 2, c_green);
        break;
    }
    }
}

// スカイストリップ (x=0..217, y=strip_y..strip_y+strip_h-1) にシーン要素を描くヘルパー
// 全シーン共通: 連続 float 時間 t_sec (30FPS) でカクつき・ビートジャダー・途中ワープを完全排除
static void render_sky_strip(display_scene_t scene, int strip_y, int strip_h, int64_t now_ms)
{
    const int cw = 218;
    memset(s_think_eye_canvas, 0, (size_t)(cw * strip_h) * 2);

    #define SKY_PX(ax, ay, col)   canvas_px(s_think_eye_canvas, cw, strip_h, (ax), (ay) - strip_y, (col))
    #define SKY_RECT(ax, ay, w, h, col) canvas_rect(s_think_eye_canvas, cw, strip_h, (ax), (ay) - strip_y, (w), (h), (col))
    #define SKY_CIRC(ax, ay, r, col)    canvas_circle(s_think_eye_canvas, cw, strip_h, (ax), (ay) - strip_y, (r), (col))
    #define SKY_LINE(x0, y0, x1, y1, th, col) canvas_line(s_think_eye_canvas, cw, strip_h, (x0), (y0) - strip_y, (x1), (y1) - strip_y, (th), (col))

    uint16_t c_white  = to_be565(COLOR_WHITE);
    uint16_t c_gold   = to_be565(0xFFE0);
    uint16_t c_orange = to_be565(0xFD20);
    uint16_t c_pink   = to_be565(0xFB56);
    uint16_t c_red    = to_be565(0xF800);
    uint16_t c_cyan   = to_be565(0x07FF);
    uint16_t c_sky    = to_be565(0x3DDF);
    uint16_t c_lime   = to_be565(0x07E0);

    float t_sec = (float)(now_ms % 3600000LL) * 0.001f;

    if (scene == DISPLAY_SCENE_BIRTHDAY) {
        // かわいいパーティーハット (頭の中央上 x=160, y=8..50)
        for (int y = 10; y <= 48; y++) {
            int half = ((y - 10) * 18) / 38;
            uint16_t col = ((y / 6) % 2 == 0) ? c_pink : c_gold;
            SKY_RECT(160 - half, y, half * 2 + 1, 1, col);
        }
        SKY_CIRC(160, 8, 4, c_white);
        // ポンポンのやさしいきらめき
        float pom = 0.5f + 0.5f * sinf(t_sec * 3.4f);
        if (pom > 0.65f) {
            SKY_PX(160, 3, c_gold);
            SKY_PX(155, 8, c_gold);
            SKY_PX(165, 8, c_gold);
        }
        SKY_RECT(140, 48, 41, 4, c_cyan);
        // 2層パララックスでひらひら舞い落ちる滑らか紙吹雪 (上端外 -4 から下端外 60 へ自然通過)
        static const uint16_t conf_raw[5] = { 0xFB56, 0xFFE0, 0x07FF, 0x07E0, 0xFD20 };
        for (int i = 0; i < 14; i++) {
            float spd = (i % 2 == 0) ? 16.0f : 25.0f;
            float base_x = (float)((i * 15 + 11) % 204) + 7.0f;
            float sway = sinf(t_sec * (1.8f + (float)(i % 3) * 0.4f) + (float)i * 1.7f) * 6.5f;
            int cx = (int)roundf(base_x + sway);
            int cy = (int)floorf(fmodf(t_sec * spd + (float)i * 17.3f, 64.0f)) - 5;
            float spin = fabsf(cosf(t_sec * 3.8f + (float)i * 1.3f));
            int rw = 2 + (int)roundf(spin * 3.0f);
            int rh = 5 - (int)roundf(spin * 2.0f);
            SKY_RECT(cx, cy, rw, rh, to_be565(conf_raw[i % 5]));
        }
    } else if (scene == DISPLAY_SCENE_CHRISTMAS) {
        // ゆったり温かく明滅するクリスマス・イルミネーション (チカチカ感を抑えた上品な呼吸光)
        uint16_t c_dim_r = to_be565(0x7800);
        uint16_t c_dim_g = to_be565(0x03A0);
        uint16_t c_dim_y = to_be565(0x7BC0);
        for (int i = 0; i < 11; i++) {
            int lx = 10 + i * 20;
            float glow = 0.5f + 0.5f * sinf(t_sec * 2.6f - (float)i * 0.75f);
            int ci = i % 3;
            uint16_t lc = (glow > 0.45f)
                ? ((ci == 0) ? c_red : ((ci == 1) ? c_lime : c_gold))
                : ((ci == 0) ? c_dim_r : ((ci == 1) ? c_dim_g : c_dim_y));
            SKY_CIRC(lx, 5, (glow > 0.78f) ? 3 : 2, lc);
            if (glow > 0.82f) SKY_PX(lx, 4, c_white);
        }
        // サンタ帽
        for (int y = 14; y <= 46; y++) {
            int half = ((y - 14) * 22) / 32;
            SKY_RECT(160 - half, y, half * 2 + 1, 1, c_red);
        }
        SKY_RECT(135, 45, 51, 7, c_white);
        SKY_CIRC(176, 16, 5, c_white);
        // 2層パララックスでふわっと舞い降りる雪
        uint16_t c_ice = to_be565(0x9F7F);
        for (int i = 0; i < 14; i++) {
            bool near = (i % 3 == 0);
            float spd = near ? 18.0f : 11.0f;
            float base_x = (float)((i * 17 + 9) % 208) + 5.0f;
            float sway = sinf(t_sec * (near ? 1.4f : 0.9f) + (float)i * 1.9f) * (near ? 6.0f : 3.5f);
            int sx = (int)roundf(base_x + sway);
            int sy = (int)floorf(fmodf(t_sec * spd + (float)i * 13.7f, 62.0f)) - 4;
            SKY_CIRC(sx, sy, near ? 2 : 1, near ? c_white : c_ice);
        }
    } else if (scene == DISPLAY_SCENE_TANABATA) {
        uint16_t c_dim = to_be565(0x4A8F);
        for (int i = 0; i < 32; i++) {
            int sx = (i * 7 + (i % 3) * 2) % 214;
            int sy = 44 - (sx * 34) / 214 + ((i * 5) % 13) - 6;
            float tw = 0.5f + 0.5f * sinf(t_sec * 2.2f + (float)i * 0.9f);
            uint16_t sc = (tw < 0.25f) ? c_dim : ((i % 3 == 0) ? c_cyan : ((i % 3 == 1) ? c_white : c_gold));
            SKY_PX(sx, sy, sc);
        }
        static const int stars[5][2] = {{28,14},{70,34},{115,16},{158,28},{198,14}};
        for (int i = 0; i < 5; i++) {
            float tw = 0.5f + 0.5f * sinf(t_sec * 2.4f + (float)i * 1.35f);
            int r = (tw > 0.78f) ? 4 : ((tw > 0.42f) ? 2 : 1);
            uint16_t sc = (i == 1) ? c_pink : ((i == 4) ? c_cyan : c_gold);
            SKY_LINE(stars[i][0] - r, stars[i][1], stars[i][0] + r, stars[i][1], 1, sc);
            SKY_LINE(stars[i][0], stars[i][1] - r, stars[i][0], stars[i][1] + r, 1, sc);
            if (r >= 2) SKY_PX(stars[i][0], stars[i][1], c_white);
        }
    } else if (scene == DISPLAY_SCENE_NIGHT) {
        // 洗練された夜空: ふんわり光輪付き三日月 + 滑らかに呼吸するダイヤ星 + 緩急ある流れ星
        uint16_t c_halo   = to_be565(0x3140);
        uint16_t c_moon   = to_be565(0xFFE6);
        uint16_t c_dimst  = to_be565(0x4A8F);
        uint16_t c_palec  = to_be565(0x9F3F);

        static const int dust[12][2] = {
            {64,10},{88,26},{114,44},{146,20},{176,10},{204,26},
            {72,46},{100,12},{126,30},{156,46},{186,38},{210,12}
        };
        for (int i = 0; i < 12; i++) {
            float tw = 0.5f + 0.5f * sinf(t_sec * 1.5f + (float)i * 1.4f);
            if (tw > 0.22f) SKY_PX(dust[i][0], dust[i][1], (tw > 0.80f) ? c_palec : c_dimst);
        }

        // 三日月 (x=116, y=26 — 時計と完全非干渉)
        SKY_CIRC(116, 26, 17, c_halo);
        SKY_CIRC(116, 26, 14, c_moon);
        SKY_CIRC(123, 22, 12, 0x0000);
        float mtw = 0.5f + 0.5f * sinf(t_sec * 2.1f);
        SKY_PX(128, 22, c_white);
        if (mtw > 0.55f) {
            SKY_PX(127, 22, c_gold); SKY_PX(129, 22, c_gold);
            SKY_PX(128, 21, c_gold); SKY_PX(128, 23, c_gold);
        }

        // 滑らかに瞬く4点ダイヤ星
        static const int nstars[7][2] = {{26,38},{66,34},{150,16},{178,34},{202,16},{154,46},{198,44}};
        for (int i = 0; i < 7; i++) {
            float tw = 0.5f + 0.5f * sinf(t_sec * 2.1f + (float)i * 1.15f);
            int r = (tw > 0.78f) ? 4 : ((tw > 0.45f) ? 2 : 1);
            uint16_t sc = (i % 3 == 0) ? c_gold : ((i % 3 == 1) ? c_palec : c_white);
            SKY_LINE(nstars[i][0] - r, nstars[i][1], nstars[i][0] + r, nstars[i][1], 1, sc);
            SKY_LINE(nstars[i][0], nstars[i][1] - r, nstars[i][0], nstars[i][1] + r, 1, sc);
            if (r >= 2) SKY_PX(nstars[i][0], nstars[i][1], c_white);
        }

        // すーっと加速して消える滑らかな流れ星 (5.2秒周期のうち0.75秒)
        float st = fmodf(t_sec, 5.2f);
        if (st < 0.75f) {
            float u = st / 0.75f;
            float e = 1.0f - (1.0f - u) * (1.0f - u);
            int hx = 212 - (int)roundf(e * 124.0f);
            int hy = 6 + (int)roundf(e * 30.0f);
            int tlen = (int)roundf(22.0f * sinf(u * (float)M_PI));
            if (tlen >= 2) {
                SKY_LINE(hx + tlen, hy - tlen / 4, hx + tlen / 3, hy - tlen / 12, 1, c_dimst);
                SKY_LINE(hx + tlen / 2, hy - tlen / 8, hx, hy, 1, c_palec);
                SKY_CIRC(hx, hy, 1, c_white);
            }
        }
    } else if (scene == DISPLAY_SCENE_SUNNY) {
        // 太陽 (x=114, y=26): 滑らかに回転し、光条が柔らかく呼吸する
        float ray_pulse = sinf(t_sec * 2.4f) * 1.2f;
        SKY_CIRC(114, 26, 11, c_gold);
        SKY_CIRC(114, 26, 8, c_orange);
        float ang0 = t_sec * 1.15f;
        for (int k = 0; k < 8; k++) {
            float a = ang0 + k * ((float)M_PI / 4.0f);
            float r2 = 18.5f + ((k % 2 == 0) ? ray_pulse : -ray_pulse);
            int x1 = 114 + (int)roundf(cosf(a) * 14.0f);
            int y1 = 26 + (int)roundf(sinf(a) * 14.0f);
            int x2 = 114 + (int)roundf(cosf(a) * r2);
            int y2 = 26 + (int)roundf(sinf(a) * r2);
            SKY_LINE(x1, y1, x2, y2, 2, c_gold);
        }
        // 快晴の空を途切れず優雅に横断する 3 羽の鳥 (画面外 -14 から 232 へ自然に出入り＋滑らか羽ばたき)
        for (int b = 0; b < 3; b++) {
            float bspd = 26.0f + (float)b * 6.5f;
            int bx = -14 + (int)floorf(fmodf(t_sec * bspd + (float)b * 83.0f, 246.0f));
            float base_y = (b == 0) ? 39.0f : ((b == 1) ? 16.0f : 32.0f);
            int by = (int)roundf(base_y + sinf(t_sec * 2.8f + (float)b * 2.1f) * 3.0f);
            int flap = (int)roundf(sinf(t_sec * 8.5f + (float)b * 2.4f) * 4.5f);
            uint16_t bc = (b == 1) ? c_cyan : c_white;
            SKY_LINE(bx - 7, by + flap, bx, by, 2, bc);
            SKY_LINE(bx, by, bx + 7, by + flap, 2, bc);
        }
    } else if (scene == DISPLAY_SCENE_RAIN || scene == DISPLAY_SCENE_LIGHT_RAIN || scene == DISPLAY_SCENE_HEAVY_RAIN) {
        if (scene == DISPLAY_SCENE_HEAVY_RAIN) {
            uint16_t c_rcloud = to_be565(0x31C8);
            for (int cx = 96; cx <= 204; cx += 24) {
                SKY_CIRC(cx, 10, 14, c_rcloud);
            }
        }
        // 頭の上のかわいい傘ドーム (cx=160, y=18..44)
        for (int dy = -22; dy <= 0; dy++) {
            float t = 1.0f - (float)(dy * dy) / (22.0f * 22.0f);
            if (t <= 0.0f) continue;
            int half = (int)(36.0f * sqrtf(t));
            int y = 40 + dy;
            SKY_RECT(160 - half, y, half * 2 + 1, 1, c_sky);
            int sh = half / 3;
            SKY_RECT(160 - sh, y, sh * 2 + 1, 1, c_white);
        }
        SKY_RECT(159, 12, 3, 6, c_gold);
        SKY_RECT(159, 41, 3, 12, c_gold);

        int drop_cnt   = (scene == DISPLAY_SCENE_LIGHT_RAIN) ? 6  : ((scene == DISPLAY_SCENE_HEAVY_RAIN) ? 26 : 15);
        float drop_spd = (scene == DISPLAY_SCENE_LIGHT_RAIN) ? 58.0f : ((scene == DISPLAY_SCENE_HEAVY_RAIN) ? 148.0f : 96.0f);
        int drop_dx    = (scene == DISPLAY_SCENE_LIGHT_RAIN) ? -2 : ((scene == DISPLAY_SCENE_HEAVY_RAIN) ? -6 : -4);
        int drop_len   = (scene == DISPLAY_SCENE_LIGHT_RAIN) ? 6  : ((scene == DISPLAY_SCENE_HEAVY_RAIN) ? 14 : 10);
        uint16_t c_pale_rain = to_be565(0x7FBF);
        for (int i = 0; i < drop_cnt; i++) {
            int rx = (i * (210 / drop_cnt) + 6 + (i % 3) * 3) % 212;
            int ry = (int)floorf(fmodf(t_sec * drop_spd + (float)i * 21.7f, 74.0f)) - 14;
            if (rx >= 122 && rx <= 198 && ry >= 30) continue;
            uint16_t dc = (scene == DISPLAY_SCENE_LIGHT_RAIN) ? c_pale_rain
                        : ((scene == DISPLAY_SCENE_HEAVY_RAIN && (i % 3 == 0)) ? c_white : c_cyan);
            int thick = (scene == DISPLAY_SCENE_HEAVY_RAIN && (i % 4 == 0)) ? 2 : 1;
            SKY_LINE(rx, ry, rx + drop_dx, ry + drop_len, thick, dc);
        }
    } else if (scene == DISPLAY_SCENE_SUNNY_CLOUDY) {
        int drift = (int)roundf(sinf(t_sec * 1.1f) * 6.0f);
        uint16_t c_cl_hi = to_be565(0xEF7D);
        uint16_t c_cl_sh = to_be565(0x94B2);

        SKY_CIRC(116, 22, 10, c_gold);
        SKY_CIRC(116, 22, 7, c_orange);
        float ang0 = t_sec * 1.15f;
        for (int k = 0; k < 8; k++) {
            float a = ang0 + k * ((float)M_PI / 4.0f);
            int x1 = 116 + (int)roundf(cosf(a) * 13.0f);
            int y1 = 22 + (int)roundf(sinf(a) * 13.0f);
            int x2 = 116 + (int)roundf(cosf(a) * 17.0f);
            int y2 = 22 + (int)roundf(sinf(a) * 17.0f);
            SKY_LINE(x1, y1, x2, y2, 2, c_gold);
        }
        int cx = 162 + drift;
        SKY_CIRC(cx - 18, 39, 10, c_cl_sh); SKY_CIRC(cx + 2, 37, 13, c_cl_sh); SKY_CIRC(cx + 22, 40, 10, c_cl_sh);
        SKY_CIRC(cx - 17, 36, 10, c_cl_hi); SKY_CIRC(cx + 1, 33, 13, c_cl_hi); SKY_CIRC(cx + 20, 37, 9, c_cl_hi);
        SKY_RECT(cx - 18, 38, 40, 8, c_cl_hi);
        int lx = 44 - (int)roundf(sinf(t_sec * 0.85f) * 4.0f);
        SKY_CIRC(lx - 11, 44, 7, c_cl_sh); SKY_CIRC(lx, 41, 9, c_cl_hi); SKY_CIRC(lx + 11, 44, 7, c_cl_hi);
    } else if (scene == DISPLAY_SCENE_CLOUDY) {
        int d1 = (int)roundf(sinf(t_sec * 0.9f) * 8.0f);
        int d2 = (int)roundf(cosf(t_sec * 1.25f) * 6.0f);
        uint16_t c_cl_hi = to_be565(0xCE79);
        uint16_t c_cl_md = to_be565(0x8C71);
        uint16_t c_cl_sh = to_be565(0x5ACB);

        int c1 = 152 + d1;
        SKY_CIRC(c1 - 24, 30, 11, c_cl_sh); SKY_CIRC(c1 - 6, 24, 15, c_cl_md);
        SKY_CIRC(c1 + 14, 26, 13, c_cl_md); SKY_CIRC(c1 + 28, 32, 10, c_cl_sh);
        SKY_CIRC(c1 - 22, 28, 10, c_cl_hi); SKY_CIRC(c1 - 4, 22, 13, c_cl_hi); SKY_CIRC(c1 + 14, 25, 11, c_cl_hi);
        SKY_RECT(c1 - 24, 29, 52, 9, c_cl_hi);

        int c2 = 48 + d2;
        SKY_CIRC(c2 - 14, 43, 8, c_cl_sh); SKY_CIRC(c2, 39, 10, c_cl_hi); SKY_CIRC(c2 + 14, 43, 8, c_cl_hi);
        SKY_RECT(c2 - 14, 43, 28, 6, c_cl_hi);
    } else if (scene == DISPLAY_SCENE_TYPHOON) {
        for (int i = 0; i < 9; i++) {
            float spd = 175.0f + (float)(i % 3) * 35.0f;
            int wx = 232 - (int)floorf(fmodf(t_sec * spd + (float)i * 31.0f, 268.0f));
            int wy = 6 + i * 6;
            int len = 24 + (i % 3) * 10;
            uint16_t wc = (i % 2 == 0) ? c_cyan : c_white;
            SKY_LINE(wx, wy, wx - len, wy + 5, 2, wc);
        }
        for (int i = 0; i < 4; i++) {
            int lx = 226 - (int)floorf(fmodf(t_sec * 140.0f + (float)i * 61.0f, 244.0f));
            int ly = 14 + i * 10 + (int)roundf(sinf(t_sec * 7.5f + (float)i * 1.9f) * 6.0f);
            SKY_CIRC(lx, ly, 3, (i % 2 == 0) ? c_lime : c_orange);
        }
    } else if (scene == DISPLAY_SCENE_CELEBRATE) {
        // 真のワンショット「パーン！」演出:
        //   0..900ms  : 左右クラッカーから頭上へ紙テープ＆カラフル紙吹雪が一気に噴き上がる
        //   900..2600ms: 紙テープと紙吹雪が重力＋ふわっと空気抵抗で自然に舞い落ちて画面外へ抜ける
        //   2600ms以降 : 再発射・ループ一切なし！上品な小さな星くずだけが静かにきらめく余韻へ
        static const uint16_t cel_cols[6] = { 0xFB56, 0xFFE0, 0x07FF, 0x07E0, 0xFD20, 0xF800 };
        float el_s = (float)(now_ms - s_scene_start_ms) * 0.001f;
        if (el_s < 0.0f) el_s = 0.0f;

        // 1. ワンショット頭上紙テープ (0.20s〜1.85s で放物線を描いて上空を通過し、下へひらひら落ち切る!)
        if (el_s >= 0.18f && el_s <= 1.95f) {
            float p = (el_s - 0.18f) / 1.77f;          // 0 -> 1
            float head = (p < 0.45f) ? (1.0f - powf(1.0f - p / 0.45f, 3.0f)) : 1.0f;
            float tail = (p > 0.35f) ? ((p - 0.35f) / 0.65f) : 0.0f;
            tail = tail * tail;                         // 尻尾が自然に離れて飛び抜ける!
            float fall_y = (p > 0.38f) ? ((p - 0.38f) * (p - 0.38f) * 68.0f) : 0.0f;
            int t0 = (int)(tail * 44.0f);
            int t1 = (int)(head * 44.0f);
            if (t1 - t0 >= 3) {
                for (int r = 0; r < 2; r++) {
                    uint16_t col_l = to_be565(cel_cols[(r * 2) % 6]);
                    uint16_t col_r = to_be565(cel_cols[(r * 2 + 1) % 6]);
                    int prev_lx = -999, prev_ly = -999;
                    int prev_rx = -999, prev_ry = -999;
                    for (int t = t0; t <= t1; t += 2) {
                        float tf = (float)t;
                        float wl = sinf(tf * 0.28f - el_s * 5.2f + (float)r * 1.9f) * 3.0f;
                        float wr = cosf(tf * 0.28f - el_s * 5.2f + (float)r * 1.9f) * 3.0f;
                        int lx = 6 + (int)roundf(tf * 2.05f);
                        int ly = 54 - r * 8 - (int)roundf(tf * 0.95f - tf * tf * 0.0085f - wl - fall_y);
                        int rx = 211 - (int)roundf(tf * 2.05f);
                        int ry = 54 - r * 8 - (int)roundf(tf * 0.95f - tf * tf * 0.0085f - wr - fall_y);
                        if (prev_lx != -999) {
                            SKY_LINE(prev_lx, prev_ly, lx, ly, 2, col_l);
                            SKY_LINE(prev_rx, prev_ry, rx, ry, 2, col_r);
                        }
                        prev_lx = lx; prev_ly = ly;
                        prev_rx = rx; prev_ry = ry;
                    }
                }
            }
        }

        // 2. ワンショット飛び散り紙吹雪 (0.12s〜2.55s: 左右から放物線で打ち上がり、ひらひら落ちきって終了!)
        if (el_s >= 0.10f && el_s <= 2.65f) {
            for (int i = 0; i < 20; i++) {
                float delay = 0.10f + (float)(i % 5) * 0.045f;
                float dt = el_s - delay;
                if (dt < 0.0f) continue;
                bool from_l = (i % 2 == 0);
                float vx = (from_l ? 1.0f : -1.0f) * (42.0f + (float)((i * 19) % 58));
                float vy0 = -(56.0f + (float)((i * 13) % 34));
                // 空気抵抗で横速度が減衰しつつ、重力でふわっと落下
                float drag = 1.0f - expf(-dt * 1.6f);
                float fx = (from_l ? 10.0f : 207.0f) + vx * (drag / 1.6f)
                         + sinf(dt * 4.5f + (float)i * 1.7f) * (dt * 4.0f);
                float fy = 55.0f + vy0 * (drag / 1.6f) + 26.0f * dt * dt;
                int cx = (int)roundf(fx);
                int cy = (int)roundf(fy);
                if (cy < -4 || cy > 58 || cx < 2 || cx > 214) continue;
                uint16_t cc = to_be565(cel_cols[i % 6]);
                float spin = fabsf(cosf(dt * 7.5f + (float)i));
                int rw = 2 + (int)roundf(spin * 3.0f);
                int rh = 5 - (int)roundf(spin * 2.0f);
                SKY_RECT(cx, cy, rw, rh, cc);
            }
        }

        // 3. お祝いの余韻: やさしく静かに呼吸する4芒星 (ループ破裂ではなく上品なきらめきのみ)
        static const int cstars[4][2] = {{42,16},{96,12},{148,18},{194,15}};
        float star_in = (el_s < 0.25f) ? (el_s / 0.25f) : 1.0f;
        for (int i = 0; i < 4; i++) {
            float tw = (0.5f + 0.5f * sinf(t_sec * 2.2f + (float)i * 1.6f)) * star_in;
            int r = (tw > 0.72f) ? 4 : ((tw > 0.35f) ? 2 : 1);
            uint16_t sc = (i % 2 == 0) ? c_gold : c_white;
            SKY_LINE(cstars[i][0] - r, cstars[i][1], cstars[i][0] + r, cstars[i][1], 1, sc);
            SKY_LINE(cstars[i][0], cstars[i][1] - r, cstars[i][0], cstars[i][1] + r, 1, sc);
            if (r >= 3) SKY_PX(cstars[i][0], cstars[i][1], c_white);
        }
    } else if (scene == DISPLAY_SCENE_SNOW) {
        uint16_t c_ice   = to_be565(0x9F7F);
        uint16_t c_cloud = to_be565(0x636F);
        SKY_CIRC(36, 10, 12, c_cloud); SKY_CIRC(52, 8, 14, c_cloud); SKY_CIRC(68, 11, 11, c_cloud);
        SKY_CIRC(142, 9, 13, c_cloud); SKY_CIRC(160, 7, 15, c_cloud); SKY_CIRC(178, 10, 12, c_cloud);
        // 2層パララックス雪片＋結晶 (上端外 -4 〜 下端外 60 へ滑らか落下)
        for (int i = 0; i < 18; i++) {
            bool crystal = (i % 3 == 0);
            float spd = crystal ? 16.0f : ((i % 2 == 0) ? 21.0f : 11.0f);
            float base_x = (float)((i * 12 + 7) % 206) + 5.0f;
            float sway = sinf(t_sec * (crystal ? 1.3f : 1.7f) + (float)i * 1.6f) * (crystal ? 6.5f : 4.5f);
            int sx = (int)roundf(base_x + sway);
            int sy = (int)floorf(fmodf(t_sec * spd + (float)i * 12.3f, 64.0f)) - 4;
            if (crystal) {
                SKY_LINE(sx - 3, sy, sx + 3, sy, 1, c_white);
                SKY_LINE(sx, sy - 3, sx, sy + 3, 1, c_white);
                SKY_PX(sx - 2, sy - 2, c_ice); SKY_PX(sx + 2, sy - 2, c_ice);
                SKY_PX(sx - 2, sy + 2, c_ice); SKY_PX(sx + 2, sy + 2, c_ice);
            } else {
                SKY_CIRC(sx, sy, (i % 2 == 0) ? 2 : 1, (i % 4 == 1) ? c_ice : c_white);
            }
        }
    } else if (scene == DISPLAY_SCENE_THUNDER) {
        uint16_t c_dark  = to_be565(0x2967);
        uint16_t c_dark2 = to_be565(0x422B);
        float lt = fmodf(t_sec, 3.6f);
        bool bolt1 = (lt > 0.30f && lt < 0.42f) || (lt > 0.48f && lt < 0.56f);
        bool bolt2 = (lt > 2.15f && lt < 2.27f);
        uint16_t cl_col = (bolt1 || bolt2) ? c_dark2 : c_dark;

        for (int cx = 18; cx <= 202; cx += 26) {
            SKY_CIRC(cx, 12, 16, cl_col);
            SKY_CIRC(cx + 12, 8, 13, c_dark);
        }
        for (int i = 0; i < 16; i++) {
            int rx = (i * 14 + 5) % 212;
            int ry = 14 + (int)floorf(fmodf(t_sec * 135.0f + (float)i * 19.3f, 52.0f)) - 8;
            SKY_LINE(rx, ry, rx - 5, ry + 11, 1, c_cyan);
        }
        if (bolt1) {
            SKY_LINE(66, 16, 54, 30, 3, c_gold);
            SKY_LINE(54, 30, 68, 34, 3, c_gold);
            SKY_LINE(68, 34, 52, 53, 2, c_white);
            SKY_LINE(66, 16, 56, 29, 1, c_white);
        }
        if (bolt2) {
            SKY_LINE(162, 15, 174, 29, 3, c_gold);
            SKY_LINE(174, 29, 158, 35, 3, c_gold);
            SKY_LINE(158, 35, 172, 53, 2, c_white);
            SKY_LINE(162, 15, 172, 28, 1, c_white);
        }
    } else if (scene == DISPLAY_SCENE_EATING) {
        // 食事シーン上部はすっきりクリーンに保ち、複数の食べ物を並べない (主役は口元へ運ばれる1品だけ!)
    }

    #undef SKY_PX
    #undef SKY_RECT
    #undef SKY_CIRC
    #undef SKY_LINE

    // シーン背景の上でもリアルタイム時計をちらつき 0% で常時保護合成
    if (strip_y < 22) {
        overlay_clock_on_canvas(s_think_eye_canvas, cw, strip_h, 0, strip_y, true);
    }
}

// 本格パーティークラッカー描画 (🎉 3D紅白金しま模様コーン＋立体口元＋引きひも＋ワンショット「パーン！」発射)
// 発射時に一瞬だけ反動キック→破裂フラッシュ→4本テープ＆星粒が飛び出して離脱し、以降は静かに静止（再ループゼロ！）
static void draw_cracker_in_box(uint16_t *buf, int cw, int ch, bool is_left, int64_t now_ms)
{
    uint16_t c_white   = to_be565(0xFFFF);
    uint16_t c_w_sh    = to_be565(0xBDF7);
    uint16_t c_gold    = to_be565(0xFFE0);
    uint16_t c_gold_hi = to_be565(0xFFF6);
    uint16_t c_gold_sh = to_be565(0xBC00);
    uint16_t c_red     = to_be565(0xF800);
    uint16_t c_red_hi  = to_be565(0xFB2D);
    uint16_t c_red_sh  = to_be565(0x9800);
    uint16_t c_mouth1  = to_be565(0x3800);
    uint16_t c_mouth2  = to_be565(0x1800);
    uint16_t c_str     = to_be565(0xDF1D);
    static const uint16_t rib_cols[4] = { 0xFB56, 0x07FF, 0xFFE0, 0x07E0 };

    float el_s = (float)(now_ms - s_scene_start_ms) * 0.001f;
    if (el_s < 0.0f) el_s = 0.0f;

    // 発射の瞬間 (0..180ms) に筒が左下へ 2px キュッと反動キックして元に戻る物理感！
    int kick = 0;
    if (el_s < 0.18f) {
        kick = (int)roundf(sinf((el_s / 0.18f) * (float)M_PI) * 2.2f);
    }

    #define CRK_PX(lx, ly, col) canvas_px(buf, cw, ch, is_left ? (lx) : (cw - 1 - (lx)), (ly), (col))
    #define CRK_CIRC(lx, ly, r, col) canvas_circle(buf, cw, ch, is_left ? (lx) : (cw - 1 - (lx)), (ly), (r), (col))
    #define CRK_LINE(x0, y0, x1, y1, th, col) canvas_line(buf, cw, ch, \
        is_left ? (x0) : (cw - 1 - (x0)), (y0), is_left ? (x1) : (cw - 1 - (x1)), (y1), (th), (col))

    // 1. 引きひも＆小さな引き輪 (反動に追従)
    int kx = -kick, ky = kick;
    CRK_PX(8 + kx, 49 + ky, c_str); CRK_PX(7 + kx, 50 + ky, c_str); CRK_PX(6 + kx, 51 + ky, c_str);
    CRK_PX(5 + kx, 52 + ky, c_str); CRK_PX(4 + kx, 52 + ky, c_str); CRK_PX(3 + kx, 51 + ky, c_str);
    CRK_CIRC(3 + kx, 49 + ky, 2, c_red);
    CRK_PX(3 + kx, 49 + ky, c_gold);

    // 2. 立体3D斜めストライプ・三角コーン本体
    const float tip_x = 9.0f + (float)kx, tip_y = 48.0f + (float)ky;
    const float cone_len = 29.7f;
    const float inv_s2 = 0.70710678f;

    for (int ly = 12; ly <= 54; ly++) {
        for (int lx = 2; lx <= 46; lx++) {
            float dx = (float)lx - tip_x;
            float dy = tip_y - (float)ly;
            float u = (dx + dy) * inv_s2;
            float v = (dx - dy) * inv_s2;

            float du = (u - cone_len) / 3.6f;
            float dv = v / 12.2f;
            float ed = du * du + dv * dv;
            if (ed <= 1.0f) {
                float ruffle = 0.62f + 0.06f * sinf(v * 0.95f);
                if (ed >= ruffle) {
                    CRK_PX(lx, ly, (v < 0.0f) ? c_gold_hi : c_gold);
                } else if (ed >= 0.25f) {
                    CRK_PX(lx, ly, c_mouth1);
                } else {
                    CRK_PX(lx, ly, c_mouth2);
                }
                continue;
            }

            if (u < 0.0f || u > cone_len) continue;
            float half_w = 1.6f + (u / cone_len) * 10.6f;
            if (fabsf(v) > half_w) continue;

            if (fabsf(v) >= half_w - 1.05f || u <= 1.2f) {
                CRK_PX(lx, ly, (v < 0.0f) ? c_gold_hi : c_gold_sh);
                continue;
            }

            float vn = v / half_w;
            int band = ((int)(u * 0.44f + v * 0.26f + 40.0f)) & 3;
            uint16_t col;
            if (band == 0 || band == 2) {
                col = (vn < -0.28f) ? c_red_hi : ((vn > 0.42f) ? c_red_sh : c_red);
            } else if (band == 1) {
                col = (vn < -0.28f) ? c_gold_hi : ((vn > 0.42f) ? c_gold_sh : c_gold);
            } else {
                col = (vn > 0.35f) ? c_w_sh : c_white;
            }
            CRK_PX(lx, ly, col);
        }
    }

    // 3. 一度きりの「パーン！」破裂フラッシュ (0..220ms で閃いてスッと消え、二度と出ない)
    if (el_s < 0.22f) {
        float fu = el_s / 0.22f;
        int fl = (int)roundf(sinf(fu * (float)M_PI) * 12.0f) + 2;
        CRK_LINE(31 + kx, 26 + ky, 31 + kx + fl, 26 + ky - fl, 2, c_white);
        CRK_LINE(30 + kx, 24 + ky, 30 + kx + fl / 2, 24 + ky - fl, 1, c_gold_hi);
        CRK_LINE(33 + kx, 27 + ky, 33 + kx + fl, 27 + ky - fl / 3, 1, c_gold_hi);
        CRK_CIRC(32 + kx, 25 + ky, (fu < 0.5f) ? 3 : 2, c_white);
    }

    // 4. 4本のくるくる紙テープ: 0..340ms で勢いよく噴き出し、340..920ms で口元から離れて外へ飛び抜ける (以降一切出ない!)
    if (el_s < 0.96f) {
        float head = (el_s < 0.34f) ? (1.0f - powf(1.0f - el_s / 0.34f, 3.0f)) : 1.0f;
        float tail = (el_s > 0.30f) ? ((el_s - 0.30f) / 0.66f) : 0.0f;
        tail = tail * tail;
        int t0 = (int)(tail * 34.0f);
        int t1 = (int)(head * 34.0f);
        if (t1 - t0 >= 2) {
            for (int r = 0; r < 4; r++) {
                uint16_t rcol = to_be565(rib_cols[r]);
                int px_prev = -999, py_prev = -999;
                for (int t = t0; t <= t1; t += 2) {
                    float tf = (float)t;
                    float wave = sinf(tf * 0.46f - el_s * 7.5f + (float)r * 1.6f);
                    int rx, ry;
                    if (r == 0) {
                        rx = 30 + (int)roundf(tf * 0.42f + wave * 2.4f);
                        ry = 26 - (int)roundf(tf * 1.05f);
                    } else if (r == 1) {
                        rx = 31 + (int)roundf(tf * 0.85f + wave * 2.2f);
                        ry = 25 - (int)roundf(tf * 0.85f);
                    } else if (r == 2) {
                        rx = 28 + (int)roundf(tf * 0.14f + wave * 2.3f);
                        ry = 24 - (int)roundf(tf * 1.00f);
                    } else {
                        rx = 32 + (int)roundf(tf * 0.92f);
                        ry = 28 - (int)roundf(tf * 0.34f + wave * 2.2f);
                    }
                    if (px_prev != -999) {
                        CRK_LINE(px_prev, py_prev, rx, ry, 2, rcol);
                    }
                    px_prev = rx;
                    py_prev = ry;
                }
            }
        }
    }

    // 5. 発射直後に勢いよく放物線で飛び抜ける星粒 (0..820ms で一度だけ飛び出し、以降ゼロ!)
    if (el_s < 0.85f) {
        for (int j = 0; j < 6; j++) {
            float dt = el_s - (float)j * 0.035f;
            if (dt < 0.0f) continue;
            float drag = (1.0f - expf(-dt * 2.0f)) / 2.0f;
            float vx = 34.0f + (float)(j % 3) * 16.0f;
            float vy = -(54.0f - (float)(j % 3) * 10.0f);
            int sx = 32 + (int)roundf(vx * drag);
            int sy = 25 + (int)roundf(vy * drag + 48.0f * dt * dt);
            uint16_t sc = to_be565(rib_cols[j % 4]);
            if (j % 2 == 0) {
                CRK_PX(sx, sy, c_white);
                CRK_PX(sx - 1, sy, sc); CRK_PX(sx + 1, sy, sc);
                CRK_PX(sx, sy - 1, sc); CRK_PX(sx, sy + 1, sc);
            } else {
                CRK_PX(sx, sy, sc); CRK_PX(sx + 1, sy, sc);
                CRK_PX(sx, sy + 1, sc); CRK_PX(sx + 1, sy + 1, c_white);
            }
        }
    }

    #undef CRK_PX
    #undef CRK_CIRC
    #undef CRK_LINE
}

// クラッカー直上 (part==0, y=56..111) のワンショット破裂通過ゾーン (抜け切った後は静かに消える!)
static void draw_cracker_burst_upper(uint16_t *buf, int cw, int ch, bool is_left, int64_t now_ms)
{
    uint16_t c_white = to_be565(0xFFFF);
    uint16_t c_gold  = to_be565(0xFFE0);
    static const uint16_t cel_cols[5] = { 0xFB56, 0x07FF, 0xFFE0, 0x07E0, 0xFD20 };

    #define UCRK_PX(lx, ly, col) canvas_px(buf, cw, ch, is_left ? (lx) : (cw - 1 - (lx)), (ly), (col))
    #define UCRK_RECT(lx, ly, w, h, col) canvas_rect(buf, cw, ch, is_left ? (lx) : (cw - (lx) - (w)), (ly), (w), (h), (col))
    #define UCRK_LINE(x0, y0, x1, y1, th, col) canvas_line(buf, cw, ch, \
        is_left ? (x0) : (cw - 1 - (x0)), (y0), is_left ? (x1) : (cw - 1 - (x1)), (y1), (th), (col))

    float el_s = (float)(now_ms - s_scene_start_ms) * 0.001f;
    if (el_s < 0.0f) el_s = 0.0f;

    // 1. 下のクラッカーから 0.14s〜1.25s で上へ突き抜けて離脱するワンショット紙テープ (再発射ゼロ!)
    if (el_s >= 0.12f && el_s <= 1.30f) {
        float p = (el_s - 0.12f) / 1.18f;
        float head = (p < 0.42f) ? (1.0f - powf(1.0f - p / 0.42f, 3.0f)) : 1.0f;
        float tail = (p > 0.36f) ? ((p - 0.36f) / 0.64f) : 0.0f;
        tail = tail * tail;
        int t0 = (int)(tail * 54.0f);
        int t1 = (int)(head * 54.0f);
        if (t1 - t0 >= 3) {
            for (int r = 0; r < 2; r++) {
                uint16_t col = to_be565(cel_cols[r]);
                int px_prev = -999, py_prev = -999;
                for (int t = t0; t <= t1; t += 3) {
                    float tf = (float)t;
                    float wave = sinf(tf * 0.34f - el_s * 6.0f + (float)r * 2.1f);
                    int rx = ((r == 0) ? 40 : 30) + (int)roundf(wave * 3.5f) + (r == 0 ? (t / 7) : -(t / 6));
                    int ry = 55 - t;
                    if (px_prev != -999) {
                        UCRK_LINE(px_prev, py_prev, rx, ry, 2, col);
                    }
                    px_prev = rx;
                    py_prev = ry;
                }
            }
        }
    }

    // 2. ワンショット舞い落ち紙吹雪 (0.20s〜2.40s で上空から舞い落ちて消え、以降はループしない!)
    if (el_s >= 0.18f && el_s <= 2.45f) {
        for (int i = 0; i < 6; i++) {
            float dt = el_s - (0.18f + (float)i * 0.07f);
            if (dt < 0.0f) continue;
            float drag = (1.0f - expf(-dt * 1.5f)) / 1.5f;
            float fx = 34.0f - (float)(i * 5) + sinf(dt * 4.2f + (float)i * 1.8f) * 5.0f;
            float fy = 52.0f - (44.0f + (float)(i % 3) * 14.0f) * drag + 28.0f * dt * dt;
            int cx = (int)roundf(fx);
            int cy = (int)roundf(fy);
            if (cy < -4 || cy > ch + 2) continue;
            uint16_t cc = to_be565(cel_cols[i % 5]);
            float spin = fabsf(cosf(dt * 7.0f + (float)i));
            int rw = 2 + (int)roundf(spin * 2.0f);
            int rh = 4 - (int)roundf(spin * 2.0f);
            UCRK_RECT(cx, cy, rw, rh, cc);
        }
    }

    // 3. 破裂の余韻: 0.15s〜1.20s でふわっと光って静かに消える星きらめき
    if (el_s >= 0.15f && el_s <= 1.40f) {
        float fade = sinf(((el_s - 0.15f) / 1.25f) * (float)M_PI);
        int sr = (fade > 0.6f) ? 4 : ((fade > 0.25f) ? 2 : 1);
        UCRK_LINE(16 - sr, 18, 16 + sr, 18, 1, c_gold);
        UCRK_LINE(16, 18 - sr, 16, 18 + sr, 1, c_gold);
        UCRK_PX(16, 18, c_white);
        if (sr >= 2) {
            int sr2 = sr - 1;
            UCRK_LINE(40 - sr2, 28, 40 + sr2, 28, 1, c_white);
            UCRK_LINE(40, 28 - sr2, 40, 28 + sr2, 1, c_white);
        }
    }

    #undef UCRK_PX
    #undef UCRK_RECT
    #undef UCRK_LINE
}

static void render_side_margin(spi_device_handle_t spi, display_scene_t scene, bool is_left, int64_t now_ms, bool include_lower)
{
    const int cw = 52, ch = 56;
    int x_off = is_left ? 4 : 264;
    int parts = include_lower ? 3 : 2;
    float t_sec = (float)(now_ms % 3600000LL) * 0.001f;

    uint16_t c_white  = to_be565(COLOR_WHITE);
    uint16_t c_cyan   = to_be565(0x07FF);
    uint16_t c_gold   = to_be565(0xFFE0);
    uint16_t c_pink   = to_be565(0xFB56);
    uint16_t c_lime   = to_be565(0x07E0);

    for (int part = 0; part < parts; part++) {
        int y_base = 56 + part * ch;
        memset(s_think_eye_canvas, 0, (size_t)(cw * ch) * 2);

        if (scene == DISPLAY_SCENE_RAIN || scene == DISPLAY_SCENE_LIGHT_RAIN || scene == DISPLAY_SCENE_HEAVY_RAIN) {
            int scnt   = (scene == DISPLAY_SCENE_LIGHT_RAIN) ? 3  : ((scene == DISPLAY_SCENE_HEAVY_RAIN) ? 11 : 6);
            float sspd = (scene == DISPLAY_SCENE_LIGHT_RAIN) ? 58.0f : ((scene == DISPLAY_SCENE_HEAVY_RAIN) ? 148.0f : 96.0f);
            int sdx    = (scene == DISPLAY_SCENE_LIGHT_RAIN) ? -2 : ((scene == DISPLAY_SCENE_HEAVY_RAIN) ? -6 : -4);
            int slen   = (scene == DISPLAY_SCENE_LIGHT_RAIN) ? 7  : ((scene == DISPLAY_SCENE_HEAVY_RAIN) ? 15 : 11);
            uint16_t c_pale = to_be565(0x7FBF);
            for (int i = 0; i < scnt; i++) {
                int rx = 6 + (i * (44 / scnt) + (i % 2) * 3) % (cw - 8);
                int ry = (int)floorf(fmodf(t_sec * sspd + (float)i * 19.3f + (float)part * 13.7f + (is_left ? 0.0f : 11.1f), (float)(ch + 20))) - 12;
                uint16_t dc = (scene == DISPLAY_SCENE_LIGHT_RAIN) ? c_pale
                            : ((scene == DISPLAY_SCENE_HEAVY_RAIN && (i % 3 == 0)) ? c_white : c_cyan);
                int th = (scene == DISPLAY_SCENE_HEAVY_RAIN && (i % 4 == 0)) ? 2 : 1;
                canvas_line(s_think_eye_canvas, cw, ch, rx, ry, rx + sdx, ry + slen, th, dc);
            }
        } else if (scene == DISPLAY_SCENE_SUNNY_CLOUDY) {
            if (part == 0) {
                for (int i = 0; i < 2; i++) {
                    int sx = 14 + i * 20 + (int)roundf(sinf(t_sec * 1.6f + (float)i * 2.1f) * 5.0f);
                    int sy = (int)floorf(fmodf(t_sec * 14.0f + (float)i * 29.0f, (float)(ch + 8))) - 4;
                    canvas_circle(s_think_eye_canvas, cw, ch, sx, sy, 2, (i == 0) ? c_gold : c_white);
                }
            } else {
                int dx = (int)roundf(sinf(t_sec * 1.15f + (is_left ? 0.0f : 1.8f)) * 5.0f);
                uint16_t c_cl = to_be565(0xDF1D);
                int cx = 24 + dx;
                canvas_circle(s_think_eye_canvas, cw, ch, cx - 8, 30, 6, c_cl);
                canvas_circle(s_think_eye_canvas, cw, ch, cx, 26, 8, c_cl);
                canvas_circle(s_think_eye_canvas, cw, ch, cx + 8, 30, 6, c_cl);
            }
        } else if (scene == DISPLAY_SCENE_CLOUDY) {
            int dx = (int)roundf(sinf(t_sec * 0.95f + (float)part * 1.5f + (is_left ? 0.0f : 2.2f)) * 6.0f);
            uint16_t c_cl1 = to_be565(0xBDF7);
            uint16_t c_cl2 = to_be565(0x7BEF);
            int cx = 25 + dx;
            canvas_circle(s_think_eye_canvas, cw, ch, cx - 9, 30, 7, c_cl2);
            canvas_circle(s_think_eye_canvas, cw, ch, cx, 25, 9, c_cl1);
            canvas_circle(s_think_eye_canvas, cw, ch, cx + 9, 30, 7, c_cl1);
        } else if (scene == DISPLAY_SCENE_SUNNY) {
            for (int i = 0; i < 3; i++) {
                float base_x = 12.0f + (float)i * 13.0f;
                int sx = (int)roundf(base_x + sinf(t_sec * 1.7f + (float)(i * 2 + part)) * 5.5f);
                int sy = (int)floorf(fmodf(t_sec * (12.0f + (float)i * 4.0f) + (float)i * 21.0f + (float)part * 17.0f, (float)(ch + 8))) - 4;
                uint16_t col = (i == 0) ? c_gold : ((i == 1) ? c_pink : c_white);
                canvas_circle(s_think_eye_canvas, cw, ch, sx, sy, 2, col);
            }
        } else if (scene == DISPLAY_SCENE_TYPHOON) {
            for (int i = 0; i < 5; i++) {
                int wx = cw + 14 - (int)floorf(fmodf(t_sec * 165.0f + (float)i * 19.0f + (float)part * 13.0f + (is_left ? 9.0f : 0.0f), (float)(cw + 34)));
                int wy = 6 + i * 11;
                canvas_line(s_think_eye_canvas, cw, ch, wx, wy, wx - 20, wy + 5, 2, (i % 2) ? c_white : c_cyan);
            }
        } else if (scene == DISPLAY_SCENE_BIRTHDAY) {
            static const uint16_t cols[4] = { 0xFB56, 0xFFE0, 0x07FF, 0x07E0 };
            for (int i = 0; i < 5; i++) {
                float base_x = 9.0f + (float)i * 8.5f;
                int cx = (int)roundf(base_x + sinf(t_sec * 2.1f + (float)(i * 2 + part)) * 4.5f);
                int cy = (int)floorf(fmodf(t_sec * (18.0f + (float)(i % 2) * 8.0f) + (float)i * 14.3f + (float)part * 11.0f + (is_left ? 0.0f : 7.5f), (float)(ch + 8))) - 4;
                float spin = fabsf(cosf(t_sec * 4.0f + (float)i));
                canvas_rect(s_think_eye_canvas, cw, ch, cx, cy, 2 + (int)roundf(spin * 2.0f), 4 - (int)roundf(spin * 1.5f), to_be565(cols[i % 4]));
            }
        } else if (scene == DISPLAY_SCENE_CHRISTMAS) {
            uint16_t c_ice = to_be565(0x9F7F);
            for (int i = 0; i < 5; i++) {
                bool near = (i % 2 == 0);
                float base_x = 8.0f + (float)i * 9.0f;
                int sx = (int)roundf(base_x + sinf(t_sec * (near ? 1.4f : 0.9f) + (float)(i + part * 2)) * (near ? 4.5f : 2.5f));
                int sy = (int)floorf(fmodf(t_sec * (near ? 18.0f : 11.0f) + (float)i * 14.7f + (float)part * 11.3f + (is_left ? 0.0f : 9.1f), (float)(ch + 8))) - 4;
                canvas_circle(s_think_eye_canvas, cw, ch, sx, sy, near ? 2 : 1, near ? c_white : c_ice);
            }
        } else if (scene == DISPLAY_SCENE_TANABATA && part == 0) {
            int sway = (int)roundf(sinf(t_sec * 2.2f) * 3.5f);
            uint16_t t1 = is_left ? c_pink : c_cyan;
            uint16_t t2 = is_left ? c_gold : c_lime;
            canvas_line(s_think_eye_canvas, cw, ch, 14, 0, 14 + sway, 10, 1, c_white);
            canvas_rect(s_think_eye_canvas, cw, ch, 9 + sway, 10, 11, 28, t1);
            canvas_line(s_think_eye_canvas, cw, ch, 36, 0, 36 - sway, 14, 1, c_white);
            canvas_rect(s_think_eye_canvas, cw, ch, 31 - sway, 14, 11, 26, t2);
        } else if (scene == DISPLAY_SCENE_NIGHT) {
            uint16_t c_dimst = to_be565(0x4A8F);
            uint16_t c_palec = to_be565(0x9F3F);
            float tw = 0.5f + 0.5f * sinf(t_sec * 2.1f + (float)part * 1.4f + (is_left ? 0.0f : 2.1f));
            int r = (tw > 0.72f) ? 3 : ((tw > 0.38f) ? 2 : 1);
            int sx = is_left ? (16 + (part % 2) * 16) : (34 - (part % 2) * 14);
            int sy = 18 + (part % 2) * 12;
            uint16_t sc = ((part + (is_left ? 0 : 1)) % 2 == 0) ? c_gold : c_palec;
            canvas_line(s_think_eye_canvas, cw, ch, sx - r, sy, sx + r, sy, 1, sc);
            canvas_line(s_think_eye_canvas, cw, ch, sx, sy - r, sx, sy + r, 1, sc);
            if (r >= 2) canvas_px(s_think_eye_canvas, cw, ch, sx, sy, c_white);
            canvas_px(s_think_eye_canvas, cw, ch, (sx + 19) % (cw - 4) + 2, (sy + 23) % (ch - 4) + 2, c_dimst);
            canvas_px(s_think_eye_canvas, cw, ch, (sx + 33) % (cw - 4) + 2, (sy + 37) % (ch - 4) + 2, c_dimst);
        } else if (scene == DISPLAY_SCENE_SNOW) {
            uint16_t c_ice = to_be565(0x9F7F);
            for (int i = 0; i < 6; i++) {
                bool crystal = (i % 3 == 0);
                float base_x = 8.0f + (float)i * 7.2f;
                int sx = (int)roundf(base_x + sinf(t_sec * 1.5f + (float)(i * 2 + part)) * 4.5f);
                int sy = (int)floorf(fmodf(t_sec * (crystal ? 15.0f : 19.0f) + (float)i * 11.3f + (float)part * 15.7f + (is_left ? 0.0f : 8.5f), (float)(ch + 8))) - 4;
                if (crystal) {
                    canvas_line(s_think_eye_canvas, cw, ch, sx - 3, sy, sx + 3, sy, 1, c_white);
                    canvas_line(s_think_eye_canvas, cw, ch, sx, sy - 3, sx, sy + 3, 1, c_white);
                } else {
                    canvas_circle(s_think_eye_canvas, cw, ch, sx, sy, (i % 2) ? 2 : 1, (i % 2) ? c_white : c_ice);
                }
            }
            if (is_left && part == 1) {
                uint16_t c_red = to_be565(0xF800);
                uint16_t c_org = to_be565(0xFD20);
                canvas_circle(s_think_eye_canvas, cw, ch, 24, 44, 10, c_white);
                canvas_circle(s_think_eye_canvas, cw, ch, 24, 29, 7, c_white);
                canvas_rect(s_think_eye_canvas, cw, ch, 17, 34, 14, 3, c_red);
                canvas_px(s_think_eye_canvas, cw, ch, 22, 27, 0x0000);
                canvas_px(s_think_eye_canvas, cw, ch, 26, 27, 0x0000);
                canvas_rect(s_think_eye_canvas, cw, ch, 24, 29, 4, 2, c_org);
            }
        } else if (scene == DISPLAY_SCENE_THUNDER) {
            float lt = fmodf(t_sec, 3.6f);
            bool side_bolt = is_left ? ((lt > 0.34f && lt < 0.44f) || (lt > 0.50f && lt < 0.56f)) : (lt > 2.18f && lt < 2.27f);
            for (int i = 0; i < 7; i++) {
                int rx = 6 + (i * 8) % (cw - 8);
                int ry = (int)floorf(fmodf(t_sec * 135.0f + (float)i * 17.3f + (float)part * 11.7f, (float)(ch + 18))) - 10;
                canvas_line(s_think_eye_canvas, cw, ch, rx, ry, rx - 5, ry + 12, 1, c_cyan);
            }
            if (side_bolt && part <= 1) {
                canvas_line(s_think_eye_canvas, cw, ch, 26, 0, 14, 24, 3, c_gold);
                canvas_line(s_think_eye_canvas, cw, ch, 14, 24, 34, 30, 3, c_gold);
                canvas_line(s_think_eye_canvas, cw, ch, 34, 30, 18, 55, 2, c_white);
            }
        } else if (scene == DISPLAY_SCENE_CELEBRATE) {
            if (part == 1) {
                draw_cracker_in_box(s_think_eye_canvas, cw, ch, is_left, now_ms);
            } else if (part == 0) {
                draw_cracker_burst_upper(s_think_eye_canvas, cw, ch, is_left, now_ms);
            }
        } else if (scene == DISPLAY_SCENE_EATING) {
            // 他の食べ物は一切表示しない！
            // 発話中（口元もぐもぐ開始前）のみ、食べる1品だけ右サイド下段に待機表示し、食べ始めたら口元へ移動
            if (!is_left && part == 1 && !s_eating_mouth_active) {
                int bob = (int)roundf(sinf(t_sec * 3.2f) * 2.5f);
                draw_food_icon_canvas(s_think_eye_canvas, cw, ch, 26, 30 + bob, s_eating_food_id, t_sec);
            }
        }

        // 歌唱中ならクリスマス雪・誕生日紙吹雪などのサイド背景の上へ音符 ♪/♫ を1パス合成!
        if (s_singing_notes_active) {
            overlay_singing_notes_on_canvas(s_think_eye_canvas, cw, ch, is_left, part * 56, now_ms);
        }

        spi_blit(spi, x_off, y_base, cw, ch, s_think_eye_canvas);
    }
}

// 顔の下エリア (x=56..263, y=176..235 — 吹き出し非表示時のみ描画!)
static void render_bottom_strip(spi_device_handle_t spi, display_scene_t scene, int64_t now_ms)
{
    const int cw = 208, strip_h = 15; // 208x15 = 3120px <= 3600px, 4ストリップで y=176..235 (60px)
    int tick = (int)(now_ms / 45);
    uint16_t c_white  = to_be565(COLOR_WHITE);
    uint16_t c_cyan   = to_be565(0x07FF);
    uint16_t c_sky    = to_be565(0x3DDF);
    uint16_t c_gold   = to_be565(0xFFE0);
    uint16_t c_pink   = to_be565(0xFB56);
    uint16_t c_lime   = to_be565(0x07E0);
    uint16_t c_green  = to_be565(0x0520);
    uint16_t c_orange = to_be565(0xFD20);

    for (int sy = 0; sy < 60; sy += strip_h) {
        memset(s_think_eye_canvas, 0, (size_t)(cw * strip_h) * 2);

        #define BOT_RECT(ax, ay, w, h, col) canvas_rect(s_think_eye_canvas, cw, strip_h, (ax), (ay) - sy, (w), (h), (col))
        #define BOT_CIRC(ax, ay, r, col)    canvas_circle(s_think_eye_canvas, cw, strip_h, (ax), (ay) - sy, (r), (col))
        #define BOT_LINE(x0, y0, x1, y1, th, col) canvas_line(s_think_eye_canvas, cw, strip_h, (x0), (y0) - sy, (x1), (y1) - sy, (th), (col))

        if (scene == DISPLAY_SCENE_SUNNY) {
            // 顔の下に広がる明るい草原と揺れるかわいいお花たち
            BOT_RECT(0, 44, cw, 16, c_green);
            for (int g = 0; g < cw; g += 8) {
                int sway = (int)(sinf((float)(tick + g) * 0.14f) * 2.0f);
                BOT_LINE(g, 46, g + sway, 38, 2, c_lime);
            }
            static const int flx[5] = { 24, 66, 104, 146, 184 };
            for (int i = 0; i < 5; i++) {
                int sw = (int)(sinf((float)(tick + i * 6) * 0.15f) * 2.0f);
                BOT_LINE(flx[i], 46, flx[i] + sw, 30, 2, c_lime);
                uint16_t fc = (i % 2 == 0) ? c_pink : c_white;
                BOT_CIRC(flx[i] + sw, 27, 4, fc);
                BOT_CIRC(flx[i] + sw, 27, 2, c_gold);
            }
        } else if (scene == DISPLAY_SCENE_RAIN) {
            // 顔の下まで降り注ぐ雨粒＋水たまりに広がる波紋！
            for (int i = 0; i < 12; i++) {
                int rx = (i * 18 + 8) % (cw - 8);
                int ry = (tick * 4 + i * 15) % 44;
                BOT_LINE(rx, ry, rx - 3, ry + 9, 1, c_cyan);
            }
            BOT_RECT(0, 50, cw, 10, to_be565(0x01AF));
            // 広がる波紋 (3か所)
            static const int px[3] = { 42, 106, 168 };
            for (int i = 0; i < 3; i++) {
                int r = ((tick + i * 7) % 16) + 2;
                BOT_RECT(px[i] - r, 52, r * 2, 2, c_sky);
                if (r < 10) BOT_RECT(px[i] - r / 2, 48 - (10 - r) / 2, 2, 2, c_cyan);
            }
        } else if (scene == DISPLAY_SCENE_TYPHOON) {
            // 顔の下もビュービュー吹き荒れる強風＋舞う木の葉
            for (int i = 0; i < 6; i++) {
                int wx = cw + 16 - ((tick * 8 + i * 37) % (cw + 40));
                int wy = 8 + i * 9;
                BOT_LINE(wx, wy, wx - 28, wy + 4, 2, (i % 2) ? c_white : c_cyan);
            }
            for (int i = 0; i < 4; i++) {
                int lx = cw - ((tick * 6 + i * 52) % (cw + 16));
                int ly = 14 + i * 11 + (int)(sinf((float)(tick + i * 5) * 0.4f) * 6.0f);
                BOT_CIRC(lx, ly, 3, (i % 2) ? c_lime : c_orange);
            }
        } else if (scene == DISPLAY_SCENE_CELEBRATE || scene == DISPLAY_SCENE_BIRTHDAY) {
            // 顔の下まで舞い落ちる紙吹雪＋キラキラ！
            static const uint16_t cols[5] = { 0xFB56, 0xFFE0, 0x07FF, 0x07E0, 0xFD20 };
            for (int i = 0; i < 16; i++) {
                int cx = (i * 14 + (int)(sinf((float)(tick + i * 4) * 0.2f) * 7.0f)) % (cw - 6);
                if (cx < 2) cx += cw - 6;
                int cy = (tick * 2 + i * 13) % 56;
                BOT_RECT(cx, cy, 5, 3, to_be565(cols[i % 5]));
            }
        } else if (scene == DISPLAY_SCENE_CHRISTMAS) {
            // 雪の積もった地面＋舞い落ちる雪
            BOT_RECT(0, 48, cw, 12, c_white);
            for (int i = 0; i < 12; i++) {
                int sx = (i * 18 + tick / 2) % cw;
                int sy = (tick + i * 11) % 48;
                BOT_CIRC(sx, sy, (i % 3 == 0) ? 2 : 1, c_white);
            }
        } else if (scene == DISPLAY_SCENE_SNOW) {
            // 雪: ふかふかの雪原＋可愛いミニ雪だるま (赤いマフラー＆にんじん鼻!) ＋舞う雪
            uint16_t c_ice = to_be565(0xBDF7);
            uint16_t c_red = to_be565(0xF800);
            for (int x = 0; x < cw; x++) {
                int h = 44 + (int)(sinf((float)x * 0.045f) * 3.0f);
                BOT_RECT(x, h, 1, 60 - h, c_white);
                BOT_RECT(x, h + 6, 1, 60 - (h + 6), c_ice);
            }
            // 可愛いミニ雪だるま (右下寄り x=166)
            BOT_CIRC(166, 40, 10, c_white);
            BOT_CIRC(166, 26, 7, c_white);
            BOT_RECT(159, 32, 15, 3, c_red);     // 赤いマフラー
            BOT_RECT(170, 34, 3, 7, c_red);      // マフラー垂れ
            BOT_RECT(163, 24, 2, 2, 0x0000);     // 左目
            BOT_RECT(168, 24, 2, 2, 0x0000);     // 右目
            BOT_RECT(166, 26, 4, 2, c_orange);   // にんじん鼻
            // 舞い落ちる雪
            for (int i = 0; i < 14; i++) {
                int sway = (int)(sinf((float)(tick + i * 5) * 0.16f) * 5.0f);
                int sx = (i * 16 + sway + 6) % cw;
                if (sx < 2) sx += cw - 4;
                int sy = (tick + i * 9) % 44;
                BOT_CIRC(sx, sy, (i % 3 == 0) ? 2 : 1, (i % 2) ? c_white : c_ice);
            }
        } else if (scene == DISPLAY_SCENE_THUNDER) {
            // 雷雨: 激しい雨粒＋稲妻の閃光が映る水たまりと高速波紋！
            int flash_phase = (int)((now_ms / 85) % 28);
            bool flash = (flash_phase == 2 || flash_phase == 3 || flash_phase == 16 || flash_phase == 17);
            for (int i = 0; i < 14; i++) {
                int rx = (i * 15 + 6) % (cw - 6);
                int ry = (tick * 5 + i * 13) % 46;
                BOT_LINE(rx, ry, rx - 4, ry + 11, 1, flash ? c_white : c_cyan);
            }
            BOT_RECT(0, 49, cw, 11, flash ? to_be565(0x3297) : to_be565(0x012B));
            static const int px[3] = { 38, 104, 170 };
            for (int i = 0; i < 3; i++) {
                int r = ((tick * 2 + i * 6) % 18) + 2;
                BOT_RECT(px[i] - r, 52, r * 2, 2, flash ? c_gold : c_sky);
            }
        } else if (scene == DISPLAY_SCENE_NIGHT || scene == DISPLAY_SCENE_TANABATA) {
            // 顔の下エリア: 深い藍色のゆるやかな夜の丘シルエット＋不規則に散らばる自然な小さな蛍・星あかり
            // (口元のすぐ下はすっきり空けて、等間隔の整列感をゼロに!)
            uint16_t c_hill  = to_be565(0x0827);
            uint16_t c_hill2 = to_be565(0x106B);
            uint16_t c_dim   = to_be565(0x4A8F);
            uint16_t c_warm  = to_be565(0xFD86); // やさしい暖色の蛍・遠景灯り
            for (int x = 0; x < cw; x++) {
                int h1 = 48 - (int)(sinf((float)x * 0.024f + 0.4f) * 6.0f + 4.0f);
                int h2 = 53 - (int)(cosf((float)x * 0.031f + 1.3f) * 4.5f + 2.0f);
                BOT_RECT(x, h1, 1, 60 - h1, c_hill2);
                BOT_RECT(x, h2, 1, 60 - h2, c_hill);
            }
            // 不規則な座標に散らした小さな遠景の星くず (各々違うゆっくり周期で瞬く)
            static const int bg_pts[5][3] = {
                { 18, 22, 2300 }, { 54, 15, 3100 }, { 142, 26, 2700 },
                { 182, 14, 3400 }, { 196, 30, 2500 },
            };
            for (int i = 0; i < 5; i++) {
                float tw = 0.5f + 0.5f * sinf((float)(now_ms % bg_pts[i][2]) / (float)bg_pts[i][2] * 2.0f * (float)M_PI + i * 1.7f);
                if (tw > 0.30f) {
                    BOT_RECT(bg_pts[i][0], bg_pts[i][1], 1, 1, (tw > 0.75f) ? c_white : c_dim);
                }
            }
            // 丘のほとりをふわふわ漂う不規則な3匹の蛍の光 (控えめで自然)
            static const int ff[3][4] = {
                { 28, 37, 3800, 7 }, { 126, 40, 4400, 9 }, { 174, 35, 3500, 6 },
            };
            for (int i = 0; i < 3; i++) {
                float ph = (float)(now_ms % ff[i][2]) / (float)ff[i][2] * 2.0f * (float)M_PI + i * 2.3f;
                int fx = ff[i][0] + (int)(sinf(ph) * (float)ff[i][3]);
                int fy = ff[i][1] + (int)(cosf(ph * 1.3f) * 3.0f);
                float glow = 0.5f + 0.5f * sinf(ph * 2.0f);
                if (glow > 0.25f) {
                    BOT_RECT(fx, fy, 2, 2, (glow > 0.70f) ? c_gold : c_warm);
                }
            }
        }

        #undef BOT_RECT
        #undef BOT_CIRC
        #undef BOT_LINE
        spi_blit(spi, 56, 176 + sy, cw, strip_h, s_think_eye_canvas);
    }
}

void display_draw_scene(spi_device_handle_t spi, display_scene_t scene, int64_t now_ms)
{
    if (scene == DISPLAY_SCENE_NONE) {
        display_clear_scene(spi);
        return;
    }
    if (s_scene_active && s_scene_last == scene && (now_ms - s_scene_last_ms) < 32) {
        return;
    }
    s_scene_last_ms = now_ms;

    // シーンアニメーションは常に吹き出しより上側 (y=0..167) に収め、吹き出しの後ろに隠れないようにする
    const bool draw_bottom = false;

    lcd_lock();
    if (!s_scene_active || s_scene_last != scene) {
        // 前のシーン領域を完全クリア (サーバー/WiFi/バッテリー x>=222,y<=22 及び じゃんけん手カード保護!)
        display_fill_rect_internal(spi, 0, 0, 218, 56, COLOR_BLACK);
        display_fill_rect_internal(spi, 4, 56, 52, 112, COLOR_BLACK);
        if (!s_janken_hand_visible) {
            display_fill_rect_internal(spi, 264, 56, 52, 112, COLOR_BLACK);
        }
        s_scene_active = true;
        s_scene_last = scene;
        s_scene_start_ms = now_ms;
    }

    // 上部スカイ (x=0..217, y=0..55 を高さ14px×4ストリップで一括SPI転送 → ちらつきゼロ)
    for (int sy = 0; sy < 56; sy += 14) {
        render_sky_strip(scene, sy, 14, now_ms);
        spi_blit(spi, 0, sy, 218, 14, s_think_eye_canvas);
    }
    if (s_cam_icon_status > 0) {
        display_draw_camera_icon_internal(spi, s_cam_icon_status);
    }

    // 左右マージン (常に吹き出しの上 y=56..167 のみ、ミーボの手アイコン表示中は右マージン保護!)
    render_side_margin(spi, scene, true, now_ms, draw_bottom);
    if (!s_janken_hand_visible) {
        render_side_margin(spi, scene, false, now_ms, draw_bottom);
    }
    (void)render_bottom_strip;

    // 台風シーン: ビュービュー風に吹かれて目がぐるぐる回る！
    if (scene == DISPLAY_SCENE_TYPHOON) {
        float ang = (float)(now_ms % 900) / 900.0f * 2.0f * (float)M_PI;
        draw_typhoon_dizzy_eye(spi, EYE_L_X, EYE_Y, ang);
        draw_typhoon_dizzy_eye(spi, EYE_R_X, EYE_Y, -ang);
    }

    lcd_unlock();
}

void display_draw_eating_mouth(spi_device_handle_t spi, int64_t now_ms)
{
    // 食事シーン専用「あーん→ぱくっ→もぐもぐ」アニメーション (x=104..215, y=140..169, 112x30)
    // 話題の食べ物1種類 (s_eating_food_id) だけを2口食べて満足スマイルへ収束 (無限ループなし!)
    static int64_t s_eat_mouth_last_ms = 0;
    if (s_eating_mouth_active && (now_ms - s_eat_mouth_last_ms) < 32) return;
    s_eat_mouth_last_ms = now_ms;

    if (!s_eating_mouth_active) {
        s_eating_mouth_active = true;
        s_eating_mouth_start_ms = now_ms;
    }

    const int cw = 112, ch = 30;
    const int cx = cw / 2;   // 画面中央 x=160
    const int cy = ch / 2;   // MOUTH_Y=155
    uint16_t fg_be   = to_be565(COLOR_WHITE);
    uint16_t c_pink  = to_be565(0xFB56);
    uint16_t c_gold  = to_be565(0xFFE0);
    uint16_t c_cyan  = to_be565(0x07FF);

    int food_id = s_eating_food_id;
    float el_s = (float)(now_ms - s_eating_mouth_start_ms) * 0.001f;
    if (el_s < 0.0f) el_s = 0.0f;

    // 2口分 (0..2.2s, 2.2..4.4s) 食べたら、あとは満足スマイルで静止!
    bool done_eating = (el_s >= 4.4f);
    float phase = done_eating ? 2.2f : fmodf(el_s, 2.2f);

    lcd_lock();
    memset(s_think_eye_canvas, 0, (size_t)(cw * ch) * 2);

    if (!done_eating && phase < 0.68f) {
        // Phase 1 (0.00..0.68s): 食べる1品だけが右から口へ運ばれ、口が「あーん！」と開く
        float u = phase / 0.68f;
        float e = 1.0f - (1.0f - u) * (1.0f - u);
        int open_rx = 7 + (int)roundf(e * 6.0f);
        int open_ry = 4 + (int)roundf(e * 6.0f);
        for (int dy = -open_ry; dy <= open_ry; dy++) {
            float fy = (float)dy / (float)open_ry;
            float s = 1.0f - fy * fy;
            if (s < 0.0f) continue;
            int half = (int)roundf((float)open_rx * sqrtf(s));
            canvas_rect(s_think_eye_canvas, cw, ch, cx - half, cy + dy, half * 2 + 1, 1, fg_be);
        }
        if (open_rx > 3 && open_ry > 3) {
            int irx = open_rx - 2, iry = open_ry - 2;
            for (int dy = -iry; dy <= iry; dy++) {
                float fy = (float)dy / (float)iry;
                float s = 1.0f - fy * fy;
                if (s < 0.0f) continue;
                int half = (int)roundf((float)irx * sqrtf(s));
                canvas_rect(s_think_eye_canvas, cw, ch, cx - half, cy + dy, half * 2 + 1, 1, c_pink);
            }
        }
        int fx = cx + 44 - (int)roundf(e * 38.0f);
        int fy = cy - (int)roundf(sinf(u * (float)M_PI) * 5.0f);
        draw_food_icon_canvas(s_think_eye_canvas, cw, ch, fx, fy, food_id, el_s);
    } else if (!done_eating && phase < 0.92f) {
        // Phase 2 (0.68..0.92s): 「ぱくっ！」一口食べてキラキラ＆電気スパーク!
        float u = (phase - 0.68f) / 0.24f;
        for (int dx = -14; dx <= 14; dx++) {
            float fx = (float)dx / 14.0f;
            int dy = (int)roundf(3.0f * (1.0f - fx * fx)) - 1;
            canvas_circle(s_think_eye_canvas, cw, ch, cx + dx, cy + dy, 2, fg_be);
        }
        uint16_t sp_col = (food_id == 1) ? c_cyan : c_gold;
        int dist = 10 + (int)roundf(u * 14.0f);
        canvas_circle(s_think_eye_canvas, cw, ch, cx - dist, cy - 5, 2, sp_col);
        canvas_circle(s_think_eye_canvas, cw, ch, cx + dist, cy - 4, 2, sp_col);
        canvas_px(s_think_eye_canvas, cw, ch, cx - dist + 3, cy + 5, fg_be);
        canvas_px(s_think_eye_canvas, cw, ch, cx + dist - 3, cy + 5, fg_be);
    } else if (!done_eating && phase < 1.88f) {
        // Phase 3 (0.92..1.88s): 可愛い「もぐもぐ…」咀嚼アニメーション
        float m = (phase - 0.92f) * 3.8f * 2.0f * (float)M_PI;
        float chew = 0.5f + 0.5f * sinf(m);
        int chew_w = 11 + (int)roundf((1.0f - chew) * 4.0f);
        int chew_h = 2 + (int)roundf(chew * 4.0f);
        for (int dx = -chew_w; dx <= chew_w; dx++) {
            float u = (float)dx / (float)chew_w;
            int dy = (int)roundf((float)chew_h * (1.0f - u * u)) - chew_h / 2;
            canvas_circle(s_think_eye_canvas, cw, ch, cx + dx, cy + dy, 2, fg_be);
        }
        if (chew > 0.55f) {
            canvas_circle(s_think_eye_canvas, cw, ch, cx, cy + 2, 3, c_pink);
        }
        int sp_y = cy - 4 - (int)roundf(chew * 3.0f);
        uint16_t sc = (food_id == 1) ? c_cyan : c_gold;
        canvas_px(s_think_eye_canvas, cw, ch, cx - 24, sp_y, sc);
        canvas_px(s_think_eye_canvas, cw, ch, cx + 24, sp_y + 1, sc);
    } else {
        // 食べ終わったあとの「ごちそうさま♪」満足スマイル口
        for (int dx = -18; dx <= 18; dx++) {
            float u = (float)dx / 18.0f;
            int dy = (int)roundf(7.0f * (1.0f - u * u)) - 3;
            canvas_circle(s_think_eye_canvas, cw, ch, cx + dx, cy + dy, 2, fg_be);
        }
        uint16_t sc = (food_id == 1) ? c_cyan : c_gold;
        canvas_line(s_think_eye_canvas, cw, ch, cx + 26, cy - 6, cx + 30, cy - 6, 1, sc);
        canvas_line(s_think_eye_canvas, cw, ch, cx + 28, cy - 8, cx + 28, cy - 4, 1, sc);
    }

    spi_blit(spi, MOUTH_CX - cw / 2, MOUTH_Y - ch / 2, cw, ch, s_think_eye_canvas);
    lcd_unlock();
}

void display_clear_scene(spi_device_handle_t spi)
{
    if (!s_scene_active) return;
    bool was_typhoon = (s_scene_last == DISPLAY_SCENE_TYPHOON);
    bool was_eating  = (s_scene_last == DISPLAY_SCENE_EATING);
    bool clr_bot = s_scene_had_bottom && !g_balloon_active;
    s_scene_active = false;
    s_scene_last = DISPLAY_SCENE_NONE;
    s_scene_had_bottom = false;
    s_eating_mouth_active = false;
    lcd_lock();
    display_fill_rect_internal(spi, 0, 0, 218, 56, COLOR_BLACK);
    display_fill_rect_internal(spi, 4, 56, 52, clr_bot ? 168 : 112, COLOR_BLACK);
    if (!s_janken_hand_visible) {
        display_fill_rect_internal(spi, 264, 56, 52, clr_bot ? 168 : 112, COLOR_BLACK);
    }
    if (clr_bot) {
        display_fill_rect_internal(spi, 56, 176, 208, 60, COLOR_BLACK);
    }
    if (was_typhoon) {
        display_fill_rect_internal(spi, 58, 56, 200, 54, COLOR_BLACK);
        draw_cheeks(spi);
        display_draw_eyes(spi, 100);
    }
    if (was_eating) {
        display_fill_rect_internal(spi, MOUTH_CX - 56, MOUTH_Y - 15, 112, 30, COLOR_BLACK);
        display_draw_mouth(spi, false);
    }
    display_draw_clock_internal(spi);
    if (s_cam_icon_status > 0) {
        display_draw_camera_icon_internal(spi, s_cam_icon_status);
    }
    lcd_unlock();
}

// ══════════════════════════════════════════════════════════════
//  聞き取り中アニメーション:
//  声に反応して「うんうん」と頷くパッチリ目 + やさしい微笑み口 (ちらつき 0%)
// ══════════════════════════════════════════════════════════════

static bool    s_listening_active = false;
static int64_t s_listening_last_ms = 0;
static float   s_listen_voice_ema = 0.0f;

static void draw_listen_eye_box(spi_device_handle_t spi, int box_cx, int box_cy,
                                int gx, int gy, int rx, int ry)
{
    int x0 = box_cx - THINK_EYE_W / 2;
    int y0 = box_cy - THINK_EYE_H / 2;
    int cx = THINK_EYE_W / 2 + gx;
    int cy = THINK_EYE_H / 2 + gy;

    uint16_t fg_be = (uint16_t)((COLOR_WHITE >> 8) | (COLOR_WHITE << 8));
    uint16_t bg_be = 0x0000;

    for (int row = 0; row < THINK_EYE_H; row++) {
        int dy = row - cy;
        int half_w = -1;
        if (ry > 0) {
            float t = 1.0f - (float)(dy * dy) / (float)(ry * ry);
            if (t > 0.0f) half_w = (int)(rx * sqrtf(t));
        }
        int xl = cx - half_w;
        int xr = cx + half_w;
        for (int col = 0; col < THINK_EYE_W; col++) {
            bool in = (half_w >= 0 && col >= xl && col <= xr);
            s_think_eye_canvas[row * THINK_EYE_W + col] = in ? fg_be : bg_be;
        }
    }

    lcd_set_window(spi, x0, y0, x0 + THINK_EYE_W - 1, y0 + THINK_EYE_H - 1);
    gpio_set_level(LCD_DC_PIN, 1);
    spi_transaction_t t = {
        .length = (size_t)(THINK_EYE_W * THINK_EYE_H) * 2 * 8,
        .tx_buffer = s_think_eye_canvas
    };
    spi_device_polling_transmit(spi, &t);
}

static void draw_listen_mouth_box(spi_device_handle_t spi, int sway_x, int nod_y, float voice_ema)
{
    int x0 = MOUTH_CX - THINK_MOUTH_W / 2;
    int y0 = MOUTH_Y - THINK_MOUTH_H / 2;
    int cx = THINK_MOUTH_W / 2 + (sway_x / 2);
    int cy = THINK_MOUTH_H / 2 + (nod_y / 2);

    uint16_t fg_be = (uint16_t)((COLOR_WHITE >> 8) | (COLOR_WHITE << 8));
    memset(s_think_mouth_canvas, 0, sizeof(s_think_mouth_canvas));

    // 笑顔ではなく「ふむふむ・なになに？」と真剣に聞いている口元:
    // ・静かな間: すっきり引き締まった短い一文字〜小さな楕円口 (幅 ~20px)
    // ・声に反応中: 「ほぉ〜！」と小さく丸く開いた傾聴口（声の大きさになめらか連動）
    if (voice_ema < 0.22f) {
        const int half_len = 10;
        for (int dx = -half_len; dx <= half_len; dx++) {
            canvas_circle(s_think_mouth_canvas, THINK_MOUTH_W, THINK_MOUTH_H, cx + dx, cy, 2, fg_be);
        }
    } else {
        float t = (voice_ema - 0.22f) / 0.78f;
        if (t > 1.0f) t = 1.0f;
        int rx = 7 + (int)roundf(t * 2.5f);  // 7 .. 10px
        int ry = 3 + (int)roundf(t * 3.5f);  // 3 .. 7px
        for (int row = 0; row < THINK_MOUTH_H; row++) {
            int dy = row - cy;
            float v = 1.0f - (float)(dy * dy) / (float)(ry * ry);
            if (v > 0.0f) {
                int hw = (int)(rx * sqrtf(v));
                int xl = cx - hw;
                int xr = cx + hw;
                if (xl < 0) xl = 0;
                if (xr >= THINK_MOUTH_W) xr = THINK_MOUTH_W - 1;
                for (int col = xl; col <= xr; col++) {
                    s_think_mouth_canvas[row * THINK_MOUTH_W + col] = fg_be;
                }
            }
        }
        // しっかり開いたときは内側を少し抜いて「おっ / ふむふむ」の傾聴感を引き立てる
        if (ry >= 5) {
            int irx = rx - 3;
            int iry = ry - 3;
            if (irx >= 2 && iry >= 2) {
                for (int row = 0; row < THINK_MOUTH_H; row++) {
                    int dy = row - cy;
                    float v = 1.0f - (float)(dy * dy) / (float)(iry * iry);
                    if (v > 0.0f) {
                        int hw = (int)(irx * sqrtf(v));
                        int xl = cx - hw;
                        int xr = cx + hw;
                        if (xl < 0) xl = 0;
                        if (xr >= THINK_MOUTH_W) xr = THINK_MOUTH_W - 1;
                        for (int col = xl; col <= xr; col++) {
                            s_think_mouth_canvas[row * THINK_MOUTH_W + col] = 0x0000;
                        }
                    }
                }
            }
        }
    }

    lcd_set_window(spi, x0, y0, x0 + THINK_MOUTH_W - 1, y0 + THINK_MOUTH_H - 1);
    gpio_set_level(LCD_DC_PIN, 1);
    spi_transaction_t t = {
        .length = (size_t)(THINK_MOUTH_W * THINK_MOUTH_H) * 2 * 8,
        .tx_buffer = s_think_mouth_canvas
    };
    spi_device_polling_transmit(spi, &t);
}

void display_draw_listening(spi_device_handle_t spi, int64_t now_ms, int mic_level)
{
    if (s_listening_active && (now_ms - s_listening_last_ms) < 33) {
        return;
    }
    s_listening_last_ms = now_ms;

    lcd_lock();

    if (!s_listening_active) {
        s_listening_active = true;
        s_mood_active = false;
        s_listen_voice_ema = 0.0f;
        display_fill_rect_internal(spi, 58, 56, 200, 54, COLOR_BLACK);
        display_fill_rect_internal(spi, CHEEK_L_X - ANIM_CHEEK_W / 2, ANIM_CHEEK_Y0, ANIM_CHEEK_W, ANIM_CHEEK_H, COLOR_BLACK);
        display_fill_rect_internal(spi, CHEEK_R_X - ANIM_CHEEK_W / 2, ANIM_CHEEK_Y0, ANIM_CHEEK_W, ANIM_CHEEK_H, COLOR_BLACK);
        display_fill_rect_internal(spi, MOUTH_CX - 38, MOUTH_Y - 12, 76, 24, COLOR_BLACK);
        g_tilt_f = 0.0f;
        g_prev_tilt_f = 0.0f;
    }

    // 1. 「うん、うん」とやさしく頷く上下モーション (850ms周期) + さりげない左右の傾き (1700ms周期)
    float nod_phase  = (float)(now_ms % 850) / 850.0f * 2.0f * (float)M_PI;
    float sway_phase = (float)(now_ms % 1700) / 1700.0f * 2.0f * (float)M_PI;
    float sway = sinf(sway_phase);                      // -1.0 .. +1.0
    int nod_y  = (int)roundf(sinf(nod_phase) * 3.0f);   // -3 .. +3px
    int sway_x = (int)roundf(sway * 2.5f);              // -3 .. +3px

    // 2. 声の大きさになめらか追従 (目・ほっぺ・傾聴口すべてに自然な躍動感!)
    float raw_voice = (mic_level > 12) ? ((float)(mic_level - 12) / 36.0f) : 0.0f;
    if (raw_voice > 1.0f) raw_voice = 1.0f;
    s_listen_voice_ema = s_listen_voice_ema * 0.65f + raw_voice * 0.35f;

    int boost = (int)roundf(s_listen_voice_ema * 3.0f);
    if (boost > 3) boost = 3;
    int rx = 21 + (boost > 1 ? 1 : 0);
    int ry = 20 + boost; // 最大 23 (枠 50px 内にぴったり収まる)

    // 3. 左右の目・連動ほっぺた・傾聴口をちらつきゼロの一括SPI転送で描画
    draw_listen_eye_box(spi, EYE_L_X, EYE_Y, sway_x, nod_y, rx, ry);
    draw_listen_eye_box(spi, EYE_R_X, EYE_Y, sway_x, nod_y, rx, ry);

    // ほっぺたも頷き・左右の傾き・声の反応に付随して自然に動く!
    int l_cheek_dy = 3 + nod_y + (int)roundf(-sway * 1.5f);
    int r_cheek_dy = 3 + nod_y + (int)roundf(+sway * 1.5f);
    int cheek_rx = CHEEK_R + (s_listen_voice_ema > 0.55f ? 1 : 0);
    draw_anim_cheek_box(spi, CHEEK_L_X, sway_x, l_cheek_dy, cheek_rx, CHEEK_R);
    draw_anim_cheek_box(spi, CHEEK_R_X, sway_x, r_cheek_dy, cheek_rx, CHEEK_R);

    draw_listen_mouth_box(spi, sway_x, nod_y, s_listen_voice_ema);

    lcd_unlock();
}

void display_clear_listening_ex(spi_device_handle_t spi, bool restore_face)
{
    if (!s_listening_active) return;
    s_listening_active = false;
    s_listen_voice_ema = 0.0f;
    lcd_lock();
    g_tilt_f = 0.0f;
    g_prev_tilt_f = 0.0f;
    g_prev_tilt_f_mouth = 0.0f;
    g_prev_eye_h = EYE_H;
    g_tilt_changed = false;
    // 聞き取り中アニメでズレたほっぺた残像を左右とも完全消去!
    display_fill_rect_internal(spi, CHEEK_L_X - ANIM_CHEEK_W / 2, ANIM_CHEEK_Y0, ANIM_CHEEK_W, ANIM_CHEEK_H, COLOR_BLACK);
    display_fill_rect_internal(spi, CHEEK_R_X - ANIM_CHEEK_W / 2, ANIM_CHEEK_Y0, ANIM_CHEEK_W, ANIM_CHEEK_H, COLOR_BLACK);
    draw_cheeks(spi);
    if (restore_face) {
        display_fill_rect_internal(spi, 58, 56, 200, 54, COLOR_BLACK);
        display_fill_rect_internal(spi, MOUTH_CX - 38, MOUTH_Y - 12, 76, 24, COLOR_BLACK);
        display_draw_eyes(spi, 100);
        display_draw_mouth(spi, false);
    }
    lcd_unlock();
}

void display_clear_listening(spi_device_handle_t spi)
{
    display_clear_listening_ex(spi, true);
}

// ══════════════════════════════════════════════════════════════
//  おやすみモードアニメーション (すやすや閉じた目 + 呼吸口 + 浮かぶ Zzz)
// ══════════════════════════════════════════════════════════════

static bool    s_sleep_active  = false;
static int64_t s_sleep_last_ms = 0;

static void draw_sleep_eye(spi_device_handle_t spi, int box_cx, int box_cy, int breath_y)
{
    // プレビュー採用デザイン Z2: 笑顔 C と対になる綺麗な真円弧のすやすや目 (◡ ◡)
    uint16_t fg_be = to_be565(0xDF1D); // やさしい眠りのオフホワイト
    memset(s_think_eye_canvas, 0, sizeof(s_think_eye_canvas));
    int cx = THINK_EYE_W / 2;
    int cy = THINK_EYE_H / 2 + breath_y;

    for (int dx = -18; dx <= 18; dx++) {
        float u = (float)dx / 18.0f;
        float s = 1.0f - u * u;
        int dy = (int)roundf(10.0f * sqrtf(s > 0.0f ? s : 0.0f)) - 4;
        canvas_circle(s_think_eye_canvas, THINK_EYE_W, THINK_EYE_H, cx + dx, cy + dy, 3, fg_be);
    }
    spi_blit(spi, box_cx - THINK_EYE_W / 2, box_cy - THINK_EYE_H / 2,
             THINK_EYE_W, THINK_EYE_H, s_think_eye_canvas);
}

static void draw_canvas_z(uint16_t *buf, int cw, int ch, int x, int y, int sz, uint16_t col_be)
{
    canvas_line(buf, cw, ch, x, y, x + sz, y, 2, col_be);
    canvas_line(buf, cw, ch, x + sz, y, x, y + sz, 2, col_be);
    canvas_line(buf, cw, ch, x, y + sz, x + sz, y + sz, 2, col_be);
}

void display_draw_sleeping(spi_device_handle_t spi, int64_t now_ms)
{
    if (s_sleep_active && (now_ms - s_sleep_last_ms) < 32) return;
    s_sleep_last_ms = now_ms;

    lcd_lock();
    if (!s_sleep_active) {
        s_sleep_active = true;
        // サーバーアイコン (x>=222) を守るため上部クリアは x=0..217 に制限し、時計を即時再描画
        display_fill_rect_internal(spi, 0, 0, 218, 56, COLOR_BLACK);
        display_draw_clock_internal(spi);
        display_fill_rect_internal(spi, 58, 56, 200, 54, COLOR_BLACK);
        display_fill_rect_internal(spi, 162, 110, 36, 34, COLOR_BLACK);
        display_fill_rect_internal(spi, MOUTH_CX - 38, MOUTH_Y - 12, 76, 24, COLOR_BLACK);
        draw_cheeks(spi);
    }

    // ゆったり 3.2 秒周期の寝息
    float ph = (float)(now_ms % 3200) / 3200.0f * 2.0f * (float)M_PI;
    float breathe = 0.5f + 0.5f * sinf(ph); // 0.0 .. 1.0
    int breath_y = (int)roundf(sinf(ph) * 2.0f);

    draw_sleep_eye(spi, EYE_L_X, EYE_Y, breath_y);
    draw_sleep_eye(spi, EYE_R_X, EYE_Y, breath_y);

    // 安らかな小さな山型すやすや口 (⌒)
    uint16_t fg_be = to_be565(0xDF1D);
    memset(s_think_mouth_canvas, 0, sizeof(s_think_mouth_canvas));
    int mcx = THINK_MOUTH_W / 2;
    int mcy = THINK_MOUTH_H / 2 + breath_y / 2;
    for (int dx = -13; dx <= 13; dx++) {
        float u = (float)dx / 13.0f;
        int dy = -(int)roundf(4.5f * (1.0f - u * u)) + 2;
        canvas_circle(s_think_mouth_canvas, THINK_MOUTH_W, THINK_MOUTH_H, mcx + dx, mcy + dy, 2, fg_be);
    }
    spi_blit(spi, MOUTH_CX - THINK_MOUTH_W / 2, MOUTH_Y - THINK_MOUTH_H / 2,
             THINK_MOUTH_W, THINK_MOUTH_H, s_think_mouth_canvas);

    // 寝息に合わせてぷくーっと膨らむ可愛い鼻ちょうちん 🫧 (x=162..197, y=110..143 — 目・口・頬に完全非干渉!)
    const int bw = 36, bh = 34;
    memset(s_think_eye_canvas, 0, (size_t)(bw * bh) * 2);
    int br = 6 + (int)roundf(breathe * 6.5f); // 半径 6..13px
    int bcx = 8 + br;                         // 左下から右上へぷくっと膨らむ
    int bcy = bh - 4 - br;
    uint16_t c_rim  = to_be565(0x9F7F); // きらめく水色フチ
    uint16_t c_in   = to_be565(0x1A2D); // 半透明風の深い水色
    uint16_t c_spec = to_be565(COLOR_WHITE);
    canvas_circle(s_think_eye_canvas, bw, bh, bcx, bcy, br, c_rim);
    if (br > 2) {
        canvas_circle(s_think_eye_canvas, bw, bh, bcx, bcy, br - 2, c_in);
    }
    // 左上にツヤッと光る白いハイライト
    canvas_circle(s_think_eye_canvas, bw, bh, bcx - br / 3, bcy - br / 3, (br >= 10) ? 2 : 1, c_spec);
    spi_blit(spi, 162, 110, bw, bh, s_think_eye_canvas);

    // 浮かび上がる「Z z z」(30FPS 連続浮遊で下端外〜上端外へ滑らかに抜ける!)
    const int cw = 68, ch = 50;
    memset(s_think_eye_canvas, 0, (size_t)(cw * ch) * 2);
    float t_sec = (float)(now_ms % 3600000LL) * 0.001f;
    float r1 = fmodf(t_sec * 13.5f, 58.0f);
    float r2 = fmodf(t_sec * 13.5f + 19.3f, 58.0f);
    float r3 = fmodf(t_sec * 13.5f + 38.6f, 58.0f);
    draw_canvas_z(s_think_eye_canvas, cw, ch, 6  + (int)roundf(r1 * 0.28f + sinf(r1 * 0.16f) * 2.0f), 48 - (int)roundf(r1), 6,  to_be565(0x5E7F));
    draw_canvas_z(s_think_eye_canvas, cw, ch, 24 + (int)roundf(r2 * 0.28f + sinf(r2 * 0.15f) * 2.0f), 48 - (int)roundf(r2), 8,  to_be565(0x07FF));
    draw_canvas_z(s_think_eye_canvas, cw, ch, 40 + (int)roundf(r3 * 0.22f + sinf(r3 * 0.14f) * 2.0f), 48 - (int)roundf(r3), 10, to_be565(0xFFE0));
    spi_blit(spi, 148, 6, cw, ch, s_think_eye_canvas);

    lcd_unlock();
}

void display_clear_sleeping(spi_device_handle_t spi)
{
    if (!s_sleep_active) return;
    s_sleep_active = false;
    lcd_lock();
    display_fill_rect_internal(spi, 148, 6, 68, 50, COLOR_BLACK);
    display_fill_rect_internal(spi, 58, 56, 200, 54, COLOR_BLACK);
    display_fill_rect_internal(spi, 162, 110, 36, 34, COLOR_BLACK);
    display_fill_rect_internal(spi, MOUTH_CX - 38, MOUTH_Y - 12, 76, 24, COLOR_BLACK);
    draw_cheeks(spi);
    display_draw_eyes(spi, 100);
    display_draw_mouth(spi, false);
    lcd_unlock();
}

// ══════════════════════════════════════════════════════════════
//  なでなで演出 (タッチ位置に可愛い手のアイコン + 照れ笑顔 + ハート ♥)
// ══════════════════════════════════════════════════════════════

static bool    s_pet_active   = false;
static int     s_pet_prev_hx  = -1;
static int     s_pet_prev_hy  = -1;
static int64_t s_pet_last_ms  = 0;

#define HAND_W 28
#define HAND_H 30

static void draw_heart_canvas(uint16_t *buf, int cw, int ch, int cx, int cy, int r, uint16_t col_be)
{
    canvas_circle(buf, cw, ch, cx - r / 2, cy - r / 3, r / 2 + 1, col_be);
    canvas_circle(buf, cw, ch, cx + r / 2, cy - r / 3, r / 2 + 1, col_be);
    for (int dy = 0; dy <= r; dy++) {
        int half = r - dy;
        canvas_rect(buf, cw, ch, cx - half, cy + dy, half * 2 + 1, 1, col_be);
    }
}

static void draw_hand_at(spi_device_handle_t spi, int hx, int hy)
{
    // 画面内に収めつつ、上部バー (時計 + サーバー/WiFi/電池 y<24) は避ける
    if (hx < 0) hx = 0;
    if (hx > LCD_WIDTH - HAND_W) hx = LCD_WIDTH - HAND_W;
    if (hy < 24) hy = 24;
    if (hy > LCD_HEIGHT - HAND_H) hy = LCD_HEIGHT - HAND_H;

    uint16_t c_skin = to_be565(0xFDB5); // あたたかい肌色/ピーチ
    uint16_t c_edge = to_be565(COLOR_WHITE);
    uint16_t c_blush = to_be565(0xFB56);
    memset(s_think_eye_canvas, 0, (size_t)(HAND_W * HAND_H) * 2);

    // 4本の可愛い指 (丸み付き)
    static const int fx[4] = { 7, 12, 17, 22 };
    static const int fy[4] = { 5, 3, 4, 7 };
    static const int fh[4] = { 10, 12, 11, 9 };
    for (int i = 0; i < 4; i++) {
        canvas_rect(s_think_eye_canvas, HAND_W, HAND_H, fx[i] - 2, fy[i], 5, fh[i], c_edge);
        canvas_rect(s_think_eye_canvas, HAND_W, HAND_H, fx[i] - 1, fy[i] + 1, 3, fh[i] - 1, c_skin);
    }
    // 親指 (左側)
    canvas_line(s_think_eye_canvas, HAND_W, HAND_H, 2, 15, 7, 19, 4, c_edge);
    canvas_line(s_think_eye_canvas, HAND_W, HAND_H, 3, 16, 7, 19, 2, c_skin);
    // 手のひら (ふっくら丸い)
    canvas_circle(s_think_eye_canvas, HAND_W, HAND_H, 14, 19, 9, c_edge);
    canvas_circle(s_think_eye_canvas, HAND_W, HAND_H, 14, 19, 7, c_skin);
    // 手のひら中央に小さなピンクハート
    canvas_circle(s_think_eye_canvas, HAND_W, HAND_H, 14, 20, 2, c_blush);

    spi_blit(spi, hx, hy, HAND_W, HAND_H, s_think_eye_canvas);
    s_pet_prev_hx = hx;
    s_pet_prev_hy = hy;
}

void display_draw_petting(spi_device_handle_t spi, int tx, int ty, int64_t now_ms)
{
    int hx = tx - HAND_W / 2;
    int hy = ty - HAND_H / 2;
    if (s_pet_active && abs(hx - s_pet_prev_hx) < 3 && abs(hy - s_pet_prev_hy) < 3 &&
        (now_ms - s_pet_last_ms) < 32) {
        return;
    }
    s_pet_last_ms = now_ms;

    lcd_lock();

    // 前の手アイコン位置を綺麗に消去
    if (s_pet_active && s_pet_prev_hx >= 0) {
        display_fill_rect_internal(spi, s_pet_prev_hx, s_pet_prev_hy, HAND_W, HAND_H, COLOR_BLACK);
    }
    s_pet_active = true;

    // 照れて喜ぶ可愛い笑顔 (頬 + 笑顔目 + 小さめニコ口) を描画
    draw_cheeks(spi);
    int bounce = (int)(sinf((float)(now_ms % 600) / 600.0f * 2.0f * (float)M_PI) * 2.0f);
    draw_mood_eyes_happy(spi, EYE_L_X, EYE_Y, bounce);
    draw_mood_eyes_happy(spi, EYE_R_X, EYE_Y, bounce);
    draw_mood_mouth(spi, DISPLAY_MOOD_HAPPY, now_ms);

    // 左右マージンに下端外から上端外へふわっと浮かび上がるピンクのハート ♥ (30FPS連続浮遊)
    const int cw = 42, ch = 64;
    float t_sec = (float)(now_ms % 3600000LL) * 0.001f;
    float r1 = fmodf(t_sec * 34.0f, 76.0f);
    float r2 = fmodf(t_sec * 34.0f + 38.0f, 76.0f);
    uint16_t c_heart = to_be565(0xFB56);
    uint16_t c_heart2 = to_be565(0xF81F);
    memset(s_think_eye_canvas, 0, (size_t)(cw * ch) * 2);
    draw_heart_canvas(s_think_eye_canvas, cw, ch, 18 + (int)roundf(sinf(r1 * 0.14f) * 4.0f), 68 - (int)roundf(r1), 6, c_heart);
    draw_heart_canvas(s_think_eye_canvas, cw, ch, 28 + (int)roundf(cosf(r2 * 0.14f) * 3.5f), 68 - (int)roundf(r2), 4, c_heart2);
    spi_blit(spi, 8, 62, cw, ch, s_think_eye_canvas);
    if (!s_janken_hand_visible) {
        spi_blit(spi, 270, 62, cw, ch, s_think_eye_canvas);
    }

    // タッチ位置に可愛い手のアイコンを重ね描画
    draw_hand_at(spi, hx, hy);

    lcd_unlock();
}

void display_clear_petting(spi_device_handle_t spi)
{
    if (!s_pet_active) return;
    s_pet_active = false;
    lcd_lock();
    if (s_pet_prev_hx >= 0) {
        display_fill_rect_internal(spi, s_pet_prev_hx, s_pet_prev_hy, HAND_W, HAND_H, COLOR_BLACK);
    }
    s_pet_prev_hx = -1;
    s_pet_prev_hy = -1;
    display_fill_rect_internal(spi, 8, 62, 42, 64, COLOR_BLACK);
    if (!s_janken_hand_visible) {
        display_fill_rect_internal(spi, 270, 62, 42, 64, COLOR_BLACK);
    }
    draw_cheeks(spi);
    lcd_unlock();
}

// ══════════════════════════════════════════════════════════════
//  じゃんけん / あっち向いてホイ タッチUI & 顔向きアニメーション
//  (顔の下エリア y=176..234, DRAM増加 0B — s_think_eye_canvas 再利用)
// ══════════════════════════════════════════════════════════════

typedef struct {
    int x;
    int y;
    int w;
    int h;
    const char *label;
    uint16_t bg;
    uint16_t border;
} janken_btn_t;

static const janken_btn_t s_janken_btns[4] = {
    {   6, 176, 76, 58, "グー",   0x3882, 0xFB56 }, // コーラルピンク
    {  86, 176, 76, 58, "チョキ", 0x39A0, 0xFFE0 }, // サニーゴールド
    { 166, 176, 76, 58, "パー",   0x01EE, 0x07FF }, // スカイシアン
    { 246, 176, 68, 58, "やめる", 0x2945, 0xAD55 }, // 落ち着いたグレー
};

static const janken_btn_t s_acchi_btns[5] = {
    {   4, 176, 60, 58, "上",     0x01EE, 0x07FF }, // スカイシアン ↑
    {  68, 176, 60, 58, "下",     0x39A0, 0xFFE0 }, // サニーゴールド ↓
    { 132, 176, 60, 58, "左",     0x3882, 0xFB56 }, // コーラルピンク ←
    { 196, 176, 60, 58, "右",     0x28D4, 0xC4DF }, // ラベンダー →
    { 260, 176, 56, 58, "やめる", 0x2945, 0xAD55 }, // グレー ✕
};

void display_set_game_ui_mode(int mode)
{
    s_game_ui_mode = (mode >= 0 && mode <= 4) ? mode : 0;
}

int display_get_game_ui_mode(void)
{
    return s_game_ui_mode;
}

static void draw_cam_badge_icon_in_canvas(uint16_t bg_rgb565, uint16_t accent_rgb565)
{
    // 32x28 可愛いカメラレンズアイコン (s_think_eye_canvas 再利用・追加DRAM 0B)
    const int cw = 32, ch = 28;
    uint16_t bg_be  = to_be565(bg_rgb565);
    uint16_t acc_be = to_be565(accent_rgb565);
    uint16_t wht_be = to_be565(COLOR_WHITE);
    uint16_t red_be = to_be565(0xF800);
    for (int i = 0; i < cw * ch; i++) s_think_eye_canvas[i] = bg_be;

    // カメラ上部のファインダー突起 + 本体
    canvas_rect(s_think_eye_canvas, cw, ch, 10, 3, 12, 4, wht_be);
    canvas_rect(s_think_eye_canvas, cw, ch, 3, 7, 26, 18, wht_be);
    canvas_rect(s_think_eye_canvas, cw, ch, 5, 9, 22, 14, bg_be);
    // レンズリング + 中央ハイライト
    canvas_circle(s_think_eye_canvas, cw, ch, 16, 16, 6, acc_be);
    canvas_circle(s_think_eye_canvas, cw, ch, 16, 16, 3, bg_be);
    canvas_circle(s_think_eye_canvas, cw, ch, 14, 14, 1, wht_be);
    // ライブ録画中ドット (右上)
    canvas_circle(s_think_eye_canvas, cw, ch, 24, 11, 2, red_be);
}

static void draw_acchi_arrow_in_canvas(int dir_idx, uint16_t bg_rgb565, uint16_t arrow_rgb565)
{
    // 32x30 矢印アイコンキャンバス (s_think_eye_canvas 再利用)
    // dir_idx: 0=上(↑), 1=下(↓), 2=左(←), 3=右(→), 4=やめる(✕)
    const int cw = 32, ch = 30;
    uint16_t bg_be  = to_be565(bg_rgb565);
    uint16_t col_be = to_be565(arrow_rgb565);
    uint16_t red_be = to_be565(0xFB56);

    for (int i = 0; i < cw * ch; i++) s_think_eye_canvas[i] = bg_be;

    if (dir_idx == 0) {
        // 上向き太矢印 ↑
        canvas_line(s_think_eye_canvas, cw, ch, 16, 25, 16, 6, 5, col_be);
        canvas_line(s_think_eye_canvas, cw, ch, 16, 5, 7, 14, 4, col_be);
        canvas_line(s_think_eye_canvas, cw, ch, 16, 5, 25, 14, 4, col_be);
    } else if (dir_idx == 1) {
        // 下向き太矢印 ↓
        canvas_line(s_think_eye_canvas, cw, ch, 16, 5, 16, 24, 5, col_be);
        canvas_line(s_think_eye_canvas, cw, ch, 16, 25, 7, 16, 4, col_be);
        canvas_line(s_think_eye_canvas, cw, ch, 16, 25, 25, 16, 4, col_be);
    } else if (dir_idx == 2) {
        // 左向き太矢印 ←
        canvas_line(s_think_eye_canvas, cw, ch, 26, 15, 7, 15, 5, col_be);
        canvas_line(s_think_eye_canvas, cw, ch, 6, 15, 15, 6, 4, col_be);
        canvas_line(s_think_eye_canvas, cw, ch, 6, 15, 15, 24, 4, col_be);
    } else if (dir_idx == 3) {
        // 右向き太矢印 →
        canvas_line(s_think_eye_canvas, cw, ch, 6, 15, 25, 15, 5, col_be);
        canvas_line(s_think_eye_canvas, cw, ch, 26, 15, 17, 6, 4, col_be);
        canvas_line(s_think_eye_canvas, cw, ch, 26, 15, 17, 24, 4, col_be);
    } else {
        // やめる (赤い ✕)
        canvas_line(s_think_eye_canvas, cw, ch, 8, 7, 23, 22, 3, red_be);
        canvas_line(s_think_eye_canvas, cw, ch, 23, 7, 8, 22, 3, red_be);
    }
}

static void draw_janken_icon_in_canvas(int idx, uint16_t bg_rgb565)
{
    // 32x30 アイコンキャンバス (s_think_eye_canvas 再利用)
    const int cw = 32, ch = 30;
    uint16_t bg_be   = to_be565(bg_rgb565);
    uint16_t skin_be = to_be565(0xFDB5);
    uint16_t edge_be = to_be565(COLOR_WHITE);
    uint16_t red_be  = to_be565(0xFB56);

    for (int i = 0; i < cw * ch; i++) s_think_eye_canvas[i] = bg_be;

    if (idx == 0) {
        // グー (丸く握った可愛いこぶし ✊)
        canvas_circle(s_think_eye_canvas, cw, ch, 16, 16, 10, edge_be);
        canvas_circle(s_think_eye_canvas, cw, ch, 16, 16, 8, skin_be);
        // 握った指の節ライン
        canvas_rect(s_think_eye_canvas, cw, ch, 11, 10, 2, 6, edge_be);
        canvas_rect(s_think_eye_canvas, cw, ch, 15, 9,  2, 7, edge_be);
        canvas_rect(s_think_eye_canvas, cw, ch, 19, 10, 2, 6, edge_be);
        // 親指の重なり
        canvas_line(s_think_eye_canvas, cw, ch, 10, 17, 19, 17, 3, edge_be);
        canvas_line(s_think_eye_canvas, cw, ch, 11, 17, 18, 17, 1, skin_be);
    } else if (idx == 1) {
        // チョキ (Vサイン ✌️)
        // 人差し指 & 中指 (V字に2本立てる)
        canvas_line(s_think_eye_canvas, cw, ch, 13, 15, 9, 4, 4, edge_be);
        canvas_line(s_think_eye_canvas, cw, ch, 13, 15, 10, 5, 2, skin_be);
        canvas_line(s_think_eye_canvas, cw, ch, 18, 15, 22, 4, 4, edge_be);
        canvas_line(s_think_eye_canvas, cw, ch, 18, 15, 21, 5, 2, skin_be);
        // 握った手のひら
        canvas_circle(s_think_eye_canvas, cw, ch, 16, 20, 8, edge_be);
        canvas_circle(s_think_eye_canvas, cw, ch, 16, 20, 6, skin_be);
    } else if (idx == 2) {
        // パー (5本指を開いた可愛い手 🖐)
        static const int fx[4] = { 9, 14, 19, 24 };
        static const int fy[4] = { 5, 2, 3, 7 };
        static const int fh[4] = { 11, 13, 12, 9 };
        for (int i = 0; i < 4; i++) {
            canvas_rect(s_think_eye_canvas, cw, ch, fx[i] - 2, fy[i], 4, fh[i], edge_be);
            canvas_rect(s_think_eye_canvas, cw, ch, fx[i] - 1, fy[i] + 1, 2, fh[i] - 1, skin_be);
        }
        // 親指
        canvas_line(s_think_eye_canvas, cw, ch, 4, 15, 10, 20, 4, edge_be);
        canvas_line(s_think_eye_canvas, cw, ch, 5, 16, 10, 20, 2, skin_be);
        // 手のひら
        canvas_circle(s_think_eye_canvas, cw, ch, 16, 20, 8, edge_be);
        canvas_circle(s_think_eye_canvas, cw, ch, 16, 20, 6, skin_be);
    } else {
        // やめる (赤い ✕ アイコン)
        canvas_line(s_think_eye_canvas, cw, ch, 8, 7, 23, 22, 3, red_be);
        canvas_line(s_think_eye_canvas, cw, ch, 23, 7, 8, 22, 3, red_be);
    }
}

void display_draw_janken_ui(spi_device_handle_t spi, int pressed_idx)
{
    lcd_lock();
    g_janken_ui_visible = true;
    // 下部エリアをクリアしてゲームモード別のUIを描画
    display_fill_rect_internal(spi, 0, 174, LCD_WIDTH, LCD_HEIGHT - 174, COLOR_BLACK);

    // モード 2/3/4: カメラ実認識プレイ用スマートバー (ライブ64x48プレビュー + ガイド + [やめる])
    if (s_game_ui_mode >= 2) {
        uint16_t bg_c  = (s_game_ui_mode == 2) ? 0x016B : ((s_game_ui_mode == 3) ? 0x3160 : 0x3082);
        uint16_t bd_c  = (s_game_ui_mode == 2) ? 0x07FF : ((s_game_ui_mode == 3) ? 0xFFE0 : 0xFB56);
        const char *msg = (s_game_ui_mode == 2) ? "てをみせてね！" :
                          ((s_game_ui_mode == 3) ? "ゆびでさしてね" : "かおをむけてね");

        // 左側: カメラガイドカード (x=6..237, y=176..233)
        draw_rounded_rect(spi, 6, 176, 232, 58, 12, bg_c, bd_c);
        // ライブカメラプレビュー枠 (x=10..75, y=180..229 → 内部 64x48)
        display_fill_rect_internal(spi, 10, 180, 66, 50, bd_c);
        display_fill_rect_internal(spi, 11, 181, 64, 48, COLOR_BLACK);
        draw_cam_badge_icon_in_canvas(COLOR_BLACK, bd_c);
        spi_blit(spi, 27, 191, 32, 28, s_think_eye_canvas);
        display_draw_string_utf8_scaled_internal(spi, 82, 184, "カメラプレビュー", 1, bd_c, bg_c);
        display_draw_string_utf8_scaled_internal(spi, 82, 200, msg, 2, COLOR_WHITE, bg_c);

        // 右側: 1タップ「やめる」ボタン (x=244..313, y=176..233)
        bool q_pressed = (pressed_idx == 0);
        uint16_t q_fill = q_pressed ? 0xAD55 : 0x2945;
        uint16_t q_bord = q_pressed ? COLOR_WHITE : 0xAD55;
        uint16_t q_txt  = q_pressed ? COLOR_BLACK : COLOR_WHITE;
        draw_rounded_rect(spi, 244, 176, 70, 58, 10, q_fill, q_bord);
        draw_janken_icon_in_canvas(3, q_fill);
        spi_blit(spi, 244 + (70 - 32) / 2, 181, 32, 30, s_think_eye_canvas);
        display_draw_string_utf8_scaled_internal(spi, 244 + (70 - 48) / 2, 214, "やめる", 2, q_txt, q_fill);
        lcd_unlock();
        return;
    }

    const bool is_acchi = (s_game_ui_mode == 1);
    const janken_btn_t *btns = is_acchi ? s_acchi_btns : s_janken_btns;
    const int count = is_acchi ? 5 : 4;

    for (int i = 0; i < count; i++) {
        const janken_btn_t *b = &btns[i];
        bool pressed = (i == pressed_idx);
        uint16_t fill = pressed ? b->border : b->bg;
        uint16_t bord = pressed ? COLOR_WHITE : b->border;
        uint16_t txtc = pressed ? COLOR_BLACK : COLOR_WHITE;

        draw_rounded_rect(spi, b->x, b->y, b->w, b->h, 10, fill, bord);
        if (is_acchi) {
            draw_acchi_arrow_in_canvas(i, fill, pressed ? COLOR_BLACK : b->border);
        } else {
            draw_janken_icon_in_canvas(i, fill);
        }
        spi_blit(spi, b->x + (b->w - 32) / 2, b->y + 5, 32, 30, s_think_eye_canvas);

        // ラベル中央揃え (収まらなければ scale=1 へ自動調整)
        int chars = 0;
        for (int k = 0; b->label[k] != '\0'; ) {
            int rl = 0; uint32_t uc = 0;
            get_utf8_char_bitmap(&b->label[k], &rl, &uc);
            if (rl == 0) break;
            chars++;
            k += rl;
        }
        int scale = 2;
        int tw = chars * 16;
        if (tw > b->w - 6) {
            scale = 1;
            tw = chars * 8;
        }
        int tx = b->x + (b->w - tw) / 2;
        int ty = b->y + 38 + (scale == 1 ? 4 : 0);
        display_draw_string_utf8_scaled_internal(spi, tx, ty, b->label, scale, txtc, fill);
    }
    lcd_unlock();
}

void display_draw_camera_preview(spi_device_handle_t spi, const uint16_t *rgb565_64x48)
{
    if (!g_janken_ui_visible || s_game_ui_mode < 2 || !rgb565_64x48) return;
    lcd_lock();
    // 64x48 RGB565 をそのまま高速 SPI 一括転送 (追加内部DRAM 0B!)
    spi_blit(spi, 11, 181, 64, 48, rgb565_64x48);
    lcd_unlock();
}

// ── 対話型「顔登録モード」UI (プレビューを見ながらワンタップ登録 & 撮り直し対応) ──
void display_draw_face_reg_ui(spi_device_handle_t spi, bool face_ok, const char *hint, bool full_redraw)
{
    lcd_lock();
    if (full_redraw) {
        display_fill_rect_internal(spi, 0, 24, LCD_WIDTH, LCD_HEIGHT - 24, COLOR_BLACK);
        display_fill_rect_internal(spi, 0, 0, 194, 24, COLOR_BLACK);
        display_draw_string_utf8_scaled_internal(spi, 10, 4, "かおとうろく", 2, 0x07FF, COLOR_BLACK);
    }

    // プレビュー枠ボーダー (x=93..226, y=31..132): 顔OK=鮮やか緑, 探索/調整中=黄
    uint16_t bd = face_ok ? 0x07E0 : 0xFFE0;
    display_fill_rect_internal(spi, 93,  31, 134, 3, bd);
    display_fill_rect_internal(spi, 93, 130, 134, 3, bd);
    display_fill_rect_internal(spi, 93,  31,   3, 102, bd);
    display_fill_rect_internal(spi, 224, 31,   3, 102, bd);

    // ガイドヒント帯 (y=138..164)
    display_fill_rect_internal(spi, 0, 138, LCD_WIDTH, 26, COLOR_BLACK);
    const char *msg = (hint && hint[0]) ? hint : (face_ok ? "OK! とうろくしてね" : "顔を枠にうつしてね");
    int chars = 0;
    for (const char *p = msg; *p; p++) {
        if (((unsigned char)*p & 0xC0) != 0x80) chars++;
    }
    int scale = (chars * 16 <= 300) ? 2 : 1;
    int tw = chars * 8 * scale;
    int tx = (LCD_WIDTH - tw) / 2;
    if (tx < 4) tx = 4;
    display_draw_string_utf8_scaled_internal(spi, tx, 142 + (scale == 1 ? 4 : 0),
                                             msg, scale, face_ok ? 0x07E0 : COLOR_WHITE, COLOR_BLACK);

    // ボタン: [とうろく] (x=16..196, y=176..226) / [やめる] (x=208..304, y=176..226)
    uint16_t reg_bg = face_ok ? 0x04A2 : 0x02B3;
    uint16_t reg_bd = face_ok ? 0x07E0 : 0x07FF;
    draw_rounded_rect(spi, 16, 176, 180, 50, 10, reg_bg, reg_bd);
    display_draw_string_utf8_scaled_internal(spi, 16 + (180 - 4 * 16) / 2, 193, "とうろく", 2, COLOR_WHITE, reg_bg);

    draw_rounded_rect(spi, 208, 176, 96, 50, 10, 0x30A2, 0xFB56);
    display_draw_string_utf8_scaled_internal(spi, 208 + (96 - 3 * 16) / 2, 193, "やめる", 2, COLOR_WHITE, 0x30A2);
    lcd_unlock();
}

void display_draw_face_reg_preview(spi_device_handle_t spi, const uint16_t *rgb565_64x48, bool face_ok)
{
    if (!rgb565_64x48) return;
    lcd_lock();
    // 既存の 64x48 プレビューを 2倍拡大 (128x96) して 16行ストリップ×6回で一括転送 (追加DRAM 0B!)
    for (int sy = 0; sy < 48; sy += 8) {
        for (int dy = 0; dy < 8; dy++) {
            const uint16_t *src = rgb565_64x48 + (sy + dy) * 64;
            uint16_t *dst0 = s_think_eye_canvas + (dy * 2) * 128;
            uint16_t *dst1 = dst0 + 128;
            for (int x = 0; x < 64; x++) {
                uint16_t px = src[x];
                dst0[x * 2]     = px;
                dst0[x * 2 + 1] = px;
                dst1[x * 2]     = px;
                dst1[x * 2 + 1] = px;
            }
        }
        spi_blit(spi, 96, 34 + sy * 2, 128, 16, s_think_eye_canvas);
    }
    // 顔OK/探索中の枠色を軽く維持
    uint16_t bd = face_ok ? 0x07E0 : 0xFFE0;
    display_fill_rect_internal(spi, 93,  31, 134, 2, bd);
    display_fill_rect_internal(spi, 93, 131, 134, 2, bd);
    lcd_unlock();
}

int display_face_reg_hit_test(int tx, int ty)
{
    if (ty < 170 || ty > 236) return -1;
    if (tx >= 12 && tx <= 200) return 1; // とうろく
    if (tx >= 204 && tx <= 310) return 2; // やめる
    return -1;
}

void display_clear_janken_ui(spi_device_handle_t spi)
{
    if (!g_janken_ui_visible) return;
    g_janken_ui_visible = false;
    lcd_lock();
    if (!g_balloon_active) {
        display_fill_rect_internal(spi, 0, 174, LCD_WIDTH, LCD_HEIGHT - 174, COLOR_BLACK);
    }
    lcd_unlock();
}

int display_janken_hit_test(int tx, int ty)
{
    if (!g_janken_ui_visible) return -1;
    if (ty < 170) return -1;
    if (s_game_ui_mode >= 2) {
        // カメラプレイ中: 右側の [やめる] ボタンのみタッチ有効
        if (tx >= 242 && tx <= 316 && ty >= 172 && ty <= 238) {
            return 0;
        }
        return -1;
    }
    const janken_btn_t *btns = (s_game_ui_mode == 1) ? s_acchi_btns : s_janken_btns;
    const int count = (s_game_ui_mode == 1) ? 5 : 4;
    for (int i = 0; i < count; i++) {
        const janken_btn_t *b = &btns[i];
        if (tx >= b->x - 2 && tx <= b->x + b->w + 2 && ty >= b->y - 4 && ty <= b->y + b->h + 4) {
            return i;
        }
    }
    return -1;
}

// ── ミーボが出したじゃんけんの手 / あっち向いてホイ方向カード (顔右側 x=262..315, y=72..135) ──
void display_draw_janken_meebo_hand(spi_device_handle_t spi, int hand, int result)
{
    if (hand < 1 || hand > 7) {
        display_clear_janken_meebo_hand(spi);
        return;
    }
    lcd_lock();
    s_janken_hand_visible = true;

    // 結果に応じた枠色: 1=ユーザー勝ち(ピンク), 2=ミーボ勝ち(ゴールド), 3=あいこ/セーフ(シアン), 0=白
    uint16_t bg_col = (result == 1) ? 0x3882 : ((result == 2) ? 0x39A0 : ((result == 3) ? 0x01EE : 0x18E3));
    uint16_t bd_col = (result == 1) ? 0xFB56 : ((result == 2) ? 0xFFE0 : ((result == 3) ? 0x07FF : COLOR_WHITE));

    const int bx = 262, by = 72, bw = 54, bh = 64;
    // 右マージン全体 (y=56..167) の前シーン残骸を完全掃除してからカードを描画
    display_fill_rect_internal(spi, 260, 56, 58, 112, COLOR_BLACK);
    draw_rounded_rect(spi, bx, by, bw, bh, 10, bg_col, bd_col);

    const char *lbl = "";
    int chars = 2;
    if (hand <= 3) {
        // 32x30 手アイコン (hand: 1=rock->idx 0, 2=scissors->idx 1, 3=paper->idx 2)
        draw_janken_icon_in_canvas(hand - 1, bg_col);
        static const char *const k_lbls[3] = { "グー", "チョキ", "パー" };
        lbl = k_lbls[hand - 1];
        chars = (hand == 2) ? 3 : 2;
    } else {
        // 32x30 方向矢印アイコン (hand: 4=up->0, 5=down->1, 6=left->2, 7=right->3)
        draw_acchi_arrow_in_canvas(hand - 4, bg_col, bd_col);
        static const char *const k_dir_lbls[4] = { "上", "下", "左", "右" };
        lbl = k_dir_lbls[hand - 4];
        chars = 1;
    }
    spi_blit(spi, bx + (bw - 32) / 2, by + 6, 32, 30, s_think_eye_canvas);

    int scale = 2;
    int tw = chars * 8 * scale;
    if (tw > bw - 4) {
        scale = 1;
        tw = chars * 8;
    }
    int tx = bx + (bw - tw) / 2;
    int ty = by + 42 + (scale == 1 ? 4 : 0);
    display_draw_string_utf8_scaled_internal(spi, tx, ty, lbl, scale, COLOR_WHITE, bg_col);

    lcd_unlock();
}

void display_clear_janken_meebo_hand(spi_device_handle_t spi)
{
    if (!s_janken_hand_visible) return;
    s_janken_hand_visible = false;
    lcd_lock();
    display_fill_rect_internal(spi, 260, 56, 58, 112, COLOR_BLACK);
    lcd_unlock();
}

// ══════════════════════════════════════════════════════════════
//  あっち向いてホイ 顔向きアニメーション (上下左右へ顔をクイッと向ける!)
// ══════════════════════════════════════════════════════════════

static void draw_acchi_eye_box(spi_device_handle_t spi, int box_cx, int box_cy,
                               int gx, int gy, int rx, int ry)
{
    int x0 = box_cx - THINK_EYE_W / 2;
    int y0 = box_cy - THINK_EYE_H / 2;
    int cx = THINK_EYE_W / 2 + gx;
    int cy = THINK_EYE_H / 2 + gy;

    uint16_t fg_be = to_be565(COLOR_WHITE);
    memset(s_think_eye_canvas, 0, sizeof(s_think_eye_canvas));

    // ミーボ本来の純白な楕円目 (黒目/瞳なし・顔向きだけで可愛く表現!)
    for (int row = 0; row < THINK_EYE_H; row++) {
        int dy = row - cy;
        if (ry <= 0) continue;
        float t = 1.0f - (float)(dy * dy) / (float)(ry * ry);
        if (t <= 0.0f) continue;
        int hw = (int)(rx * sqrtf(t));
        int xl = cx - hw;
        int xr = cx + hw;
        if (xl < 0) xl = 0;
        if (xr >= THINK_EYE_W) xr = THINK_EYE_W - 1;
        for (int col = xl; col <= xr; col++) {
            s_think_eye_canvas[row * THINK_EYE_W + col] = fg_be;
        }
    }

    spi_blit(spi, x0, y0, THINK_EYE_W, THINK_EYE_H, s_think_eye_canvas);
}

static void draw_acchi_mouth_box(spi_device_handle_t spi, int mx, int my,
                                 bool surprised, bool happy_grin, int mouth_open_pct)
{
    int x0 = MOUTH_CX - THINK_MOUTH_W / 2;
    int y0 = MOUTH_Y - THINK_MOUTH_H / 2;
    int cx = THINK_MOUTH_W / 2 + mx;
    int cy = THINK_MOUTH_H / 2 + my;

    uint16_t fg_be = to_be565(COLOR_WHITE);
    memset(s_think_mouth_canvas, 0, sizeof(s_think_mouth_canvas));

    if (mouth_open_pct > 15) {
        // 発話中は向いた方向のまま口パク連動!
        int rx = 10 + (mouth_open_pct * 5) / 100;
        int ry = 3 + (mouth_open_pct * 5) / 100;
        if (ry > 8) ry = 8;
        for (int row = 0; row < THINK_MOUTH_H; row++) {
            int dy = row - cy;
            float v = 1.0f - (float)(dy * dy) / (float)(ry * ry);
            if (v > 0.0f) {
                int hw = (int)(rx * sqrtf(v));
                int xl = cx - hw, xr = cx + hw;
                if (xl < 0) xl = 0;
                if (xr >= THINK_MOUTH_W) xr = THINK_MOUTH_W - 1;
                for (int col = xl; col <= xr; col++) {
                    s_think_mouth_canvas[row * THINK_MOUTH_W + col] = fg_be;
                }
            }
        }
    } else if (surprised) {
        // 当てられた! 「あっ！」と丸く驚いた口 (o)
        canvas_circle(s_think_mouth_canvas, THINK_MOUTH_W, THINK_MOUTH_H, cx, cy, 7, fg_be);
        canvas_circle(s_think_mouth_canvas, THINK_MOUTH_W, THINK_MOUTH_H, cx, cy, 4, 0x0000);
    } else if (happy_grin) {
        // セーフ / 勝ち! ニッコリ笑顔口 (◡)
        for (int dx = -14; dx <= 14; dx++) {
            float u = (float)dx / 14.0f;
            int dy = (int)roundf(5.5f * (1.0f - u * u)) - 2;
            canvas_circle(s_think_mouth_canvas, THINK_MOUTH_W, THINK_MOUTH_H, cx + dx, cy + dy, 2, fg_be);
        }
    } else {
        // 通常の可愛いにっこり一文字
        for (int dx = -12; dx <= 12; dx++) {
            canvas_circle(s_think_mouth_canvas, THINK_MOUTH_W, THINK_MOUTH_H, cx + dx, cy, 2, fg_be);
        }
    }

    spi_blit(spi, x0, y0, THINK_MOUTH_W, THINK_MOUTH_H, s_think_mouth_canvas);
}

void display_draw_acchi_look(spi_device_handle_t spi, int dir, int role, int result,
                             int64_t now_ms, int mouth_open_pct)
{
    if (dir < 1 || dir > 4) return;
    if (s_acchi_look_active && s_acchi_look_dir_cur == dir && (now_ms - s_acchi_look_last_ms) < 33) {
        return;
    }
    s_acchi_look_last_ms = now_ms;

    lcd_lock();
    if (!s_acchi_look_active || s_acchi_look_dir_cur != dir) {
        s_acchi_look_active = true;
        s_acchi_look_dir_cur = dir;
        s_acchi_look_start_ms = now_ms;
        display_fill_rect_internal(spi, 58, 56, 200, 54, COLOR_BLACK);
        display_fill_rect_internal(spi, CHEEK_L_X - ANIM_CHEEK_W / 2, ANIM_CHEEK_Y0, ANIM_CHEEK_W, ANIM_CHEEK_H, COLOR_BLACK);
        display_fill_rect_internal(spi, CHEEK_R_X - ANIM_CHEEK_W / 2, ANIM_CHEEK_Y0, ANIM_CHEEK_W, ANIM_CHEEK_H, COLOR_BLACK);
        display_fill_rect_internal(spi, MOUTH_CX - 38, MOUTH_Y - 12, 76, 24, COLOR_BLACK);
    }

    // 220ms でクイッと勢いよく顔を向けるイージング (ease-out back 風)
    float t = (float)(now_ms - s_acchi_look_start_ms) / 220.0f;
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    float inv = 1.0f - t;
    float p = 1.0f - inv * inv * inv; // 滑らか＆キレのあるイーズアウト

    // role==1(防御: 顔を大きく向ける) / role==2(攻撃: 指差し方向へ視線を向ける)
    float scale = (role == 1) ? 1.0f : 0.70f;
    s_mood_active = false;

    int dx_sign = (dir == 3) ? -1 : ((dir == 4) ? 1 : 0); // 3=左, 4=右
    int dy_sign = (dir == 1) ? -1 : ((dir == 2) ? 1 : 0); // 1=上, 2=下

    int eye_dx   = (int)roundf(dx_sign * 14.0f * scale * p);
    int eye_dy   = (int)roundf(dy_sign * 8.0f  * scale * p);
    int cheek_dx = (int)roundf(dx_sign * 7.0f  * scale * p); // ANIM_CHEEK_W=44 内に CHEEK_R=15 が完全に収まる範囲 (残像ゼロ!)
    int cheek_dy = (int)roundf(dy_sign * 5.0f  * scale * p);
    int mouth_dx = (int)roundf(dx_sign * 13.0f * scale * p);
    int mouth_dy = (int)roundf(dy_sign * 4.0f  * scale * p);

    // 左右を向くときは奥側の目を少し細くして立体的な顔向きを演出!
    int l_rx = (dir == 3 && role == 1) ? 16 : 20;
    int r_rx = (dir == 4 && role == 1) ? 16 : 20;
    int ry   = (dy_sign != 0 && role == 1) ? 17 : 20;

    bool surprised  = (role == 1 && result == 1); // ユーザーに当てられた!
    bool happy_grin = (result == 2 || (role == 1 && result == 3)); // 勝ち or 回避成功!

    draw_acchi_eye_box(spi, EYE_L_X, EYE_Y, eye_dx, eye_dy, l_rx, ry);
    draw_acchi_eye_box(spi, EYE_R_X, EYE_Y, eye_dx, eye_dy, r_rx, ry);
    draw_anim_cheek_box(spi, CHEEK_L_X, cheek_dx, 3 + cheek_dy, CHEEK_R, CHEEK_R);
    draw_anim_cheek_box(spi, CHEEK_R_X, cheek_dx, 3 + cheek_dy, CHEEK_R, CHEEK_R);
    draw_acchi_mouth_box(spi, mouth_dx, mouth_dy, surprised, happy_grin, mouth_open_pct);

    lcd_unlock();
}

void display_clear_acchi_look(spi_device_handle_t spi)
{
    if (!s_acchi_look_active) return;
    s_acchi_look_active = false;
    s_acchi_look_dir_cur = 0;
    lcd_lock();
    display_fill_rect_internal(spi, 58, 56, 200, 54, COLOR_BLACK);
    display_fill_rect_internal(spi, CHEEK_L_X - ANIM_CHEEK_W / 2, ANIM_CHEEK_Y0, ANIM_CHEEK_W, ANIM_CHEEK_H, COLOR_BLACK);
    display_fill_rect_internal(spi, CHEEK_R_X - ANIM_CHEEK_W / 2, ANIM_CHEEK_Y0, ANIM_CHEEK_W, ANIM_CHEEK_H, COLOR_BLACK);
    display_fill_rect_internal(spi, MOUTH_CX - 38, MOUTH_Y - 12, 76, 24, COLOR_BLACK);
    draw_cheeks(spi);
    display_draw_eyes(spi, 100);
    display_draw_mouth(spi, false);
    lcd_unlock();
}

