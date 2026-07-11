// audio.h — I2S マイク入力 / スピーカー出力 / 録音バッファ
#pragma once

#include "esp_err.h"
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

// ── I2S マイクピン (CoreS3 マイク) ──
#define MIC_BCLK_PIN   34
#define MIC_WS_PIN     33
#define MIC_DIN_PIN    14
#define MIC_MCLK_PIN   0
#define MIC_SAMPLE_RATE 48000
#define MIC_READ_SIZE   1024

// ── I2S スピーカーピン (CoreS3 内蔵 AW88298 アンプ) ──
#define SPK_BCLK_PIN   34
#define SPK_WS_PIN     33
#define SPK_DOUT_PIN   13
#define SPK_SAMPLE_RATE 48000  // 48kHz で再生

// ── 録音バッファ (16kHz ダウンサンプリング保存) ──
#define RECORD_SAMPLE_RATE 16000  // 録音保存レートは16kHz (I2Sは48kHzで取得後 3:1 ダウンサンプリング)
// WAV ダウンロードにも同バッファを再利用 (アップロード後は上書き可)。
// 144000 = 16000Hz × 2bytes × 4.5s  (5s = 160000 だと free heap が 15KB しか残らず TCP が不安定になる)
#define RECORD_BUF_SIZE  144000
#define RECORD_MAX_MS    ((RECORD_BUF_SIZE * 1000) / (RECORD_SAMPLE_RATE * 2))

// 全二重（マイク＆スピーカー）I2S初期化
esp_err_t audio_init(void);

// マイクから1チャンク読み出し
size_t audio_mic_read(uint8_t *buf, size_t len);

// PCM 音量レベル算出
int audio_calc_level(const uint8_t *buf, size_t len);

// 録音制御
void audio_record_start(void);
void audio_record_stop(void);
bool audio_is_recording(void);
const int16_t *audio_get_recording(size_t *out_samples);
void audio_send_recording_serial(void);

// スピーカーへ PCM データを出力して再生
void audio_spk_play(const int16_t *samples, size_t count);
void audio_spk_clear(void);
void audio_spk_enable(bool enable);

// 録音バッファの一時解放・再確保 (TTS など大きなメモリが必要な前後に呼ぶ)
void audio_free_recording_buffer(void);
bool audio_realloc_recording_buffer(void);

// 録音バッファに自動ゲイン補正を適用 (Gemini 送信前に呼ぶ)
// 音声認識に最適な振幅になるよう正規化する
void audio_auto_gain(void);

// シリアルから音声再生データを受信して再生するタスク
void audio_play_receive_loop(void);

// ソフトウェア音量 (0-100%, デフォルト70)
void audio_set_volume(int pct);
int  audio_get_volume(void);
