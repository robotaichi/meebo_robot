// camera.h — M5Stack CoreS3 内蔵カメラ (GC0308) ドライバ
#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// カメラ初期化 (board_i2c_init / board_power_on の後に呼ぶこと)
esp_err_t camera_module_init(void);

// カメラが利用可能か
bool camera_module_is_ready(void);

// 現在の解像度と JPEG/RAW のキャプチャを取得して JPEG バッファに格納
// out_buf は呼び出し側で free() すること
// 戻り値: ESP_OK で成功
esp_err_t camera_capture_jpeg(uint8_t **out_buf, size_t *out_len, uint8_t quality);
esp_err_t camera_capture_jpeg_ex(uint8_t **out_buf, size_t *out_len, uint8_t quality, bool drop_stale);

// ライブカメラプレビュー (64x48 ミラー反転 RGB565・PSRAM確保・追加内部DRAM 0B)
#define CAM_PREVIEW_W 64
#define CAM_PREVIEW_H 48
void camera_set_preview_enabled(bool enabled);
bool camera_take_preview_frame(uint16_t *dst_buf);

// I2C バススキャン (診断ログ出力)
void camera_i2c_scan(void);
