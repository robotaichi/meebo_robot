// realtime.c — WebSocket 双方向リアルタイム音声会話 & カメラ顔認識クライアント
#include "realtime.h"
#include "meebo_config.h"
#include "audio.h"
#include "camera.h"
#include "wifi.h"
#include "esp_websocket_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include <string.h>
#include <stdlib.h>
#include <math.h>

static const char *TAG = "realtime";

// パケット種別 (server/main.py と完全一致)
#define PKT_AUDIO_UP      0x01
#define PKT_CAMERA_FRAME  0x02
#define PKT_CAMERA_REG    0x03
#define PKT_AUDIO_DOWN    0x10

// ── main.c の表情アニメーション連携用グローバル変数 ──
extern volatile bool    g_speaking;
extern volatile int64_t g_speaking_start_ms;
extern volatile int     g_mouth_open_pct;

// ── PSRAM リングバッファ実装 (ロック保護) ──
typedef struct {
    uint8_t *buf;
    size_t   cap;
    size_t   rd;
    size_t   wr;
    size_t   len;
    SemaphoreHandle_t mux;
} byte_ring_t;

static bool ring_init(byte_ring_t *r, size_t cap)
{
    r->buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!r->buf) r->buf = malloc(cap);
    if (!r->buf) return false;
    r->cap = cap;
    r->rd = r->wr = r->len = 0;
    r->mux = xSemaphoreCreateMutex();
    return r->mux != NULL;
}

static void ring_clear(byte_ring_t *r)
{
    if (!r->mux) return;
    xSemaphoreTake(r->mux, portMAX_DELAY);
    r->rd = r->wr = r->len = 0;
    xSemaphoreGive(r->mux);
}

static size_t ring_len(byte_ring_t *r)
{
    if (!r->mux) return 0;
    xSemaphoreTake(r->mux, portMAX_DELAY);
    size_t n = r->len;
    xSemaphoreGive(r->mux);
    return n;
}

static size_t ring_write(byte_ring_t *r, const uint8_t *data, size_t n)
{
    if (!r->mux || !data || n == 0) return 0;
    xSemaphoreTake(r->mux, portMAX_DELAY);
    size_t free_sp = r->cap - r->len;
    if (n > free_sp) n = free_sp;
    size_t first = r->cap - r->wr;
    if (first > n) first = n;
    memcpy(r->buf + r->wr, data, first);
    if (n > first) {
        memcpy(r->buf, data + first, n - first);
    }
    r->wr = (r->wr + n) % r->cap;
    r->len += n;
    xSemaphoreGive(r->mux);
    return n;
}

static size_t ring_read(byte_ring_t *r, uint8_t *out, size_t n)
{
    if (!r->mux || !out || n == 0) return 0;
    xSemaphoreTake(r->mux, portMAX_DELAY);
    if (n > r->len) n = r->len;
    size_t first = r->cap - r->rd;
    if (first > n) first = n;
    memcpy(out, r->buf + r->rd, first);
    if (n > first) {
        memcpy(out + first, r->buf, n - first);
    }
    r->rd = (r->rd + n) % r->cap;
    r->len -= n;
    xSemaphoreGive(r->mux);
    return n;
}

// ── 状態変数 ──
static esp_websocket_client_handle_t s_ws = NULL;
static SemaphoreHandle_t s_ws_tx_mux = NULL;
static volatile bool     s_ws_connected = false;
static volatile bool     s_started = false;

// 下りスピーカー再生用リング (384KB = 8秒 @ 24kHz PCM16)
static byte_ring_t       s_spk_ring;
static volatile bool     s_stream_active = false;
static volatile bool     s_stream_eos = false;
static volatile bool     s_stream_abort = false;
static volatile int      s_stream_sample_rate = 24000;
static volatile int64_t  s_last_speak_end_ms = 0;

// 上りマイク送信用リング (128KB = 4秒 @ 16kHz PCM16)
static byte_ring_t       s_up_ring;
static volatile bool     s_up_speech_end_pending = false;

