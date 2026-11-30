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

void display_draw_face_full(spi_device_handle_t spi, int eye_open_pct)
{
    lcd_lock();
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
    lcd_lock();
    display_fill_rect_internal(spi, 4, 4, 20, 20, COLOR_BLACK);
    if (recording) {
        display_fill_circle_internal(spi, 14, 14, 8, 0xF800);  // 赤丸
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
        int b = (int)sqrtf((float)(r * r - a * a));
        int b2 = (int)sqrtf((float)((r - 2) * (r - 2) - a * a));
        if (b2 < 0) b2 = 0;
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

// ── WiFi アイコン（扇形の電波マーク）──
// 右上に描画。扇形の弧を3段階で表示。

#define WIFI_ICON_CX  302   // アイコン中心X
#define WIFI_ICON_CY  18    // アイコン中心Y（ドットの位置）
#define WIFI_ICON_CLR_X  290
#define WIFI_ICON_CLR_Y  0
#define WIFI_ICON_CLR_W  30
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

void display_draw_scroll_text(spi_device_handle_t spi, const char *text, int scroll_px, uint16_t text_color)
{
    static uint16_t canvas[24][280];

    // キャンバスを白でクリア (BE: SPI DMA はメモリ順で転送)
    uint16_t bg_be = ((uint16_t)(COLOR_WHITE >> 8)) | ((uint16_t)(COLOR_WHITE << 8));
    for (int y = 0; y < 24; y++) {
        for (int x = 0; x < 280; x++) {
            canvas[y][x] = bg_be;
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

    draw_string_to_canvas(canvas, start_x, text, text_color, COLOR_WHITE);
    
    lcd_lock();
    int win_y = BUB_Y + (BUB_H - 24) / 2; // 吹き出しの高さ BUB_H (62) の上下中央に配置
    int win_x = BUB_X + 14;               // 吹き出しの左枠線(6)+角丸カーブから十分に保護された安全な座標 (20)
    lcd_set_window(spi, win_x, win_y, win_x + 280 - 1, win_y + 24 - 1);
    
    gpio_set_level(LCD_DC_PIN, 1);
    spi_transaction_t t = {
        .length = 280 * 24 * 2 * 8,
        .tx_buffer = canvas
    };
    spi_device_polling_transmit(spi, &t);
    lcd_unlock();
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
        // 目と口のみ綺麗にクリア (ほっぺと吹き出しはそのまま維持してちらつきゼロ)
        display_fill_rect_internal(spi, 50, 56, 220, 54, COLOR_BLACK);
        display_fill_rect_internal(spi, MOUTH_CX - 38, MOUTH_Y - 12, 76, 24, COLOR_BLACK);
        g_tilt_f = 0.0f;
        g_prev_tilt_f = 0.0f;
        draw_cheeks(spi);
    }

    // 1. 視線: 右上をじっくり見つめて考える → 左上へスーッと移してじっくり考える
    float phase = (float)(now_ms % 3200) / 3200.0f * 2.0f * (float)M_PI;
    float eased = tanhf(sinf(phase) * 2.2f);  // 端でじっくり止まるイージング
    int gx = (int)(eased * 10.0f);            // 左右 -10..+10px
    int gy = -4;                              // 少し上目づかい

    // 2. まぶた: 普段は可愛い半目(ジト目: 上40%カット)、たまにさらに少し細めて「うーん…」
    float lid_breath = sinf((float)(now_ms % 1800) / 1800.0f * 2.0f * (float)M_PI);
    int lid_cut = 3 + (int)(lid_breath * 1.5f); // cy-3付近で上まぶた水平カット → 半目ジト目

    // 3. 左右のジト目と「うーん…」波口をちらつきゼロの一括SPI転送で描画
    draw_think_jitome_box(spi, EYE_L_X, EYE_Y, gx, gy, 21, 21, lid_cut);
    draw_think_jitome_box(spi, EYE_R_X, EYE_Y, gx, gy, 21, 21, lid_cut);
    draw_think_mouth_box(spi, gx);

    lcd_unlock();
}

void display_clear_thinking(spi_device_handle_t spi)
{
    if (!s_thinking_active) return;
    s_thinking_active = false;
    lcd_lock();
    display_fill_rect_internal(spi, 50, 56, 220, 54, COLOR_BLACK);
    display_fill_rect_internal(spi, MOUTH_CX - 38, MOUTH_Y - 12, 76, 24, COLOR_BLACK);
    g_tilt_f = 0.0f;
    g_prev_tilt_f = 0.0f;
    g_prev_tilt_f_mouth = 0.0f;
    g_prev_eye_h = EYE_H;
    g_tilt_changed = false;
    draw_cheeks(spi);
    display_draw_eyes(spi, 100);
    display_draw_mouth(spi, false);
    lcd_unlock();
}

// ══════════════════════════════════════════════════════════════
//  聞き取り中アニメーション:
//  声に反応して「うんうん」と頷くパッチリ目 + やさしい微笑み口 (ちらつき 0%)
// ══════════════════════════════════════════════════════════════

static bool    s_listening_active = false;
static int64_t s_listening_last_ms = 0;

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

static void draw_listen_mouth_box(spi_device_handle_t spi, int nod_y)
{
    int x0 = MOUTH_CX - THINK_MOUTH_W / 2;
    int y0 = MOUTH_Y - THINK_MOUTH_H / 2;
    int cx = THINK_MOUTH_W / 2;
    int cy = THINK_MOUTH_H / 2 - 2 + (nod_y / 2);

    uint16_t fg_be = (uint16_t)((COLOR_WHITE >> 8) | (COLOR_WHITE << 8));
    memset(s_think_mouth_canvas, 0, sizeof(s_think_mouth_canvas));

    // やさしく微笑みながら「うんうん」と聞いている口 (幅 34px, 下にゆるやかな放物線カーブ)
    const int half_len = 17;
    for (int dx = -half_len; dx <= half_len; dx++) {
        float u = (float)dx / (float)half_len; // -1.0 .. +1.0
        int dy = (int)roundf(5.0f * (1.0f - u * u));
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

void display_draw_listening(spi_device_handle_t spi, int64_t now_ms, int mic_level)
{
    if (s_listening_active && (now_ms - s_listening_last_ms) < 33) {
        return;
    }
    s_listening_last_ms = now_ms;

    lcd_lock();

    if (!s_listening_active) {
        s_listening_active = true;
        display_fill_rect_internal(spi, 50, 56, 220, 54, COLOR_BLACK);
        display_fill_rect_internal(spi, MOUTH_CX - 38, MOUTH_Y - 12, 76, 24, COLOR_BLACK);
        g_tilt_f = 0.0f;
        g_prev_tilt_f = 0.0f;
        draw_cheeks(spi);
    }

    // 1. 「うん、うん」とやさしく頷く上下モーション (850ms周期)
    float nod_phase = (float)(now_ms % 850) / 850.0f * 2.0f * (float)M_PI;
    int nod_y = (int)roundf(sinf(nod_phase) * 3.0f); // -3 .. +3px

    // 2. 声の大きさに応じて目がほんの少しパッチリ大きく反応 (rx: 21..22, ry: 20..23)
    int boost = (mic_level > 15) ? ((mic_level - 15) / 15) : 0;
    if (boost > 3) boost = 3;
    int rx = 21 + (boost > 1 ? 1 : 0);
    int ry = 20 + boost; // 最大 23 (枠 50px 内にぴったり収まる)

    // 3. 左右の目とやさしい微笑み口をちらつきゼロの一括SPI転送で描画
    draw_listen_eye_box(spi, EYE_L_X, EYE_Y, 0, nod_y, rx, ry);
    draw_listen_eye_box(spi, EYE_R_X, EYE_Y, 0, nod_y, rx, ry);
    draw_listen_mouth_box(spi, nod_y);

    lcd_unlock();
}

void display_clear_listening(spi_device_handle_t spi)
{
    if (!s_listening_active) return;
    s_listening_active = false;
    lcd_lock();
    display_fill_rect_internal(spi, 50, 56, 220, 54, COLOR_BLACK);
    display_fill_rect_internal(spi, MOUTH_CX - 38, MOUTH_Y - 12, 76, 24, COLOR_BLACK);
    g_tilt_f = 0.0f;
    g_prev_tilt_f = 0.0f;
    g_prev_tilt_f_mouth = 0.0f;
    g_prev_eye_h = EYE_H;
    g_tilt_changed = false;
    draw_cheeks(spi);
    display_draw_eyes(spi, 100);
    display_draw_mouth(spi, false);
    lcd_unlock();
}
