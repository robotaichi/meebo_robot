// audio.c — I2S マイク入力 / スピーカー出力 + 録音・再生
#include "audio.h"
#include "driver/i2s_std.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <math.h>
#include <string.h>
#include <stdio.h>
#include <inttypes.h>

#include "board.h"
#include "rom/gpio.h"
#include "soc/gpio_sig_map.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"

static const char *TAG = "audio";

static i2s_chan_handle_t rx_handle = NULL; // マイク (I2S1)
static i2s_chan_handle_t tx_handle = NULL; // スピーカー (I2S0)

// ── 録音バッファ & プリロールリングバッファ ──
static int16_t *record_buf = NULL;
static void *s_orig_record_buf = NULL;
static size_t record_pos = 0;
static bool recording = false;
static int s_downsample_counter = 0; // 48kHz→16kHz 3:1ダウンサンプリング用

static int16_t s_preroll_buf[PREROLL_SAMPLES];
static size_t  s_preroll_wr = 0;
static size_t  s_preroll_filled = 0;
static audio_pcm_cb_t s_pcm_cb = NULL;
static int16_t s_stream_chunk[512];
static size_t  s_stream_pos = 0;

static audio_pcm_cb_t s_always_stream_cb = NULL;
static int16_t s_always_chunk[512];
static size_t  s_always_pos = 0;

void audio_set_pcm_callback(audio_pcm_cb_t cb)
{
    s_pcm_cb = cb;
    s_stream_pos = 0;
}

void audio_set_stream_callback(audio_pcm_cb_t cb)
{
    if (s_always_stream_cb == cb) return;
    s_always_stream_cb = cb;
    s_always_pos = 0;
}

void audio_clear_preroll(void)
{
    s_preroll_wr = 0;
    s_preroll_filled = 0;
}

size_t audio_get_preroll(int16_t *out_buf, size_t max_samples)
{
    if (!out_buf || max_samples == 0 || s_preroll_filled == 0) return 0;
    size_t count = s_preroll_filled;
    if (count > max_samples) count = max_samples;
    size_t start = (s_preroll_wr + PREROLL_SAMPLES - count) % PREROLL_SAMPLES;
    for (size_t i = 0; i < count; i++) {
        out_buf[i] = s_preroll_buf[(start + i) % PREROLL_SAMPLES];
    }
    return count;
}

// ── AW88298 I2C レジスタ書き込み ──
static void aw88298_write_reg(uint8_t reg, uint16_t value)
{
    // AW88298 は 16bit レジスタ値を Big-Endian (MSB first) で受け取る
    uint16_t swapped = (uint16_t)((value >> 8) | (value << 8));
    uint8_t buf[3];
    buf[0] = reg;
    buf[1] = (uint8_t)(swapped & 0xFF);
    buf[2] = (uint8_t)((swapped >> 8) & 0xFF);
    
    esp_err_t err = i2c_master_write_to_device(I2C_PORT, 0x36, buf, 3, pdMS_TO_TICKS(100));
    if (err != ESP_OK) {
        ESP_LOGE("audio", "AW88298 I2C write failed on reg 0x%02X: %s", reg, esp_err_to_name(err));
    }
}

// ── マイク I2S 初期化 ──