// カメラ送信制御
static volatile bool     s_cam_enabled = false;
static volatile bool     s_face_reg_req = false;

// メインループ通知用イベントキュー
static QueueHandle_t     s_ev_queue = NULL;

// 受信フレーム断片再結合用バッファ
static char              s_json_rx_buf[2048];
static uint8_t           s_rx_bin_type = 0;
static uint8_t           s_rx_odd_byte = 0;
static bool              s_rx_has_odd = false;
static uint32_t          s_rx_audio_bytes = 0;

static void push_event(rt_event_type_t type, const char *text, bool happy)
{
    if (!s_ev_queue) return;
    rt_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = type;
    ev.happy = happy;
    if (text) {
        strncpy(ev.text, text, sizeof(ev.text) - 1);
    }
    if (xQueueSend(s_ev_queue, &ev, 0) != pdTRUE) {
        // キュー満杯時は最古を破棄して最新を入れる
        rt_event_t dummy;
        xQueueReceive(s_ev_queue, &dummy, 0);
        xQueueSend(s_ev_queue, &ev, 0);
    }
}

static bool ws_send_text_safe(const char *json_str)
{
    if (!s_ws || !s_ws_connected || !s_ws_tx_mux) return false;
    bool ok = false;
    if (xSemaphoreTake(s_ws_tx_mux, pdMS_TO_TICKS(200)) == pdTRUE) {
        if (esp_websocket_client_is_connected(s_ws)) {
            int sent = esp_websocket_client_send_text(s_ws, json_str, (int)strlen(json_str), pdMS_TO_TICKS(300));
            ok = (sent >= 0);
        }
        xSemaphoreGive(s_ws_tx_mux);
    }
    return ok;
}

static bool ws_send_bin_safe(uint8_t pkt_type, const uint8_t *payload, size_t len)
{
    if (!s_ws || !s_ws_connected || !s_ws_tx_mux) return false;
    uint8_t *frame = heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!frame) frame = malloc(len + 1);
    if (!frame) return false;
    frame[0] = pkt_type;
    if (len > 0 && payload) memcpy(frame + 1, payload, len);

    bool ok = false;
    if (xSemaphoreTake(s_ws_tx_mux, pdMS_TO_TICKS(500)) == pdTRUE) {
        if (esp_websocket_client_is_connected(s_ws)) {
            int sent = esp_websocket_client_send_bin(s_ws, (const char *)frame, (int)(len + 1), pdMS_TO_TICKS(1000));
            ok = (sent >= 0);
        }
        xSemaphoreGive(s_ws_tx_mux);
    }
    free(frame);
    return ok;
}

