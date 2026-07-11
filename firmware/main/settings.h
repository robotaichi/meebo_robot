// settings.h — スワイプダウン設定パネル (明るさ / 音量 / WiFi)
#pragma once

#include "driver/spi_master.h"
#include <stdbool.h>

// 起動時に NVS から設定を読み込み、輝度・音量を適用する
void settings_init(spi_device_handle_t spi);

// パネルを開く (全画面オーバーレイ表示)
void settings_open(spi_device_handle_t spi);

// パネルを閉じて顔画面に戻る
void settings_close(spi_device_handle_t spi);

// パネルが開いているか
bool settings_is_open(void);

// タッチイベントをパネルに渡す (メインループから毎フレーム呼ぶ)
// touched: 現在タッチ中, was_touched: 前フレームのタッチ状態
void settings_handle_touch(spi_device_handle_t spi, int tx, int ty,
                           bool touched, bool was_touched);

// 現在の設定値を取得
int settings_get_brightness(void); // 0-100
int settings_get_volume(void);     // 0-100
