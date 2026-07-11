// gemini.h — ミーボローカルサーバー連携モジュール
#pragma once

#include "esp_err.h"
#include "driver/spi_master.h"
#include <stdint.h>
#include <stddef.h>

/**
 * 録音 PCM を WAV 化してローカルサーバーへ POST し、
 * STT + LLM + TTS を一括処理して返答音声を再生する。
 *
 * @param spi          LCD の SPI ハンドル
 * @param samples      録音データ (16kHz, 16bit, モノラル)
 * @param count        サンプル数
 * @param out_response 返答テキストを格納するバッファ (X-Miibo-Text ヘッダーから取得)
 * @param max_len      バッファの最大バイト長
 * @return ESP_OK on success
 */
esp_err_t miibo_chat(spi_device_handle_t spi,
                     const int16_t *samples, size_t count,
                     char *out_response, size_t max_len);
