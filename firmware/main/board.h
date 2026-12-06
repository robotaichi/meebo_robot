// board.h — M5Stack CoreS3 ハードウェア初期化（board.rs からの移植）
#pragma once

#include "driver/i2c.h"
#include "driver/spi_master.h"
#include "esp_err.h"

// ── I2C デバイスアドレス ──
#define AXP2101_ADDR   0x34   // 電源管理 IC
#define AW9523_ADDR    0x58   // GPIO 拡張
#define FT6336_ADDR    0x38   // タッチコントローラ
#define ES7210_ADDR    0x40   // マイク ADC
#define LTR553_ADDR    0x23   // 近接/環境光センサー

// ── I2C ピン (CoreS3 内部バス) ──
#define I2C_SDA_PIN    12
#define I2C_SCL_PIN    11
#define I2C_FREQ_HZ    100000
#define I2C_PORT       I2C_NUM_0

// ── LCD SPI ピン ──
#define LCD_SCLK_PIN   36
#define LCD_MOSI_PIN   37
#define LCD_CS_PIN     3
#define LCD_DC_PIN     35
#define LCD_WIDTH      320
#define LCD_HEIGHT     240

// ── 初期化関数 ──

// I2C バス初期化
esp_err_t board_i2c_init(void);

// AXP2101 + AW9523 電源供給
void board_power_on(void);

// LCD SPI 初期化
esp_err_t board_lcd_init(spi_device_handle_t *out_spi);

// ES7210 マイク ADC 初期化 (Phase 1 以降で使用)
void board_es7210_init(void);

// FT6336 タッチ座標読み取り (押下中なら true, x/y にセット)
bool board_touch_read(int *x, int *y);

// バックライト輝度設定 (AW9523 P0.2 LED DIM モード, pct: 0-100)
void board_set_brightness(int pct);

// AXP2101 バッテリー・電源情報
typedef struct {
    int  pct;              // バッテリー残量 0〜100 (未検出時は -1)
    int  voltage_mv;       // バッテリー電圧 [mV]
    bool battery_present;  // バッテリー検出あり
    bool charging;         // 充電中
    bool charge_done;      // 充電完了
    bool vbus_present;     // USB (VBUS) 給電あり
    bool valid;            // I2C 読み取り成功
} board_battery_t;

// AXP2101 から現在のバッテリー残量・充電状態を読み取る
bool board_read_battery(board_battery_t *out);

// AXP2101 物理電源ボタン (PWRON) のイベントをポーリング
// 戻り値: 0=なし, 1=短押し, 2=長押し(約1.5秒: 電源OFF要求!)
int board_poll_power_key(void);

// AXP2101 経由で本体電源を安全に OFF にする (戻らない)
void board_power_off(void);