esp_err_t audio_init(void)
{
    ESP_LOGI(TAG, "Initializing I2S Full-Duplex (Mic & Speaker) on I2S_NUM_0");

    // record_buf を I2S DMA より先に確保する。
    // DMA 確保 (16KB) の前に 160KB の連続ブロックを取ることで断片化を防ぐ。
    record_buf = malloc(RECORD_BUF_SIZE);
    if (!record_buf) {
        ESP_LOGE(TAG, "Failed to allocate record_buf! free=%u", (unsigned)esp_get_free_heap_size());
        return ESP_ERR_NO_MEM;
    }
    memset(record_buf, 0, RECORD_BUF_SIZE);
    s_orig_record_buf = record_buf;
    ESP_LOGI(TAG, "record_buf=%p (%u bytes) free=%u",
             record_buf, (unsigned)RECORD_BUF_SIZE, (unsigned)esp_get_free_heap_size());

    // I2S0 ポートに対して TX と RX チャネルを同時に作成
    // auto_clear=true: DMA underrun 時に最後バッファ繰り返し再生を防ぎ、無音を出力する
    // dma_desc_num=2, dma_frame_num=1024: TX+RX 計 16KB
    //   一時的に desc=4 (32KB) へ倍増して試したが、実測で VOICEVOX cloud の
    //   応答が1回の読み込みで最大2秒近く止まることがあり、DMA バッファをどれだけ
    //   増やしても焼け石に水だったため元に戻した (音切れ対策は gemini.c 側で
    //   応答を事前に全部ダウンロードしてから再生する方式で対応する)
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 6;
    chan_cfg.dma_frame_num = 512;
    chan_cfg.auto_clear = true;

    esp_err_t err = i2s_new_channel(&chan_cfg, &tx_handle, &rx_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create I2S channels: %s", esp_err_to_name(err));
        return err;
    }

    // ── マイク (RX チャネル) の初期化 ──
    // クロックピン（MCLK, BCLK, WS）をマイク（RX）側にアサインし、I2Sマスターとしてクロックを生成します。
    i2s_std_config_t rx_std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MIC_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = MIC_MCLK_PIN,    // GPIO 0
            .bclk = MIC_BCLK_PIN,    // GPIO 34
            .ws   = MIC_WS_PIN,      // GPIO 33
            .dout = I2S_GPIO_UNUSED,
            .din  = MIC_DIN_PIN,  // GPIO 14
        },
    };
    err = i2s_channel_init_std_mode(rx_handle, &rx_std_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to init RX channel std mode: %s", esp_err_to_name(err));
        return err;
    }

    // ── スピーカー (TX チャネル) の初期化 ──
    // TXチャネルは、RXチャネルが生成する物理クロックを共有するため、クロックピンは UNUSED に設定します。
    i2s_std_config_t tx_std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SPK_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = I2S_GPIO_UNUSED,
            .ws   = I2S_GPIO_UNUSED,
            .dout = SPK_DOUT_PIN,    // GPIO 13
            .din  = I2S_GPIO_UNUSED,
        },
    };
    err = i2s_channel_init_std_mode(tx_handle, &tx_std_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to init TX channel std mode: %s", esp_err_to_name(err));
        return err;
    }

    // マイク(RX) と スピーカー(TX) の両チャネルを有効化します
    err = i2s_channel_enable(rx_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to enable rx channel: %s", esp_err_to_name(err));
        return err;
    }

    err = i2s_channel_enable(tx_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to enable tx channel: %s", esp_err_to_name(err));
        return err;
    }

    // ── AW88298 アンプチップの初期化 (I2C) ──
    // 両チャネルが有効化され、I2SのBCLK/WSクロックが物理ピンへ常時出力されるようになったため、
    // ここでアンプチップへ初期設定を安全に流し込みます
    vTaskDelay(pdMS_TO_TICKS(10));
    aw88298_write_reg(0x61, 0x0673);  // boost mode disabled
    aw88298_write_reg(0x04, 0x4000);  // 初期状態はアンプをシャットダウン(パワーダウン)状態にしておきます
    aw88298_write_reg(0x05, 0x0008);  // RMSE=0 HAGCE=0 HDCCE=0 HMUTE=0
    aw88298_write_reg(0x06, 0x14C9);  // 48kHz 再生用に設定 (M5Unifiedのrate_tblから算出)
    aw88298_write_reg(0x0C, 0x0064);  // 音量設定 (M5Unifiedのデフォルト値0x0064を採用: 約40%)

    ESP_LOGI(TAG, "I2S Full-Duplex initialization complete. free=%u", (unsigned)esp_get_free_heap_size());
    return ESP_OK;
}

size_t audio_mic_read(uint8_t *buf, size_t len)
{
    size_t bytes_read = 0;
    esp_err_t err = i2s_channel_read(rx_handle, buf, len, &bytes_read, 0);
    if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
        ESP_LOGW(TAG, "i2s_channel_read error: %s", esp_err_to_name(err));
    }

    if (bytes_read > 0) {
        size_t samples = bytes_read / 4; // 1サンプル = L (2byte) + R (2byte) = 4bytes
        size_t max_samples = RECORD_BUF_SIZE / 2;
        const int16_t *src = (const int16_t *)buf;
        // 48kHz → 16kHz へ 3:1 ダウンサンプリングしながら L チャンネルを処理
        for (size_t i = 0; i < samples; i++) {
            if (s_downsample_counter % 3 == 0) {
                int16_t s = src[i * 2];
                // 常時プリロールリングバッファに保持 (ハンズフリー発話開始時の語頭欠け防止)
                s_preroll_buf[s_preroll_wr] = s;
                s_preroll_wr = (s_preroll_wr + 1) % PREROLL_SAMPLES;
                if (s_preroll_filled < PREROLL_SAMPLES) s_preroll_filled++;

                if (recording) {
                    if (record_buf && record_pos < max_samples) {
                        record_buf[record_pos++] = s;
                    }
                    if (s_pcm_cb) {
                        s_stream_chunk[s_stream_pos++] = s;
                        if (s_stream_pos >= 512) {  // 32ms (1024B) ごとに即時送信
                            s_pcm_cb(s_stream_chunk, s_stream_pos);
                            s_stream_pos = 0;
                        }
                    }
                } else if (s_always_stream_cb) {
                    s_always_chunk[s_always_pos++] = s;
                    if (s_always_pos >= 512) {      // 32ms (1024B) ごとに Silero VAD へ直送
                        s_always_stream_cb(s_always_chunk, s_always_pos);
                        s_always_pos = 0;
                    }
                }
            }
            s_downsample_counter++;
        }
        if (recording && record_buf && record_pos >= max_samples && !s_pcm_cb) {
            recording = false;
            ESP_LOGI(TAG, "Recording buffer full");
        }
    }
    return bytes_read;
}