// ── サーバーからの JSON メッセージ処理 ──
static void handle_server_json(const char *json_str)
{
    cJSON *root = cJSON_Parse(json_str);
    if (!root) return;

    cJSON *type_obj = cJSON_GetObjectItem(root, "type");
    if (!type_obj || !cJSON_IsString(type_obj)) {
        cJSON_Delete(root);
        return;
    }
    const char *t = type_obj->valuestring;

    if (strcmp(t, "welcome") == 0) {
        ESP_LOGI(TAG, "Server welcome: %s", json_str);
    } else if (strcmp(t, "status") == 0) {
        cJSON *st = cJSON_GetObjectItem(root, "state");
        cJSON *tx = cJSON_GetObjectItem(root, "text");
        const char *st_s = (st && cJSON_IsString(st)) ? st->valuestring : "";
        const char *tx_s = (tx && cJSON_IsString(tx)) ? tx->valuestring : "";
        if (strcmp(st_s, "thinking") == 0) {
            push_event(RT_EVENT_THINKING, tx_s, false);
        } else if (strcmp(st_s, "idle") == 0) {
            push_event(RT_EVENT_IDLE, "", false);
        }
    } else if (strcmp(t, "speech_start") == 0) {
        cJSON *tx = cJSON_GetObjectItem(root, "text");
        cJSON *em = cJSON_GetObjectItem(root, "emotion");
        cJSON *sr = cJSON_GetObjectItem(root, "sample_rate");
        const char *tx_s = (tx && cJSON_IsString(tx)) ? tx->valuestring : "";
        bool happy = (em && cJSON_IsString(em) && strcmp(em->valuestring, "happy") == 0);
        int rate = (sr && cJSON_IsNumber(sr) && sr->valueint > 0) ? sr->valueint : 24000;
        s_stream_sample_rate = rate;
        ESP_LOGI(TAG, "speech_start: %s (happy=%d sr=%d)", tx_s, happy, rate);

        // 再生ストリーム準備
        s_stream_abort = false;
        s_stream_eos = false;
        s_rx_has_odd = false;
        s_rx_audio_bytes = 0;
        ring_clear(&s_spk_ring);
        s_stream_active = true;
        push_event(RT_EVENT_SPEECH_START, tx_s, happy);
    } else if (strcmp(t, "speech_text") == 0) {
        cJSON *tx = cJSON_GetObjectItem(root, "text");
        if (tx && cJSON_IsString(tx)) {
            push_event(RT_EVENT_SPEECH_TEXT, tx->valuestring, false);
        }
    } else if (strcmp(t, "speech_end") == 0) {
        ESP_LOGI(TAG, "speech_end received (total_rx=%uB, queued=%uB)",
                 (unsigned)s_rx_audio_bytes, (unsigned)ring_len(&s_spk_ring));
        s_stream_eos = true;
    } else if (strcmp(t, "error") == 0) {
        cJSON *msg = cJSON_GetObjectItem(root, "message");
        const char *ms = (msg && cJSON_IsString(msg)) ? msg->valuestring : "サーバーエラー";
        push_event(RT_EVENT_ERROR, ms, false);
    }

    cJSON_Delete(root);
}

// ── WebSocket イベントハンドラ ──
static void ws_event_handler(void *arg, esp_event_base_t base, int32_t event_id, void *event_data)
{
    esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;
    switch (event_id) {
        case WEBSOCKET_EVENT_CONNECTED:
            ESP_LOGI(TAG, "WebSocket connected to ws://%s:%d%s", MEEBO_SERVER_HOST, MEEBO_SERVER_PORT, MEEBO_WS_PATH);
            s_ws_connected = true;
            break;

        case WEBSOCKET_EVENT_DISCONNECTED:
            ESP_LOGW(TAG, "WebSocket disconnected");
            s_ws_connected = false;
            s_stream_eos = true;
            break;

        case WEBSOCKET_EVENT_DATA:
            if (data->op_code == 0x01) {
                // テキスト (JSON)
                size_t off = (size_t)data->payload_offset;
                size_t len = (size_t)data->data_len;
                if (off + len < sizeof(s_json_rx_buf)) {
                    memcpy(s_json_rx_buf + off, data->data_ptr, len);
                    if (off + len >= (size_t)data->payload_len) {
                        s_json_rx_buf[off + len] = '\0';
                        handle_server_json(s_json_rx_buf);
                    }
                }
            } else if (data->op_code == 0x02 || data->op_code == 0x00) {
                // バイナリ (0x10 + PCM16) — TCP 分割時の継続パケット (op_code=0x00 / payload_offset>0) も確実に結合
                const uint8_t *p = (const uint8_t *)data->data_ptr;
                size_t len = (size_t)data->data_len;
                if (data->op_code == 0x02 && data->payload_offset == 0 && len >= 1) {
                    s_rx_bin_type = p[0];
                    p += 1;
                    len -= 1;
                }
                if (s_rx_bin_type == PKT_AUDIO_DOWN && len > 0 && !s_stream_abort) {
                    // 16bit サンプル境界を絶対に崩さない (奇数バイトキャリー処理)
                    if (s_rx_has_odd) {
                        uint8_t pair[2] = { s_rx_odd_byte, p[0] };
                        ring_write(&s_spk_ring, pair, 2);
                        s_rx_audio_bytes += 2;
                        s_rx_has_odd = false;
                        p += 1;
                        len -= 1;
                    }
                    size_t even_len = len & ~1u;
                    if (even_len > 0) {
                        ring_write(&s_spk_ring, p, even_len);
                        s_rx_audio_bytes += (uint32_t)even_len;
                    }
                    if (len & 1u) {
                        s_rx_odd_byte = p[even_len];
                        s_rx_has_odd = true;
                    }
                }
            }
            break;

        case WEBSOCKET_EVENT_ERROR:
            ESP_LOGW(TAG, "WebSocket error event");
            break;

        default:
            break;
    }
}

