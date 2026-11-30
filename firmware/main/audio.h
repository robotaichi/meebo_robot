// audio.h — I2S マイク入力 / スピーカー出力 + リアルタイム PCM ストリーミング
#pragma once

#include "esp_err.h"
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

// ── マイク I2S ピン (M5Stack CoreS3 ES7210) ──
#define MIC_MCLK_PIN    0
#define MIC_BCLK_PIN    34
#define MIC_WS_PIN      33
#define MIC_DIN_PIN     14
#define MIC_SAMPLE_RATE 48000
#define MIC_READ_SIZE   1024

// ── スピーカー I2S ピン (M5Stack CoreS3 AW88298) ──
#define SPK_BCLK_PIN    34
#define SPK_WS_PIN      33
#define SPK_DOUT_PIN    13
#define SPK_SAMPLE_RATE 48000

// ── 録音 / リアルタイム配信レート (16kHz モノラル) ──
#define RECORD_SAMPLE_RATE 16000
#define RECORD_BUF_SIZE    192000  // 6.0s (PSRAM上で余裕を持って確保)
#define RECORD_MAX_MS      ((RECORD_BUF_SIZE * 1000) / (RECORD_SAMPLE_RATE * 2))

// プリロールリングバッファ: 直前 320ms (5120 サンプル = 10240 bytes)
#define PREROLL_SAMPLES    5120

// リアルタイム PCM 配信コールバック (16kHz int16 mono)
typedef void (*audio_pcm_cb_t)(const int16_t *samples, size_t count);

// 全二重（マイク＆スピーカー）I2S初期化
esp_err_t audio_init(void);

// マイクから PCM データを読み取る (戻り値: 読み取ったバイト数)
size_t audio_mic_read(uint8_t *buf, size_t len);

// リアルタイム PCM コールバック設定 (録音中のみ呼ばれる)
void audio_set_pcm_callback(audio_pcm_cb_t cb);

// 常時音声ストリームコールバック設定 (Silero VAD 自動聞き取り用, 32msごとに常時呼ばれる)
void audio_set_stream_callback(audio_pcm_cb_t cb);

// 直前のプリロール音声 (16kHz int16) を取り出して out_buf にコピー (戻り値: サンプル数)
size_t audio_get_preroll(int16_t *out_buf, size_t max_samples);

// プリロールバッファをクリア
void audio_clear_preroll(void);

// PCM バッファから音量レベルを計算 (0〜100)
int audio_calc_level(const uint8_t *buf, size_t len);

// 録音制御
void audio_record_start(void);
void audio_record_stop(void);
bool audio_is_recording(void);
const int16_t *audio_get_recording(size_t *out_samples);
void audio_auto_gain(void);
void audio_free_recording_buffer(void);
bool audio_realloc_recording_buffer(void);
void audio_send_recording_serial(void);

// スピーカー出力制御
void audio_spk_play(const int16_t *samples, size_t count);
void audio_spk_clear(void);
void audio_spk_enable(bool enable);
void audio_play_receive_loop(void);

// 音量制御 (ソフトウェアゲイン, 0-100%)
void audio_set_volume(int pct);
int  audio_get_volume(void);