int audio_calc_level(const uint8_t *buf, size_t len)
{
    size_t n = len / 4; // L(2byte) + R(2byte)
    if (n == 0) return 0;
    float sum = 0.0f;
    const int16_t *samples = (const int16_t *)buf;
    for (size_t i = 0; i < n; i++) {
        float s = (float)samples[i * 2]; // Lチャンネルのみで音量を計算
        sum += s * s;
    }
    float rms = sqrtf(sum / (float)n);
    if (rms < 1.0f) return 0;
    float dbfs = 20.0f * log10f(rms / 32768.0f);
    float level = (dbfs + 60.0f) / 60.0f * 100.0f;
    if (level < 0.0f) level = 0.0f;
    if (level > 100.0f) level = 100.0f;
    return (int)level;
}

void audio_auto_gain(void)
{
    if (!record_buf || record_pos == 0) return;

    // ピーク振幅を探索
    int32_t peak = 0;
    for (size_t i = 0; i < record_pos; i++) {
        int32_t v = record_buf[i] < 0 ? -(int32_t)record_buf[i] : (int32_t)record_buf[i];
        if (v > peak) peak = v;
    }

    // ピークが小さすぎる場合（ほぼ無音）はゲインを適用しない
    if (peak < 512) {
        ESP_LOGI(TAG, "auto_gain: peak=%d (silence, skip)", (int)peak);
        return;
    }

    // ターゲット: フルスケールの 65% (21299) に正規化
    // ゲインを上限 12× (21.6dB) でクランプ (過剰増幅によるノイズ増大を防止)
    float gain = 21299.0f / (float)peak;
    if (gain <= 1.1f) {
        ESP_LOGI(TAG, "auto_gain: peak=%d, gain=%.2f (already loud, skip)", (int)peak, gain);
        return;
    }
    if (gain > 12.0f) gain = 12.0f;

    ESP_LOGI(TAG, "auto_gain: peak=%d, gain=%.2f (%.1f dB)", (int)peak, gain, 20.0f * log10f(gain));

    for (size_t i = 0; i < record_pos; i++) {
        int32_t v = (int32_t)((float)record_buf[i] * gain);
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        record_buf[i] = (int16_t)v;
    }
}

void audio_free_recording_buffer(void)
{
    recording = false;
    if (record_buf) {
        free(record_buf);
        record_buf = NULL;
        record_pos = 0;
        ESP_LOGI(TAG, "Recording buffer freed (%d KB)", (int)(RECORD_BUF_SIZE / 1024));
    }
}

