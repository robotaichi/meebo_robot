// gemini.c — ミーボローカルサーバー連携 (STT + LLM + TTS 一体型エンドポイント)
#include "gemini.h"
#include "meebo_config.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "audio.h"
#include "display.h"
#include <string.h>
#include <math.h>

static const char *TAG = "miibo";

extern volatile bool    g_speaking;
extern volatile int64_t g_speaking_start_ms;
extern volatile int     g_mouth_open_pct;
extern char             g_response_text[];    // main.c — スクロール表示用
extern float            g_audio_duration_sec; // main.c — スクロール速度計算用

// ── TTS 再生ヘルパー ──
static void tts_play_chunk(const int16_t *samples, size_t count)
{
    audio_spk_play(samples, count);
    int32_t sum = 0;
    for (size_t i = 0; i < count; i++) { int32_t v = samples[i]; sum += (v * v) >> 10; }
    int rms = (int)sqrtf((float)sum / (count ? count : 1));
    int open_pct = (rms * 100) / 400;
    if (open_pct > 100) open_pct = 100;
    g_mouth_open_pct = open_pct;
}

// WAVヘッダー生成 (16kHz モノラル 16bit PCM)
static void make_wav_header(uint8_t *h, uint32_t pcm_bytes)
{
    memcpy(h,      "RIFF", 4);
    uint32_t sz = 36 + pcm_bytes; memcpy(h +  4, &sz, 4);
    memcpy(h + 8,  "WAVE", 4);
    memcpy(h + 12, "fmt ", 4);
    uint32_t sub1 = 16;   memcpy(h + 16, &sub1, 4);
    uint16_t fmt  = 1;    memcpy(h + 20, &fmt,  2);
    uint16_t ch   = 1;    memcpy(h + 22, &ch,   2);
    uint32_t sr   = RECORD_SAMPLE_RATE; memcpy(h + 24, &sr, 4);
    uint32_t br   = RECORD_SAMPLE_RATE * 2; memcpy(h + 28, &br, 4);
    uint16_t ba   = 2;    memcpy(h + 32, &ba,   2);
    uint16_t bps  = 16;   memcpy(h + 34, &bps,  2);
    memcpy(h + 36, "data", 4);
    memcpy(h + 40, &pcm_bytes, 4);
}

// 安全な HTTP 書き込み (EAGAIN/部分送信を自動リトライ)
static int safe_write(esp_http_client_handle_t c, const void *buf, int len)
{
    int done = 0, retry = 0;
    while (done < len) {
        int w = esp_http_client_write(c, (const char *)buf + done, len - done);
        if (w < 0) {
            int e = esp_http_client_get_errno(c);
            if ((e == EAGAIN || e == EWOULDBLOCK || e == 11) && retry < 500) {
                vTaskDelay(pdMS_TO_TICKS(10)); retry++; continue;
            }
            return -1;
        }
        done += w; retry = 0;
    }
    return done;
}

// ── multipart/form-data 定数 ──
#define MP_BOUNDARY "MiiboBnd"
static const char MP_PART_HDR[] =
    "--" MP_BOUNDARY "\r\n"
    "Content-Disposition: form-data; name=\"audio\"; filename=\"audio.wav\"\r\n"
    "Content-Type: audio/wav\r\n"
    "\r\n";
static const char MP_PART_END[] = "\r\n--" MP_BOUNDARY "--\r\n";