// ── スピーカー低遅延ストリーミング再生タスク (Core 1, prio 6) ──
static void realtime_spk_task(void *pv)
{
    static uint8_t  in_bytes[1024];    // 最大 512 サンプル (24kHz -> 2x = 1024 @ 48kHz)
    static int16_t  up_buf[1024];
    int16_t prev_sample = 0;
    bool spk_on = false;
    uint32_t played_in_bytes = 0;
    int64_t  play_t0_ms = 0;

    while (1) {
        if (s_stream_abort) {
            ring_clear(&s_spk_ring);
            if (spk_on) {
                audio_spk_clear();
                audio_spk_enable(false);
                spk_on = false;
            }
            g_speaking = false;
            g_mouth_open_pct = 0;
            s_stream_active = false;
            s_stream_eos = false;
            s_stream_abort = false;
            s_last_speak_end_ms = esp_timer_get_time() / 1000;
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        if (!s_stream_active) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        int sr = s_stream_sample_rate;
        int upsample = (sr == 24000) ? 2 : (sr == 16000) ? 3 : 1;
        size_t prebuf_bytes = (sr == 24000) ? 8192 : 4096; // ~170ms @ 24kHz (アンダーラン完全防止)

        size_t avail = ring_len(&s_spk_ring);
        if (!spk_on) {
            if (avail >= prebuf_bytes || (s_stream_eos && avail >= 2)) {
                audio_spk_enable(true);
                spk_on = true;
                prev_sample = 0;
                played_in_bytes = 0;
                play_t0_ms = esp_timer_get_time() / 1000;
                g_speaking = true;
                g_speaking_start_ms = play_t0_ms;
            } else if (s_stream_eos && avail < 2) {
                s_stream_active = false;
                s_stream_eos = false;
                g_speaking = false;
                g_mouth_open_pct = 0;
                s_last_speak_end_ms = esp_timer_get_time() / 1000;
            } else {
                vTaskDelay(pdMS_TO_TICKS(5));
            }
            continue;
        }

        if (avail >= 2) {
            size_t max_in_samples = 1024 / (size_t)upsample;
            size_t max_in_bytes = max_in_samples * 2;
            if (max_in_bytes > sizeof(in_bytes)) max_in_bytes = sizeof(in_bytes);
            size_t to_read = avail > max_in_bytes ? max_in_bytes : avail;
            to_read &= ~1u;
            size_t got = ring_read(&s_spk_ring, in_bytes, to_read);
            played_in_bytes += (uint32_t)got;
            size_t n_in = got / 2;
            const int16_t *src = (const int16_t *)in_bytes;

            // 高音質線形補間アップサンプリング (24kHz->48kHz: 2x, 16kHz->48kHz: 3x) + RMS 口パク計算
            size_t out_n = 0;
            int64_t sum_sq = 0;
            if (upsample == 2) {
                for (size_t i = 0; i < n_in; i++) {
                    int16_t cur = src[i];
                    up_buf[out_n++] = (int16_t)(((int32_t)prev_sample + (int32_t)cur) >> 1);
                    up_buf[out_n++] = cur;
                    prev_sample = cur;
                    sum_sq += (int64_t)cur * (int64_t)cur;
                }
            } else if (upsample == 3) {
                for (size_t i = 0; i < n_in; i++) {
                    int16_t cur = src[i];
                    int32_t d = (int32_t)cur - (int32_t)prev_sample;
                    up_buf[out_n++] = (int16_t)(prev_sample + d / 3);
                    up_buf[out_n++] = (int16_t)(prev_sample + (d * 2) / 3);
                    up_buf[out_n++] = cur;
                    prev_sample = cur;
                    sum_sq += (int64_t)cur * (int64_t)cur;
                }
            } else {
                for (size_t i = 0; i < n_in; i++) {
                    int16_t cur = src[i];
                    up_buf[out_n++] = cur;
                    sum_sq += (int64_t)cur * (int64_t)cur;
                }
            }
            if (out_n > 0) {
                audio_spk_play(up_buf, out_n);
                float rms = sqrtf((float)sum_sq / (float)(n_in ? n_in : 1));
                int open_pct = (int)(rms / 38.0f);
                if (open_pct < 0) open_pct = 0;
                if (open_pct > 100) open_pct = 100;
                g_mouth_open_pct = open_pct;
            }
        } else if (s_stream_eos) {
            audio_spk_clear();
            audio_spk_enable(false);
            spk_on = false;
            g_speaking = false;
            g_mouth_open_pct = 0;
            s_stream_active = false;
            s_stream_eos = false;
            s_last_speak_end_ms = esp_timer_get_time() / 1000;
            float bps = (float)(sr * 2);
            ESP_LOGI(TAG, "Streaming playback finished: played=%uB (%.2fs @ %dHz) in %lldms",
                     (unsigned)played_in_bytes,
                     bps > 0 ? (float)played_in_bytes / bps : 0.0f,
                     sr,
                     (long long)(s_last_speak_end_ms - play_t0_ms));
        } else {
            vTaskDelay(pdMS_TO_TICKS(5));
        }
    }
}

// ── 上り音声送信タスク (Core 0, prio 4) ──
static void realtime_tx_task(void *pv)
{
    static uint8_t tx_buf[2048];
    while (1) {
        size_t avail = ring_len(&s_up_ring);
        if (avail > 0 && s_ws_connected) {
            size_t n = avail > sizeof(tx_buf) ? sizeof(tx_buf) : avail;
            n &= ~1u;
            if (n > 0) {
                size_t got = ring_read(&s_up_ring, tx_buf, n);
                if (got > 0) {
                    ws_send_bin_safe(PKT_AUDIO_UP, tx_buf, got);
                }
            }
            continue;
        }
        if (s_up_speech_end_pending) {
            s_up_speech_end_pending = false;
            ws_send_text_safe("{\"type\":\"speech_end\"}");
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

// ── カメラ顔認識・顔登録タスク (Core 0, prio 2) ──
static void realtime_cam_task(void *pv)
{
    int64_t last_sent_ms = 0;
    while (1) {
        if (!camera_module_is_ready() || !s_ws_connected) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }

        // 即時顔登録リクエストを最優先処理
        if (s_face_reg_req) {
            s_face_reg_req = false;
            uint8_t *jpg = NULL;
            size_t jpg_len = 0;
            if (camera_capture_jpeg(&jpg, &jpg_len, 80) == ESP_OK) {
                ESP_LOGI(TAG, "Sending face registration JPEG (%u bytes)", (unsigned)jpg_len);
                ws_send_bin_safe(PKT_CAMERA_REG, jpg, jpg_len);
                free(jpg);
            }
            vTaskDelay(pdMS_TO_TICKS(300));
            continue;
        }

        int64_t now_ms = esp_timer_get_time() / 1000;
        if (s_cam_enabled && !g_speaking && (now_ms - last_sent_ms) >= FACE_CHECK_INTERVAL_MS) {
            last_sent_ms = now_ms;
            uint8_t *jpg = NULL;
            size_t jpg_len = 0;
            if (camera_capture_jpeg(&jpg, &jpg_len, 72) == ESP_OK) {
                ws_send_bin_safe(PKT_CAMERA_FRAME, jpg, jpg_len);
                free(jpg);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

// ── 公開 API ──

esp_err_t realtime_start(void)
{
    if (s_started) return ESP_OK;

    if (!ring_init(&s_spk_ring, 384 * 1024)) {
        ESP_LOGE(TAG, "Failed to alloc speaker ring buffer");
        return ESP_ERR_NO_MEM;
    }
    if (!ring_init(&s_up_ring, 128 * 1024)) {
        ESP_LOGE(TAG, "Failed to alloc uplink ring buffer");
        return ESP_ERR_NO_MEM;
    }
    s_ws_tx_mux = xSemaphoreCreateMutex();
    s_ev_queue = xQueueCreate(16, sizeof(rt_event_t));

    static char ws_uri[160];
    snprintf(ws_uri, sizeof(ws_uri), "ws://%s:%d%s",
             MEEBO_SERVER_HOST, MEEBO_SERVER_PORT, MEEBO_WS_PATH);

    esp_websocket_client_config_t ws_cfg = {
        .uri = ws_uri,
        .buffer_size = 4096,
        .reconnect_timeout_ms = 3000,
        .network_timeout_ms = 5000,
        .ping_interval_sec = 15,
        .pingpong_timeout_sec = 30,
        .task_stack = 6144,
        .task_prio = 5,
    };

    s_ws = esp_websocket_client_init(&ws_cfg);
    if (!s_ws) {
        ESP_LOGE(TAG, "esp_websocket_client_init failed");
        return ESP_FAIL;
    }
    esp_websocket_register_events(s_ws, WEBSOCKET_EVENT_ANY, ws_event_handler, NULL);
    esp_err_t err = esp_websocket_client_start(s_ws);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_websocket_client_start failed: %s", esp_err_to_name(err));
        return err;
    }

    xTaskCreatePinnedToCore(realtime_spk_task, "rt_spk_task", 4096, NULL, 6, NULL, 1);
    xTaskCreatePinnedToCore(realtime_tx_task,  "rt_tx_task",  4096, NULL, 4, NULL, 0);
    xTaskCreatePinnedToCore(realtime_cam_task, "rt_cam_task", 6144, NULL, 2, NULL, 0);

    s_started = true;
    ESP_LOGI(TAG, "Realtime engine started: %s", ws_uri);
    return ESP_OK;
}

bool realtime_is_connected(void)
{
    return s_ws_connected;
}

void realtime_speech_start(const char *trigger, const int16_t *preroll, size_t preroll_samples)
{
    if (!s_ws_connected) return;
    // 再生中なら即停止 (バージイン)
    if (s_stream_active || g_speaking) {
        s_stream_abort = true;
    }
    ring_clear(&s_up_ring);
    s_up_speech_end_pending = false;

    char msg[64];
    snprintf(msg, sizeof(msg), "{\"type\":\"speech_start\",\"trigger\":\"%s\"}", trigger ? trigger : "vad");
    ws_send_text_safe(msg);

    if (preroll && preroll_samples > 0) {
        ring_write(&s_up_ring, (const uint8_t *)preroll, preroll_samples * sizeof(int16_t));
    }
}

void realtime_feed_pcm(const int16_t *samples, size_t count)
{
    if (!s_ws_connected || !samples || count == 0) return;
    ring_write(&s_up_ring, (const uint8_t *)samples, count * sizeof(int16_t));
}

void realtime_speech_end(void)
{
    if (!s_ws_connected) return;
    s_up_speech_end_pending = true;
}

void realtime_barge_in(void)
{
    s_stream_abort = true;
    ring_clear(&s_up_ring);
    s_up_speech_end_pending = false;
    ws_send_text_safe("{\"type\":\"barge_in\"}");
}

void realtime_set_camera_enabled(bool enabled)
{
    s_cam_enabled = enabled;
}

void realtime_request_face_register(void)
{
    s_face_reg_req = true;
}

bool realtime_poll_event(rt_event_t *out_ev)
{
    if (!s_ev_queue || !out_ev) return false;
    return xQueueReceive(s_ev_queue, out_ev, 0) == pdTRUE;
}

bool realtime_is_speaking(void)
{
    return g_speaking || s_stream_active;
}

int64_t realtime_last_speak_end_ms(void)
{
    return s_last_speak_end_ms;
}