bool audio_realloc_recording_buffer(void)
{
    if (record_buf) return true;
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    size_t free_total = esp_get_free_heap_size();
    ESP_LOGI(TAG, "Realloc attempt: need=%u, largest=%u, free_total=%u",
             (unsigned)RECORD_BUF_SIZE, (unsigned)largest, (unsigned)free_total);
    record_buf = malloc(RECORD_BUF_SIZE);
    if (!record_buf) {
        ESP_LOGE(TAG, "Failed to realloc recording buffer! (largest=%u)", (unsigned)largest);
        // 初回失敗時のみ record_buf 付近の TLSF ブロック状態を調べる (WDT 対策で軽量版)
        static bool s_scanned = false;
        if (!s_scanned && s_orig_record_buf) {
            s_scanned = true;
            // TLSF block header: [prev_phys_block(4B)][size_with_flags(4B)] の直後がユーザーデータ
            // block_start_offset = 8 → P-4 に size_with_flags, bit0=FREE, bit1=PREV_FREE
            uint32_t *sz_ptr = (uint32_t *)((char *)s_orig_record_buf - 4);
            uint32_t sz_flags = *sz_ptr;
            int is_free = (sz_flags & 1);
            uint32_t blk_size = sz_flags & ~3u;
            ESP_LOGE(TAG, "TLSF block at record_buf %p: size=%u, free=%d",
                     s_orig_record_buf, (unsigned)blk_size, is_free);
            // ブロックの最初の 32 バイトを出力 (どの構造体か特定するため)
            uint32_t *d = (uint32_t *)s_orig_record_buf;
            ESP_LOGE(TAG, "  data[0..7]: %08"PRIx32" %08"PRIx32" %08"PRIx32" %08"PRIx32
                     " %08"PRIx32" %08"PRIx32" %08"PRIx32" %08"PRIx32,
                     d[0],d[1],d[2],d[3],d[4],d[5],d[6],d[7]);
            // RECORD_BUF_SIZE 先 (free block の末尾付近) のブロックも調べる
            char *next_candidate = (char *)s_orig_record_buf + RECORD_BUF_SIZE + 4; // next block user data
            uint32_t *sz2 = (uint32_t *)(next_candidate - 4);
            uint32_t sz2_flags = *sz2;
            int is_free2 = (sz2_flags & 1);
            uint32_t blk2_size = sz2_flags & ~3u;
            ESP_LOGE(TAG, "TLSF block at +RECORD_BUF_SIZE+4=%p: size=%u, free=%d",
                     next_candidate, (unsigned)blk2_size, is_free2);
            uint32_t *d2 = (uint32_t *)next_candidate;
            ESP_LOGE(TAG, "  data[0..7]: %08"PRIx32" %08"PRIx32" %08"PRIx32" %08"PRIx32
                     " %08"PRIx32" %08"PRIx32" %08"PRIx32" %08"PRIx32,
                     d2[0],d2[1],d2[2],d2[3],d2[4],d2[5],d2[6],d2[7]);
        }
        return false;
    }
    memset(record_buf, 0, RECORD_BUF_SIZE);
    ESP_LOGI(TAG, "Recording buffer reallocated at %p", record_buf);
    return true;
}

void audio_record_start(void)
{
    if (!record_buf) {
        ESP_LOGW(TAG, "Record buf not available, reallocating...");
        if (!audio_realloc_recording_buffer()) {
            ESP_LOGE(TAG, "Cannot start recording: buffer unavailable");
            return;
        }
    }
    record_pos = 0;
    s_downsample_counter = 0;
    recording = true;
}

void audio_record_stop(void)
{
    recording = false;
    if (s_pcm_cb && s_stream_pos > 0) {
        s_pcm_cb(s_stream_chunk, s_stream_pos);
        s_stream_pos = 0;
    }
}
bool audio_is_recording(void) { return recording; }
const int16_t *audio_get_recording(size_t *out_samples) { *out_samples = record_pos; return record_buf; }

void audio_send_recording_serial(void)
{
    if (record_pos == 0) return;
    size_t pcm_bytes = record_pos * 2;
    uint8_t header[16];
    header[0] = 0xAA; header[1] = 0x55; header[2] = 0xAA; header[3] = 0x55;
    uint32_t len = (uint32_t)pcm_bytes;
    memcpy(&header[4], &len, 4);
    uint32_t sr = MIC_SAMPLE_RATE;
    memcpy(&header[8], &sr, 4);
    uint16_t bits = 16, ch = 1;
    memcpy(&header[12], &bits, 2);
    memcpy(&header[14], &ch, 2);

    fwrite(header, 1, 16, stdout);
    fflush(stdout);

    const uint8_t *data = (const uint8_t *)record_buf;
    size_t sent = 0;
    while (sent < pcm_bytes) {
        size_t chunk = pcm_bytes - sent;
        if (chunk > 512) chunk = 512;
        fwrite(data + sent, 1, chunk, stdout);
        fflush(stdout);
        sent += chunk;
        vTaskDelay(1);
    }
    uint8_t end[4] = {0x55, 0xAA, 0x55, 0xAA};
    fwrite(end, 1, 4, stdout);
    fflush(stdout);
}



// ── スピーカー再生 ──

// ソフトウェア音量 (0-100%)
static int s_volume_pct = 70;

void audio_set_volume(int pct)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    s_volume_pct = pct;
}

int audio_get_volume(void) { return s_volume_pct; }

// アンプ有効化直後のポップを防ぐフェードインカウンタ (240サンプル = 5ms @48kHz)
static int s_fade_in_remaining = 0;