esp_err_t miibo_chat(spi_device_handle_t spi,
                     const int16_t *samples, size_t count,
                     char *out_response, size_t max_len)
{
    if (!samples || count == 0) return ESP_ERR_INVALID_ARG;
    if (out_response) out_response[0] = '\0';

    ESP_LOGI(TAG, "miibo_chat: %d samples (%.1fs)", (int)count, (float)count / 16000.0f);

    uint32_t pcm_bytes = count * 2;
    uint8_t  wav_hdr[44];
    make_wav_header(wav_hdr, pcm_bytes);

    size_t part_hdr_len = strlen(MP_PART_HDR);
    size_t part_end_len = strlen(MP_PART_END);
    uint32_t content_len = part_hdr_len + 44 + pcm_bytes + part_end_len;

    esp_http_client_config_t cfg = {
        .url            = MIIBO_SERVER_URL,
        .method         = HTTP_METHOD_POST,
        .timeout_ms     = 30000,
        .buffer_size    = 2048,   // ストリーミング用: 2KB/TCP受信、ヒープ+1KBのみ
        .buffer_size_tx = 1024,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) { ESP_LOGE(TAG, "init failed"); return ESP_FAIL; }

    esp_http_client_set_header(client, "Content-Type",
                               "multipart/form-data; boundary=" MP_BOUNDARY);
    char cl_str[20];
    snprintf(cl_str, sizeof(cl_str), "%u", (unsigned)content_len);
    esp_http_client_set_header(client, "Content-Length", cl_str);

    ESP_LOGI(TAG, "Connecting to %s ...", MIIBO_SERVER_URL);
    esp_err_t err = esp_http_client_open(client, content_len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "open failed: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return err;
    }

    // ── リクエスト送信 (8192バイト単位、vTaskDelay なし) ──
    safe_write(client, MP_PART_HDR, part_hdr_len);
    safe_write(client, wav_hdr, 44);
    {
        const uint8_t *pcm = (const uint8_t *)samples;
        uint32_t rem = pcm_bytes;
        while (rem > 0) {
            uint32_t c = rem < 8192 ? rem : 8192;
            safe_write(client, pcm, c);
            pcm += c;
            rem -= c;
        }
    }
    safe_write(client, MP_PART_END, part_end_len);

    ESP_LOGI(TAG, "Payload sent (%u bytes). Waiting for response...", (unsigned)content_len);

    // ── レスポンスヘッダー取得 ──
    err = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    ESP_LOGI(TAG, "HTTP status: %d", status);

    if (err < 0 || status != 200) {
        ESP_LOGE(TAG, "Request failed: err=%s status=%d", esp_err_to_name(err), status);
        if (out_response) snprintf(out_response, max_len, "サーバーエラー %d", status);
        esp_http_client_cleanup(client);
        return ESP_FAIL;
    }

    audio_spk_enable(false);

    // ── バイナリプレフィックス: [2B LE テキスト長][テキスト][WAVバイト列] ──
    {
        uint8_t len_buf[2] = {0, 0};
        int n = 0;
        while (n < 2) {
            int r = esp_http_client_read(client, (char *)len_buf + n, 2 - n);
            if (r <= 0) break;
            n += r;
        }
        uint16_t text_len = (uint16_t)(len_buf[0] | (len_buf[1] << 8));
        ESP_LOGI(TAG, "Response text_len=%u", (unsigned)text_len);

        if (text_len > 0 && text_len < 128) {
            char text_buf[128] = {0};
            int tr = 0;
            while (tr < (int)text_len) {
                int r = esp_http_client_read(client, text_buf + tr, text_len - tr);
                if (r <= 0) break;
                tr += r;
            }
            text_buf[text_len] = '\0';
            if (out_response) {
                strncpy(out_response, text_buf, max_len - 1);
                out_response[max_len - 1] = '\0';
            }
            strncpy(g_response_text, text_buf, 511);
            g_response_text[511] = '\0';
            ESP_LOGI(TAG, "Response text: %s", text_buf);
        } else if (text_len >= 128) {
            char skip[128];
            int remaining = text_len;
            while (remaining > 0) {
                int r = esp_http_client_read(client, skip,
                    remaining < (int)sizeof(skip) ? remaining : (int)sizeof(skip));
                if (r <= 0) break;
                remaining -= r;
            }
        }
    }

    // ── WAV ヘッダー解析 (256バイト読んで data チャンクを探す) ──
    static uint8_t hdr_buf[256];
    int hdr_len = esp_http_client_read(client, (char *)hdr_buf, sizeof(hdr_buf));
    if (hdr_len < 44) {
        ESP_LOGE(TAG, "Short WAV header: %d bytes", hdr_len);
        esp_http_client_cleanup(client);
        return ESP_FAIL;
    }

    size_t   data_pos  = 0;
    uint32_t data_size = 0;
    for (size_t i = 0; i + 7 < (size_t)hdr_len; i++) {
        if (memcmp(hdr_buf + i, "data", 4) == 0) {
            data_size = (uint32_t)(hdr_buf[i+4] | (hdr_buf[i+5]<<8) | (hdr_buf[i+6]<<16) | (hdr_buf[i+7]<<24));
            data_pos  = i + 8;
            break;
        }
    }
    if (data_pos == 0) {
        ESP_LOGE(TAG, "WAV data chunk not found");
        esp_http_client_cleanup(client);
        return ESP_FAIL;
    }

    uint16_t num_ch  = hdr_buf[22] | (hdr_buf[23] << 8);
    if (num_ch < 1) num_ch = 1;
    if (num_ch > 2) num_ch = 2;
    uint32_t wav_sr  = hdr_buf[24] | (hdr_buf[25]<<8) | (hdr_buf[26]<<16) | (hdr_buf[27]<<24);
    uint32_t upsample = (wav_sr > 0 && wav_sr < 48000) ? (48000u / wav_sr) : 1u;
    if (upsample < 1) upsample = 1;
    if (upsample > 4) upsample = 4;
    size_t frame_sz = num_ch * 2;

    g_audio_duration_sec = (wav_sr > 0 && num_ch > 0 && data_size > 0)
        ? (float)data_size / (float)(wav_sr * (uint32_t)num_ch * 2u)
        : 2.0f;

    ESP_LOGI(TAG, "WAV SR=%u ch=%u up=%u data_pos=%u dur=%.2fs",
             (unsigned)wav_sr, (unsigned)num_ch, (unsigned)upsample,
             (unsigned)data_pos, g_audio_duration_sec);

    // ── WAV 一括ダウンロード → 再生 (Wi-Fi/I2S 干渉なし) ──
    // TTS サーバーが outputSamplingRate=16000 で出力するので
    //   20文字×~5500bytes≈110KB < 144KB (RECORD_BUF_SIZE) → ぶつ切りなし
    // TCP受信と I2S 再生を同時に行わないため途切れも発生しない
    {
        uint8_t      *wav_buf  = (uint8_t *)samples; // record_buf を WAV バッファとして再利用
        const size_t  buf_size = RECORD_BUF_SIZE;
        size_t        total    = 0;

        // hdr_buf から data チャンク先頭部分をコピー
        const uint8_t *src = hdr_buf + data_pos;
        size_t src_n = (hdr_len > (int)data_pos) ? ((size_t)hdr_len - data_pos) : 0;
        if (src_n > buf_size) src_n = buf_size;
        if (src_n > 0) { memcpy(wav_buf, src, src_n); total = src_n; }

        // 残りを一括ダウンロード (TCP受信中は I2S 停止)
        while (total < buf_size) {
            int n = esp_http_client_read(client, (char *)wav_buf + total,
                                         (int)(buf_size - total));
            if (n <= 0) break;
            total += (size_t)n;
        }
        esp_http_client_cleanup(client);
        ESP_LOGI(TAG, "WAV download: %u bytes / data_size=%u (free=%u)",
                 (unsigned)total, (unsigned)data_size, (unsigned)esp_get_free_heap_size());

        // ── 再生 ──
        audio_spk_enable(true);
        g_speaking          = true;
        g_speaking_start_ms = esp_timer_get_time() / 1000;

        {
            const uint8_t *p   = wav_buf;
            size_t         rem = total;
            int16_t        pbuf[1024];
            size_t         out_n = 0;
            uint32_t       total_frames = 0;
            uint32_t       max_frames   = (data_size > 0)
                                         ? (uint32_t)(data_size / frame_sz)
                                         : 0xFFFFFFFFu;

            while (rem >= frame_sz && total_frames < max_frames) {
                int16_t s = (int16_t)((p[1] << 8) | p[0]);
                p += frame_sz;
                rem -= frame_sz;
                total_frames++;
                for (uint32_t u = 0; u < upsample; u++) {
                    pbuf[out_n++] = s;
                    if (out_n == 1024) { tts_play_chunk(pbuf, 1024); out_n = 0; }
                }
            }
            if (out_n > 0) tts_play_chunk(pbuf, out_n);
            ESP_LOGI(TAG, "WAV play done: %u frames (max=%u)", (unsigned)total_frames, (unsigned)max_frames);
        }
    }

    vTaskDelay(pdMS_TO_TICKS(80));
    display_draw_mouth_open(spi, 0);
    g_speaking = false;
    audio_spk_clear();
    audio_spk_enable(false);

    ESP_LOGI(TAG, "miibo_chat done. free=%u", (unsigned)esp_get_free_heap_size());
    return ESP_OK;
}