void audio_spk_play(const int16_t *samples, size_t count)
{
    if (!tx_handle) return;

    static int16_t stereo_vol_buf[2048];
    size_t chunk = count;
    if (chunk > 1024) chunk = 1024;

    for (size_t i = 0; i < chunk; i++) {
        int32_t vol = s_volume_pct;
        if (s_fade_in_remaining > 0) {
            // 線形フェードイン: 0% → s_volume_pct% を 240 サンプルかけて適用
            vol = s_volume_pct * (240 - s_fade_in_remaining) / 240;
            s_fade_in_remaining--;
        }
        int16_t scaled = (int16_t)((int32_t)samples[i] * vol / 100);
        stereo_vol_buf[i * 2]     = scaled;
        stereo_vol_buf[i * 2 + 1] = scaled;
    }

    size_t bytes_to_write = chunk * 2 * sizeof(int16_t);
    size_t offset = 0;
    const uint8_t *p = (const uint8_t *)stereo_vol_buf;
    int retries = 0;
    while (offset < bytes_to_write && retries < 20) {
        size_t bytes_written = 0;
        esp_err_t err = i2s_channel_write(tx_handle, p + offset, bytes_to_write - offset, &bytes_written, pdMS_TO_TICKS(200));
        if (bytes_written > 0) {
            offset += bytes_written;
        }
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "i2s_channel_write err=%s written=%u/%u", esp_err_to_name(err), (unsigned)bytes_written, (unsigned)(bytes_to_write - offset));
            retries++;
        } else if (bytes_written == 0) {
            retries++;
            vTaskDelay(1);
        }
    }
}

void audio_spk_clear(void)
{
    if (!tx_handle) return;
    // DMA = 8 desc × 512 frames = 4096 stereo frames (85ms at 48kHz)
    // 3072 フレームの無音を追加して DMA 内の残音声を押し出す。
    // 80ms 待機で 85ms の DMA を確実にドレイン。
    static int16_t silence[3072 * 2] = {0};
    size_t bytes_written = 0;
    i2s_channel_write(tx_handle, silence, sizeof(silence), &bytes_written, pdMS_TO_TICKS(200));
    vTaskDelay(pdMS_TO_TICKS(80));
}

void audio_spk_enable(bool enable)
{
    if (enable) {
        s_fade_in_remaining = 240;  // 次の再生開始時に 5ms フェードイン適用
        // アンプが内部リセットされると音量レジスタ(0x0C)がデフォルト(0=無音)に戻るため
        // 有効化のたびに音量を再設定してからパワーオンする
        aw88298_write_reg(0x0C, 0x0064);
        aw88298_write_reg(0x04, 0x4040);
        vTaskDelay(pdMS_TO_TICKS(10));
    } else {
        s_fade_in_remaining = 0;
        aw88298_write_reg(0x04, 0x4000);
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

// ── PCからシリアル経由で音声を受信して再生するループ ──
// プロトコル: START_MARKER(4byte: 0x55 0xAA 0x55 0xAA) + LEN(4byte) + PCM_DATA

void audio_play_receive_loop(void)
{
    // すでにコンソール用に初期化されているので、ドライバを少し調整するか
    // または単純に getchar() をノンブロッキングで処理する
    ESP_LOGI(TAG, "Audio receiver task started. Monitoring stdin...");

    uint8_t marker[4] = {0x55, 0xAA, 0x55, 0xAA};
    uint8_t m_idx = 0;

    while (1) {
        // マーカー検出
        int c = getchar();
        if (c == EOF) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        if ((uint8_t)c == marker[m_idx]) {
            m_idx++;
            if (m_idx == 4) {
                // マーカー検出完了！次はデータ長 (4バイト)
                m_idx = 0;
                uint32_t pcm_bytes = 0;
                uint8_t *len_ptr = (uint8_t *)&pcm_bytes;
                for (int i = 0; i < 4; i++) {
                    while ((c = getchar()) == EOF) { vTaskDelay(1); }
                    len_ptr[i] = (uint8_t)c;
                }

                ESP_LOGI(TAG, "Incoming audio playback: %d bytes", (int)pcm_bytes);

                // 音声データを受信しながら順次スピーカーに書き込む (ストリーミング再生)
                uint8_t chunk_buf[512];
                size_t received = 0;
                while (received < pcm_bytes) {
                    size_t to_read = pcm_bytes - received;
                    if (to_read > sizeof(chunk_buf)) to_read = sizeof(chunk_buf);

                    for (size_t i = 0; i < to_read; i++) {
                        while ((c = getchar()) == EOF) { vTaskDelay(1); }
                        chunk_buf[i] = (uint8_t)c;
                    }
                    received += to_read;

                    // 再生 (int16_t サンプルとして書き込み)
                    audio_spk_play((const int16_t *)chunk_buf, to_read / 2);
                }
                ESP_LOGI(TAG, "Playback complete");
            }
        } else {
            m_idx = 0;
        }
    }
}
