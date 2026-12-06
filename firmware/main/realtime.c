// realtime.c — WebSocket 双方向リアルタイム音声会話 & カメラ顔認識クライアント
// 自宅 LAN (ws://) と お出かけ先 Cloudflare Tunnel (wss://) を自動切替
#include "realtime.h"
#include "meebo_config.h"
#include "audio.h"
#include "board.h"
#include "display.h"
#include "camera.h"
#include "settings.h"
#include "wifi.h"
#include "scheduler_edge.h"
#include "esp_websocket_client.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <sys/time.h>

static const char *TAG = "realtime";

// パケット種別 (server/main.py と完全一致)
#define PKT_AUDIO_UP      0x01
#define PKT_CAMERA_FRAME  0x02
#define PKT_CAMERA_REG    0x03
#define PKT_AUDIO_STREAM  0x04
#define PKT_CAMERA_SNAP   0x05
#define PKT_AUDIO_DOWN    0x10

// リアルタイム顔認識 / ゲーム高速カメラ送信間隔 (ms)
#define FACE_CHECK_INTERVAL_LAN_RT_MS  350   // 通常LAN: ~3 FPS リアルタイム顔認識
#define GAME_VISION_INTERVAL_MS        110   // じゃんけん/あっち向いてホイ中: ~9 FPS 高速ストリーム!
#define FACE_CHECK_INTERVAL_REMOTE_MS  2500  // 外出WSS: 帯域節約しつつ応答維持

// NVS 保存キー (自宅 LAN 接続時に最新のお出かけ/クラウド WSS URL を自動同期)
#define NVS_NET_NS        "meebo_net"
#define NVS_KEY_REMOTE    "remote_ws"
#define NVS_KEY_CLOUD     "cloud_ws"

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
static volatile bool     s_using_remote = false;
static volatile bool     s_using_cloud  = false;
static volatile bool     s_force_remote = false;
static volatile bool     s_reconnect_req = false;
static volatile bool     s_started = false;

static char              s_lan_ws_url[160] = "";
static char              s_remote_ws_url[256] = "";
static char              s_cloud_ws_url[256] = "";
static char              s_active_url[256] = "";

// 下りスピーカー再生用リング (1.5MB PSRAM = 32.7秒 @ 24kHz PCM16: 長い歌でも絶対に音飛び・早口化しない)
static byte_ring_t       s_spk_ring;
static volatile bool     s_stream_active = false;
static volatile bool     s_stream_eos = false;
static volatile bool     s_stream_abort = false;
static volatile int      s_stream_sample_rate = 24000;
static volatile uint32_t s_played_audio_ms = 0;
static volatile int64_t  s_last_speak_end_ms = 0;

// 上りマイク送信用リング (128KB = 4秒 @ 16kHz PCM16)
static byte_ring_t       s_up_ring;
static byte_ring_t       s_stream_up_ring; // Silero VAD 常時自動聞き取り用 (64KB)
static volatile bool     s_up_speech_end_pending = false;

// カメラ送信制御 & バッテリー省電力フラグ
static volatile bool     s_cam_enabled = false;
static volatile bool     s_cam_fast_mode = false;
static volatile bool     s_cam_snap_req = false;
static volatile bool     s_face_reg_req = false;
static volatile bool     s_on_battery = false;
static volatile int64_t  s_cam_last_capture_ms = 0;
static volatile bool     s_cam_capturing_now = false;
static volatile int64_t  s_cam_snap_flash_until_ms = 0;

// メインループ通知用イベントキュー
static QueueHandle_t     s_ev_queue = NULL;

// 受信フレーム断片再結合用バッファ
static char              s_json_rx_buf[2048];
static uint8_t           s_rx_bin_type = 0;
static uint8_t           s_rx_odd_byte = 0;
static bool              s_rx_has_odd = false;
static uint32_t          s_rx_audio_bytes = 0;

// ── NVS ヘルパー (お出かけ WSS URL 永続保存) ──
static void nvs_load_remote_url(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NET_NS, NVS_READWRITE, &h) == ESP_OK) {
        size_t sz = sizeof(s_remote_ws_url);
        if (nvs_get_str(h, NVS_KEY_REMOTE, s_remote_ws_url, &sz) == ESP_OK && s_remote_ws_url[0]) {
            if (strstr(s_remote_ws_url, "api.trycloudflare.com") != NULL) {
                ESP_LOGW(TAG, "Clearing invalid cached URL (api.trycloudflare.com) from NVS");
                s_remote_ws_url[0] = '\0';
                nvs_erase_key(h, NVS_KEY_REMOTE);
                nvs_commit(h);
            } else {
                ESP_LOGI(TAG, "Loaded remote WSS URL from NVS (len=%u)", (unsigned)strlen(s_remote_ws_url));
            }
        }
        sz = sizeof(s_cloud_ws_url);
        if (nvs_get_str(h, NVS_KEY_CLOUD, s_cloud_ws_url, &sz) == ESP_OK && s_cloud_ws_url[0]) {
            ESP_LOGI(TAG, "Loaded cloud WSS URL from NVS (len=%u)", (unsigned)strlen(s_cloud_ws_url));
        }
        nvs_close(h);
    }
#ifdef MEEBO_REMOTE_WS_URL
    if (s_remote_ws_url[0] == '\0' && MEEBO_REMOTE_WS_URL[0] != '\0') {
        strncpy(s_remote_ws_url, MEEBO_REMOTE_WS_URL, sizeof(s_remote_ws_url) - 1);
    }
#endif
#ifdef MEEBO_CLOUD_WS_URL
    if (s_cloud_ws_url[0] == '\0' && MEEBO_CLOUD_WS_URL[0] != '\0') {
        strncpy(s_cloud_ws_url, MEEBO_CLOUD_WS_URL, sizeof(s_cloud_ws_url) - 1);
    }
#endif
}

static void nvs_save_cloud_url(const char *url)
{
    if (!url || strncmp(url, "wss://", 6) != 0) return;
    if (strcmp(s_cloud_ws_url, url) == 0) return;

    strncpy(s_cloud_ws_url, url, sizeof(s_cloud_ws_url) - 1);
    s_cloud_ws_url[sizeof(s_cloud_ws_url) - 1] = '\0';

    nvs_handle_t h;
    if (nvs_open(NVS_NET_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, NVS_KEY_CLOUD, s_cloud_ws_url);
        nvs_commit(h);
        nvs_close(h);
        ESP_LOGI(TAG, "Synced & saved 24/7 Cloud WSS URL to NVS!");
    }
}

static void nvs_save_remote_url(const char *url)
{
    if (!url || strncmp(url, "wss://", 6) != 0) return;
    if (strcmp(s_remote_ws_url, url) == 0) return;

    strncpy(s_remote_ws_url, url, sizeof(s_remote_ws_url) - 1);
    s_remote_ws_url[sizeof(s_remote_ws_url) - 1] = '\0';

    nvs_handle_t h;
    if (nvs_open(NVS_NET_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, NVS_KEY_REMOTE, s_remote_ws_url);
        nvs_commit(h);
        nvs_close(h);
        ESP_LOGI(TAG, "Synced & saved new remote WSS URL to NVS!");
    }
}

static int parse_mood_str(const char *s)
{
    if (!s) return 0;
    if (strcmp(s, "happy") == 0)   return 1;
    if (strcmp(s, "sad") == 0)     return 2;
    if (strcmp(s, "angry") == 0)   return 3;
    if (strcmp(s, "whistle") == 0) return 4;
    return 0;
}

static int parse_scene_str(const char *s)
{
    if (!s) return 0;
    if (strcmp(s, "birthday") == 0)  return 1;
    if (strcmp(s, "christmas") == 0) return 2;
    if (strcmp(s, "tanabata") == 0)  return 3;
    if (strcmp(s, "night") == 0)     return 4;
    if (strcmp(s, "sunny") == 0)     return 5;
    if (strcmp(s, "rain") == 0)      return 6;
    if (strcmp(s, "typhoon") == 0)   return 7;
    if (strcmp(s, "celebrate") == 0) return 8;
    if (strcmp(s, "snow") == 0)         return 9;
    if (strcmp(s, "thunder") == 0)      return 10;
    if (strcmp(s, "light_rain") == 0)   return 11;
    if (strcmp(s, "heavy_rain") == 0)   return 12;
    if (strcmp(s, "sunny_cloudy") == 0) return 13;
    if (strcmp(s, "cloudy") == 0)       return 14;
    if (strncmp(s, "eating", 6) == 0) {
        int fid = 1; // デフォルトはミーボの本物のごはん「電気⚡」
        if      (strcmp(s, "eating_onigiri") == 0)  fid = 0;
        else if (strcmp(s, "eating_electric") == 0) fid = 1;
        else if (strcmp(s, "eating_burger") == 0)   fid = 2;
        else if (strcmp(s, "eating_cake") == 0)     fid = 3;
        else if (strcmp(s, "eating_sushi") == 0)    fid = 4;
        else if (strcmp(s, "eating_ramen") == 0)    fid = 5;
        else if (strcmp(s, "eating_donut") == 0)    fid = 6;
        else if (strcmp(s, "eating_pizza") == 0)    fid = 7;
        else if (strcmp(s, "eating_curry") == 0)    fid = 8;
        else if (strcmp(s, "eating_apple") == 0)    fid = 9;
        display_set_eating_food(fid);
        return 15;
    }
    return 0;
}

static void push_event_ex(rt_event_type_t type, const char *text, bool happy, int mood, int scene, int duration_ms, int audio_duration_ms)
{
    if (!s_ev_queue) return;
    rt_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = type;
    ev.happy = happy;
    ev.is_blue = false;
    ev.mood = mood;
    ev.scene = scene;
    ev.duration_ms = duration_ms;
    ev.audio_duration_ms = audio_duration_ms;
    if (text) {
        strncpy(ev.text, text, sizeof(ev.text) - 1);
    }
    if (xQueueSend(s_ev_queue, &ev, 0) != pdTRUE) {
        rt_event_t dummy;
        xQueueReceive(s_ev_queue, &dummy, 0);
        xQueueSend(s_ev_queue, &ev, 0);
    }
}

static void push_event_status(rt_event_type_t type, const char *text, bool is_blue)
{
    if (!s_ev_queue) return;
    rt_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = type;
    ev.is_blue = is_blue;
    ev.mood = -1;
    ev.scene = -1;
    if (text) {
        strncpy(ev.text, text, sizeof(ev.text) - 1);
    }
    if (xQueueSend(s_ev_queue, &ev, 0) != pdTRUE) {
        rt_event_t dummy;
        xQueueReceive(s_ev_queue, &dummy, 0);
        xQueueSend(s_ev_queue, &ev, 0);
    }
}

static void push_event(rt_event_type_t type, const char *text, bool happy)
{
    push_event_ex(type, text, happy, -1, -1, 0, 0);
}

static bool ws_send_text_safe(const char *json_str)
{
    if (!s_ws || !s_ws_connected || !s_ws_tx_mux) return false;
    bool ok = false;
    if (xSemaphoreTake(s_ws_tx_mux, pdMS_TO_TICKS(300)) == pdTRUE) {
        if (s_ws && esp_websocket_client_is_connected(s_ws)) {
            int sent = esp_websocket_client_send_text(s_ws, json_str, (int)strlen(json_str), pdMS_TO_TICKS(500));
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
        if (s_ws && esp_websocket_client_is_connected(s_ws)) {
            int sent = esp_websocket_client_send_bin(s_ws, (const char *)frame, (int)(len + 1), pdMS_TO_TICKS(1500));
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
        cJSON *via = cJSON_GetObjectItem(root, "via");
        ESP_LOGI(TAG, "Server welcome via %s", (via && cJSON_IsString(via)) ? via->valuestring : "?");
        // 自宅サーバーから最新のお出かけ/クラウド用 WSS URL が送られてきたら NVS に自動同期
        cJSON *rurl = cJSON_GetObjectItem(root, "remote_ws_url");
        if (rurl && cJSON_IsString(rurl) && rurl->valuestring[0]) {
            nvs_save_remote_url(rurl->valuestring);
        }
        cJSON *curl = cJSON_GetObjectItem(root, "cloud_ws_url");
        if (curl && cJSON_IsString(curl) && curl->valuestring[0]) {
            nvs_save_cloud_url(curl->valuestring);
        }
        // サーバーの正確な UNIX 時刻で即座に本体時計を同期 (SNTP 待ちゼロ!)
        cJSON *uts = cJSON_GetObjectItem(root, "unix_ts");
        if (uts && cJSON_IsNumber(uts) && uts->valuedouble > 1700000000.0) {
            struct timeval tv = { .tv_sec = (time_t)uts->valuedouble, .tv_usec = 0 };
            settimeofday(&tv, NULL);
            ESP_LOGI(TAG, "Synced system clock from server welcome (ts=%lld)", (long long)tv.tv_sec);
        }
    } else if (strcmp(t, "status") == 0) {
        cJSON *st = cJSON_GetObjectItem(root, "state");
        cJSON *tx = cJSON_GetObjectItem(root, "text");
        cJSON *pt = cJSON_GetObjectItem(root, "partial");
        cJSON *tr = cJSON_GetObjectItem(root, "is_transcript");
        const char *st_s = (st && cJSON_IsString(st)) ? st->valuestring : "";
        const char *tx_s = (tx && cJSON_IsString(tx)) ? tx->valuestring : "";
        bool is_blue = ((pt && cJSON_IsTrue(pt)) || (tr && cJSON_IsTrue(tr)));
        if (strcmp(st_s, "listening") == 0) {
            push_event_status(RT_EVENT_LISTENING, tx_s[0] ? tx_s : "きいてるよ...", is_blue);
        } else if (strcmp(st_s, "thinking") == 0) {
            cJSON *sr = cJSON_GetObjectItem(root, "sample_rate");
            if (sr && cJSON_IsNumber(sr) && sr->valueint > 0) {
                // 思考中ボイス（「うーん、ちょっと考えてるよ！」等）をノーマル顔に戻さずそのまま再生!
                s_stream_sample_rate = sr->valueint;
                s_played_audio_ms = 0;
                s_stream_abort = false;
                s_stream_eos = false;
                s_rx_has_odd = false;
                s_rx_audio_bytes = 0;
                ring_clear(&s_spk_ring);
                s_stream_active = true;
            }
            push_event_status(RT_EVENT_THINKING, tx_s, is_blue);
        } else if (strcmp(st_s, "idle") == 0) {
            push_event(RT_EVENT_IDLE, "", false);
        }
    } else if (strcmp(t, "web_search") == 0) {
        cJSON *tx = cJSON_GetObjectItem(root, "text");
        cJSON *sr = cJSON_GetObjectItem(root, "sample_rate");
        const char *tx_s = (tx && cJSON_IsString(tx)) ? tx->valuestring : "ネットで検索中...";
        int rate = (sr && cJSON_IsNumber(sr) && sr->valueint > 0) ? sr->valueint : 24000;
        s_stream_sample_rate = rate;
        s_played_audio_ms = 0;
        s_stream_abort = false;
        s_stream_eos = false;
        s_rx_has_odd = false;
        s_rx_audio_bytes = 0;
        ring_clear(&s_spk_ring);
        s_stream_active = true;
        ESP_LOGI(TAG, "web_search started: %s (sr=%d)", tx_s, rate);
        push_event(RT_EVENT_WEB_SEARCH, tx_s, false);
    } else if (strcmp(t, "web_search_audio_end") == 0) {
        s_stream_eos = true;
    } else if (strcmp(t, "speech_start") == 0) {
        cJSON *tx = cJSON_GetObjectItem(root, "text");
        cJSON *em = cJSON_GetObjectItem(root, "emotion");
        cJSON *md = cJSON_GetObjectItem(root, "mood");
        cJSON *sc = cJSON_GetObjectItem(root, "scene");
        cJSON *sr = cJSON_GetObjectItem(root, "sample_rate");
        cJSON *du = cJSON_GetObjectItem(root, "duration_ms");
        const char *tx_s = (tx && cJSON_IsString(tx)) ? tx->valuestring : "";
        bool happy = (em && cJSON_IsString(em) && strcmp(em->valuestring, "happy") == 0);
        int mood_v = (md && cJSON_IsString(md)) ? parse_mood_str(md->valuestring) : (happy ? 1 : -1);
        int scene_v = (sc && cJSON_IsString(sc)) ? parse_scene_str(sc->valuestring) : -1;
        int rate = (sr && cJSON_IsNumber(sr) && sr->valueint > 0) ? sr->valueint : 24000;
        int audio_dur_ms = (du && cJSON_IsNumber(du) && du->valueint > 0) ? du->valueint : 0;
        s_stream_sample_rate = rate;
        s_played_audio_ms = 0;
        ESP_LOGI(TAG, "speech_start: %s (happy=%d mood=%d scene=%d sr=%d dur=%dms)",
                 tx_s, happy, mood_v, scene_v, rate, audio_dur_ms);

        s_stream_abort = false;
        s_stream_eos = false;
        s_rx_has_odd = false;
        s_rx_audio_bytes = 0;
        ring_clear(&s_spk_ring);
        s_stream_active = true;
        push_event_ex(RT_EVENT_SPEECH_START, tx_s, happy, mood_v, scene_v, 13000, audio_dur_ms);
    } else if (strcmp(t, "expression") == 0) {
        cJSON *md = cJSON_GetObjectItem(root, "mood");
        cJSON *sc = cJSON_GetObjectItem(root, "scene");
        cJSON *du = cJSON_GetObjectItem(root, "duration_ms");
        int mood_v = (md && cJSON_IsString(md)) ? parse_mood_str(md->valuestring) : -1;
        int scene_v = (sc && cJSON_IsString(sc)) ? parse_scene_str(sc->valuestring) : -1;
        int dur = (du && cJSON_IsNumber(du) && du->valueint > 0) ? du->valueint : 12000;
        ESP_LOGI(TAG, "expression: mood=%d scene=%d dur=%d", mood_v, scene_v, dur);
        push_event_ex(RT_EVENT_EXPRESSION, "", false, mood_v, scene_v, dur, 0);
    } else if (strcmp(t, "sleep") == 0) {
        cJSON *sl = cJSON_GetObjectItem(root, "sleeping");
        bool is_sl = (sl && cJSON_IsBool(sl) && cJSON_IsTrue(sl));
        ESP_LOGI(TAG, "Server sleep command -> %d", is_sl);
        push_event(RT_EVENT_SLEEP, "", is_sl);
    } else if (strcmp(t, "janken_ui") == 0) {
        cJSON *act  = cJSON_GetObjectItem(root, "active");
        cJSON *mh   = cJSON_GetObjectItem(root, "meebo_hand");
        cJSON *res  = cJSON_GetObjectItem(root, "result");
        cJSON *um   = cJSON_GetObjectItem(root, "ui_mode");
        cJSON *role = cJSON_GetObjectItem(root, "acchi_role");
        bool is_act = (act && cJSON_IsBool(act) && cJSON_IsTrue(act));
        int hand_v = 0;
        if (mh && cJSON_IsString(mh)) {
            if (strcmp(mh->valuestring, "rock") == 0)          hand_v = 1;
            else if (strcmp(mh->valuestring, "scissors") == 0) hand_v = 2;
            else if (strcmp(mh->valuestring, "paper") == 0)    hand_v = 3;
            else if (strcmp(mh->valuestring, "up") == 0)       hand_v = 4;
            else if (strcmp(mh->valuestring, "down") == 0)     hand_v = 5;
            else if (strcmp(mh->valuestring, "left") == 0)     hand_v = 6;
            else if (strcmp(mh->valuestring, "right") == 0)    hand_v = 7;
        }
        int res_v = 0;
        if (res && cJSON_IsString(res)) {
            if (strcmp(res->valuestring, "user_win") == 0)       res_v = 1;
            else if (strcmp(res->valuestring, "meebo_win") == 0) res_v = 2;
            else if (strcmp(res->valuestring, "draw") == 0 ||
                     strcmp(res->valuestring, "miss") == 0)      res_v = 3;
        }
        int ui_mode = 0;
        if (um && cJSON_IsString(um)) {
            if (strcmp(um->valuestring, "acchi") == 0)           ui_mode = 1;
            else if (strcmp(um->valuestring, "cam_janken") == 0) ui_mode = 2;
            else if (strcmp(um->valuestring, "cam_point") == 0)  ui_mode = 3;
            else if (strcmp(um->valuestring, "cam_head") == 0)   ui_mode = 4;
        }
        int role_v = 0;
        if (role && cJSON_IsString(role)) {
            if (strcmp(role->valuestring, "face") == 0)       role_v = 1;
            else if (strcmp(role->valuestring, "point") == 0) role_v = 2;
        }
        ESP_LOGI(TAG, "Server janken_ui -> active=%d mode=%d hand=%d role=%d res=%d",
                 is_act, ui_mode, hand_v, role_v, res_v);
        push_event_ex(RT_EVENT_JANKEN_UI, "", is_act, hand_v, res_v, ui_mode, role_v);
    } else if (strcmp(t, "camera_mode") == 0) {
        cJSON *md = cJSON_GetObjectItem(root, "mode");
        bool fast = (md && cJSON_IsString(md) && strcmp(md->valuestring, "fast") == 0);
        s_cam_fast_mode = fast;
        ESP_LOGI(TAG, "Server camera_mode -> %s", fast ? "FAST (~9fps)" : "IDLE (~3fps)");
    } else if (strcmp(t, "camera_snap") == 0) {
        s_cam_snap_req = true;
        ESP_LOGI(TAG, "Server camera_snap requested");
    } else if (strcmp(t, "servo_cmd") == 0) {
        cJSON *ac = cJSON_GetObjectItem(root, "action");
        cJSON *dp = cJSON_GetObjectItem(root, "dp");
        cJSON *dt = cJSON_GetObjectItem(root, "dt");
        cJSON *ms = cJSON_GetObjectItem(root, "ms");
        int act_v = 0;
        if (ac && cJSON_IsString(ac)) {
            const char *s = ac->valuestring;
            if      (strcmp(s, "up") == 0)          act_v = 1;
            else if (strcmp(s, "down") == 0)        act_v = 2;
            else if (strcmp(s, "left") == 0)        act_v = 3;
            else if (strcmp(s, "right") == 0)       act_v = 4;
            else if (strcmp(s, "look_around") == 0) act_v = 5;
            else if (strcmp(s, "nod") == 0)         act_v = 6;
            else if (strcmp(s, "shake") == 0)       act_v = 7;
            else if (strcmp(s, "track") == 0)       act_v = 8;
        }
        int dp_v = (dp && cJSON_IsNumber(dp)) ? dp->valueint : 0;
        int dt_v = (dt && cJSON_IsNumber(dt)) ? dt->valueint : 0;
        int ms_v = (ms && cJSON_IsNumber(ms)) ? ms->valueint : 340;
        if (act_v != 8) {
            ESP_LOGI(TAG, "Server servo_cmd -> act=%d dp=%d dt=%d ms=%d", act_v, dp_v, dt_v, ms_v);
        }
        push_event_ex(RT_EVENT_SERVO, "", false, act_v, dp_v, dt_v, ms_v);
    } else if (strcmp(t, "face_reg_ui") == 0) {
        cJSON *act = cJSON_GetObjectItem(root, "active");
        cJSON *fok = cJSON_GetObjectItem(root, "face_ok");
        cJSON *tx  = cJSON_GetObjectItem(root, "text");
        bool is_act = (act && cJSON_IsBool(act) && cJSON_IsTrue(act));
        bool is_ok  = (fok && cJSON_IsBool(fok) && cJSON_IsTrue(fok));
        const char *ht = (tx && cJSON_IsString(tx)) ? tx->valuestring : "";
        ESP_LOGI(TAG, "Server face_reg_ui -> active=%d face_ok=%d text=%s", is_act, is_ok, ht);
        push_event_ex(RT_EVENT_FACE_REG_UI, ht, is_act, is_ok ? 1 : 0, 0, 0, 0);
    } else if (strcmp(t, "speech_text") == 0) {
        cJSON *tx = cJSON_GetObjectItem(root, "text");
        cJSON *du = cJSON_GetObjectItem(root, "duration_ms");
        int audio_dur_ms = (du && cJSON_IsNumber(du) && du->valueint > 0) ? du->valueint : 0;
        if (tx && cJSON_IsString(tx)) {
            push_event_ex(RT_EVENT_SPEECH_TEXT, tx->valuestring, false, -1, -1, 0, audio_dur_ms);
        }
    } else if (strcmp(t, "speech_end") == 0) {
        ESP_LOGI(TAG, "speech_end received (total_rx=%uB, queued=%uB)",
                 (unsigned)s_rx_audio_bytes, (unsigned)ring_len(&s_spk_ring));
        s_stream_eos = true;
    } else if (strcmp(t, "error") == 0) {
        cJSON *msg = cJSON_GetObjectItem(root, "message");
        const char *ms = (msg && cJSON_IsString(msg)) ? msg->valuestring : "サーバーエラー";
        push_event(RT_EVENT_ERROR, ms, false);
    } else if (strcmp(t, "schedule_sync") == 0) {
        cJSON *uts = cJSON_GetObjectItem(root, "unix_ts");
        if (uts && cJSON_IsNumber(uts) && uts->valuedouble > 1700000000.0) {
            struct timeval tv = { .tv_sec = (time_t)uts->valuedouble, .tv_usec = 0 };
            settimeofday(&tv, NULL);
        }
        scheduler_edge_apply_sync(root);
    } else if (strcmp(t, "schedule_ack") == 0) {
        cJSON *jid = cJSON_GetObjectItem(root, "id");
        if (jid && cJSON_IsNumber(jid)) {
            scheduler_edge_ack(jid->valueint);
        }
    }

    cJSON_Delete(root);
}

// ── WebSocket イベントハンドラ ──
static void ws_event_handler(void *arg, esp_event_base_t base, int32_t event_id, void *event_data)
{
    esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;
    switch (event_id) {
        case WEBSOCKET_EVENT_CONNECTED:
            ESP_LOGI(TAG, "WebSocket connected! mode=%s", s_using_remote ? "REMOTE(WSS)" : "LAN(WS)");
            s_ws_connected = true;
            break;

        case WEBSOCKET_EVENT_DISCONNECTED:
            ESP_LOGW(TAG, "WebSocket disconnected (mode=%s)", s_using_remote ? "REMOTE" : "LAN");
            s_ws_connected = false;
            s_cam_fast_mode = false;
            s_cam_snap_req = false;
            s_cam_last_capture_ms = 0;
            s_cam_capturing_now = false;
            s_cam_snap_flash_until_ms = 0;
            if (s_stream_active && !s_stream_eos) {
                s_stream_abort = true;
            }
            s_stream_eos = true;
            ring_clear(&s_up_ring);
            ring_clear(&s_stream_up_ring);
            s_up_speech_end_pending = false;
            break;

        case WEBSOCKET_EVENT_DATA:
            if (data->op_code == 0x01) {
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
                const uint8_t *p = (const uint8_t *)data->data_ptr;
                size_t len = (size_t)data->data_len;
                if (data->op_code == 0x02 && data->payload_offset == 0 && len >= 1) {
                    s_rx_bin_type = p[0];
                    p += 1;
                    len -= 1;
                }
                if (s_rx_bin_type == PKT_AUDIO_DOWN && len > 0 && !s_stream_abort) {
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
                        size_t wr = ring_write(&s_spk_ring, p, even_len);
                        if (wr < even_len) {
                            ESP_LOGW(TAG, "Speaker ring overflow! dropped=%uB", (unsigned)(even_len - wr));
                        }
                        s_rx_audio_bytes += (uint32_t)wr;
                    }
                    if (len & 1u) {
                        s_rx_odd_byte = p[even_len];
                        s_rx_has_odd = true;
                    }
                }
            }
            break;

        case WEBSOCKET_EVENT_ERROR:
            ESP_LOGW(TAG, "WebSocket error event (mode=%s)", s_using_remote ? "REMOTE" : "LAN");
            if (!s_ws || !esp_websocket_client_is_connected(s_ws)) {
                s_ws_connected = false;
                if (s_stream_active && !s_stream_eos) {
                    s_stream_abort = true;
                }
                s_stream_eos = true;
                ring_clear(&s_up_ring);
                ring_clear(&s_stream_up_ring);
                s_up_speech_end_pending = false;
            }
            break;

        default:
            break;
    }
}

// ── WebSocket クライアント安全再起動 (LAN <-> お出かけWSS <-> 24hクラウドWSS 切替用) ──
static void ws_recreate(const char *url, bool is_remote, bool is_cloud)
{
    if (s_ws_tx_mux) xSemaphoreTake(s_ws_tx_mux, portMAX_DELAY);
    esp_websocket_client_handle_t old = s_ws;
    s_ws = NULL;
    s_ws_connected = false;
    if (s_ws_tx_mux) xSemaphoreGive(s_ws_tx_mux);

    if (old) {
        esp_websocket_client_stop(old);
        esp_websocket_client_destroy(old);
    }

    strncpy(s_active_url, url, sizeof(s_active_url) - 1);
    s_active_url[sizeof(s_active_url) - 1] = '\0';
    s_using_remote = is_remote;
    s_using_cloud  = is_cloud;

    esp_websocket_client_config_t ws_cfg = {
        .uri = s_active_url,
        .buffer_size = 4096,
        .reconnect_timeout_ms = 3000,
        .network_timeout_ms = is_remote ? 10000 : 5000,
        .ping_interval_sec = 15,
        .pingpong_timeout_sec = 30,
        .task_stack = is_remote ? 8192 : 6144,
        .task_prio = 5,
        .crt_bundle_attach = is_remote ? esp_crt_bundle_attach : NULL,
    };

    ESP_LOGI(TAG, "Starting WebSocket (%s)...",
             is_cloud ? "24/7 CLOUD WSS" : (is_remote ? "REMOTE WSS" : "LAN WS"));
    esp_websocket_client_handle_t cli = esp_websocket_client_init(&ws_cfg);
    if (!cli) {
        ESP_LOGE(TAG, "esp_websocket_client_init failed");
        return;
    }
    esp_websocket_register_events(cli, WEBSOCKET_EVENT_ANY, ws_event_handler, NULL);

    if (s_ws_tx_mux) xSemaphoreTake(s_ws_tx_mux, portMAX_DELAY);
    s_ws = cli;
    if (s_ws_tx_mux) xSemaphoreGive(s_ws_tx_mux);

    esp_websocket_client_start(cli);
}

// ── 実機テレメトリ送信 (AXP2101 バッテリー / Wi-Fi SSID / RSSI / 音量など) ──
static void send_device_telemetry(void)
{
    if (!s_ws_connected) return;

    board_battery_t bat;
    board_read_battery(&bat);

    cJSON *root = cJSON_CreateObject();
    if (!root) return;

    cJSON_AddStringToObject(root, "type", "telemetry");
    cJSON_AddNumberToObject(root, "battery_pct", bat.valid ? bat.pct : -1);
    cJSON_AddNumberToObject(root, "battery_mv", bat.valid ? bat.voltage_mv : 0);
    cJSON_AddBoolToObject(root, "battery_present", bat.valid && bat.battery_present);
    cJSON_AddBoolToObject(root, "charging", bat.valid && bat.charging);
    cJSON_AddBoolToObject(root, "charge_done", bat.valid && bat.charge_done);
    cJSON_AddBoolToObject(root, "vbus", bat.valid && bat.vbus_present);
    cJSON_AddStringToObject(root, "ssid", wifi_get_ssid());
    cJSON_AddNumberToObject(root, "rssi", wifi_get_rssi());
    cJSON_AddStringToObject(root, "ip", wifi_get_ip());
    cJSON_AddStringToObject(root, "mode", s_using_remote ? "WSS" : "LAN");
    cJSON_AddNumberToObject(root, "volume", audio_get_volume());
    cJSON_AddBoolToObject(root, "handsfree", settings_get_handsfree());
    cJSON_AddBoolToObject(root, "sleeping", settings_get_sleep());
    cJSON_AddNumberToObject(root, "free_psram_kb",
                            (int)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));

    char *json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json_str) {
        ws_send_text_safe(json_str);
        free(json_str);
    }
}

// ── 接続先自動切替タスク (Core 0, prio 3) ──
// 自宅 Wi-Fi → 自宅LAN(GPU)優先、PC電源OFF時は6秒で24時間クラウドWSSへ自動切替！
// テザリング → お出かけWSS / クラウドWSS優先、未接続継続時は利用可能なルートを自動巡回
typedef enum { ROUTE_LAN = 0, ROUTE_REMOTE = 1, ROUTE_CLOUD = 2 } rt_route_t;

static void connect_route(rt_route_t r)
{
    if (r == ROUTE_CLOUD && s_cloud_ws_url[0]) {
        ws_recreate(s_cloud_ws_url, true, true);
    } else if (r == ROUTE_REMOTE && s_remote_ws_url[0]) {
        ws_recreate(s_remote_ws_url, true, false);
    } else {
        ws_recreate(s_lan_ws_url, false, false);
    }
}

static void realtime_conn_task(void *pv)
{
    char last_ssid[64] = "";
    int64_t disconnected_since_ms = 0;
    int64_t last_telemetry_ms = 0;
    bool was_ws_connected = false;
    rt_route_t cur_route = ROUTE_LAN;

    while (1) {
        if (!wifi_is_connected()) {
            was_ws_connected = false;
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        const char *cur_ssid = wifi_get_ssid();
        bool ssid_changed = (strcmp(cur_ssid, last_ssid) != 0);
        bool is_home_wifi = (strcmp(cur_ssid, WIFI_SSID_1) == 0);
        bool has_remote = (s_remote_ws_url[0] != '\0');
        bool has_cloud  = (s_cloud_ws_url[0] != '\0');

        if (ssid_changed || s_reconnect_req || s_ws == NULL) {
            strncpy(last_ssid, cur_ssid, sizeof(last_ssid) - 1);
            last_ssid[sizeof(last_ssid) - 1] = '\0';
            s_reconnect_req = false;
            was_ws_connected = false;

            if (s_force_remote || !is_home_wifi) {
                cur_route = has_remote ? ROUTE_REMOTE : (has_cloud ? ROUTE_CLOUD : ROUTE_LAN);
            } else {
                cur_route = ROUTE_LAN;
            }
            connect_route(cur_route);
            disconnected_since_ms = esp_timer_get_time() / 1000;
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        int64_t now_ms = esp_timer_get_time() / 1000;
        if (s_ws_connected) {
            disconnected_since_ms = 0;
            // オフライン中に CoreS3 単体発火したジョブがあればサーバーへ報告 (二重発火防止)
            int32_t off_id = 0;
            while (scheduler_edge_pop_offline_fired(&off_id)) {
                char ack_msg[64];
                snprintf(ack_msg, sizeof(ack_msg), "{\"type\":\"schedule_offline_fired\",\"id\":%d}", (int)off_id);
                ws_send_text_safe(ack_msg);
            }
            int64_t tel_interval_ms = s_on_battery ? 30000 : 10000;
            if (!was_ws_connected || (now_ms - last_telemetry_ms) >= tel_interval_ms) {
                send_device_telemetry();
                last_telemetry_ms = now_ms;
                was_ws_connected = true;
            }
        } else {
            was_ws_connected = false;
            if (disconnected_since_ms == 0) disconnected_since_ms = now_ms;
            // 6秒以上繋がらず、代替ルート(自宅LAN <-> 24hクラウドWSS <-> お出かけWSS)がある場合は自動切替
            if ((now_ms - disconnected_since_ms) >= 6000 && (has_remote || has_cloud)) {
                rt_route_t next = cur_route;
                if (s_force_remote) {
                    if (cur_route == ROUTE_REMOTE && has_cloud) next = ROUTE_CLOUD;
                    else if (cur_route == ROUTE_CLOUD && has_remote) next = ROUTE_REMOTE;
                } else {
                    // 自宅: LAN -> CLOUD -> REMOTE -> LAN (PC OFF 時に即クラウドへ!)
                    for (int step = 0; step < 3; step++) {
                        if (next == ROUTE_LAN) next = ROUTE_CLOUD;
                        else if (next == ROUTE_CLOUD) next = ROUTE_REMOTE;
                        else next = ROUTE_LAN;
                        if (next == ROUTE_LAN || (next == ROUTE_CLOUD && has_cloud) || (next == ROUTE_REMOTE && has_remote)) {
                            break;
                        }
                    }
                }
                if (next != cur_route) {
                    cur_route = next;
                    ESP_LOGW(TAG, "Connection timeout -> auto-switching route to %s",
                             cur_route == ROUTE_CLOUD ? "24/7 CLOUD WSS" :
                             (cur_route == ROUTE_REMOTE ? "REMOTE WSS" : "LAN WS"));
                    connect_route(cur_route);
                }
                disconnected_since_ms = now_ms;
            }
        }

        vTaskDelay(pdMS_TO_TICKS(500));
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
        int upsample = (sr == 24000) ? 2 : (sr == 16000) ? 3 : (sr == 12000) ? 4 : (sr == 9600) ? 5 : 1;
        // 外出先 (WSS) は携帯回線の揺らぎに備えて 256ms、LAN は 85ms プリバッファで曲頭のもたつきを解消
        size_t prebuf_bytes = (sr == 24000) ? (s_using_remote ? 12288 : 4096) : 3072;

        size_t avail = ring_len(&s_spk_ring);
        if (!spk_on) {
            if (avail >= prebuf_bytes || (s_stream_eos && avail >= 2)) {
                audio_spk_enable(true);
                spk_on = true;
                prev_sample = 0;
                played_in_bytes = 0;
                s_played_audio_ms = 0;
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
            if (sr > 0) {
                s_played_audio_ms = (uint32_t)(((uint64_t)played_in_bytes * 1000ULL) / (uint64_t)(sr * 2));
            }
            size_t n_in = got / 2;
            const int16_t *src = (const int16_t *)in_bytes;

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
            } else if (upsample == 4) {
                for (size_t i = 0; i < n_in; i++) {
                    int16_t cur = src[i];
                    up_buf[out_n++] = (int16_t)(((int32_t)prev_sample * 3 + (int32_t)cur) >> 2);
                    up_buf[out_n++] = (int16_t)(((int32_t)prev_sample + (int32_t)cur) >> 1);
                    up_buf[out_n++] = (int16_t)(((int32_t)prev_sample + (int32_t)cur * 3) >> 2);
                    up_buf[out_n++] = cur;
                    prev_sample = cur;
                    sum_sq += (int64_t)cur * (int64_t)cur;
                }
            } else if (upsample == 5) {
                for (size_t i = 0; i < n_in; i++) {
                    int16_t cur = src[i];
                    int32_t d = (int32_t)cur - (int32_t)prev_sample;
                    up_buf[out_n++] = (int16_t)((int32_t)prev_sample + d / 5);
                    up_buf[out_n++] = (int16_t)((int32_t)prev_sample + (d * 2) / 5);
                    up_buf[out_n++] = (int16_t)((int32_t)prev_sample + (d * 3) / 5);
                    up_buf[out_n++] = (int16_t)((int32_t)prev_sample + (d * 4) / 5);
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
            ESP_LOGI(TAG, "Streaming playback finished (%s): played=%uB (%.2fs @ %dHz) in %lldms",
                     s_using_remote ? "WSS" : "LAN",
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
    static uint8_t tx_buf[1024];
    while (1) {
        if (!s_ws_connected) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        size_t avail = ring_len(&s_up_ring);
        if (avail > 0) {
            size_t n = avail > sizeof(tx_buf) ? sizeof(tx_buf) : avail;
            n &= ~1u;
            if (n > 0) {
                size_t got = ring_read(&s_up_ring, tx_buf, n);
                if (got > 0) {
                    ws_send_bin_safe(PKT_AUDIO_UP, tx_buf, got);
                }
            }
            vTaskDelay(1);
            continue;
        }
        if (s_up_speech_end_pending) {
            s_up_speech_end_pending = false;
            ws_send_text_safe("{\"type\":\"speech_end\"}");
            vTaskDelay(1);
            continue;
        }
        size_t st_avail = ring_len(&s_stream_up_ring);
        if (st_avail >= 1024) {
            size_t got = ring_read(&s_stream_up_ring, tx_buf, 1024);
            if (got > 0) {
                ws_send_bin_safe(PKT_AUDIO_STREAM, tx_buf, got);
            }
            vTaskDelay(1);
            continue;
        }
        vTaskDelay(pdMS_TO_TICKS(s_on_battery ? 20 : 10));
    }
}

// ── カメラ顔認識・顔登録タスク (Core 0, prio 2) ──
static void realtime_cam_task(void *pv)
{
    int64_t last_sent_ms = 0;
    while (1) {
        if (!camera_module_is_ready() || !s_ws_connected) {
            vTaskDelay(pdMS_TO_TICKS(250));
            continue;
        }

        if (s_face_reg_req) {
            s_face_reg_req = false;
            uint8_t *jpg = NULL;
            size_t jpg_len = 0;
            s_cam_capturing_now = true;
            esp_err_t cap_err = camera_capture_jpeg(&jpg, &jpg_len, 80);
            s_cam_capturing_now = false;
            if (cap_err == ESP_OK) {
                int64_t cap_ms = esp_timer_get_time() / 1000;
                s_cam_last_capture_ms = cap_ms;
                s_cam_snap_flash_until_ms = cap_ms + 500;
                ESP_LOGI(TAG, "Sending face registration JPEG (%u bytes)", (unsigned)jpg_len);
                ws_send_bin_safe(PKT_CAMERA_REG, jpg, jpg_len);
                free(jpg);
            }
            vTaskDelay(pdMS_TO_TICKS(300));
            continue;
        }

        // 「これ何？」「今何が見える？」用の即時高画質スナップ要求 (発話・思考中でも最優先で即時撮影!)
        if (s_cam_snap_req) {
            s_cam_snap_req = false;
            uint8_t *jpg = NULL;
            size_t jpg_len = 0;
            s_cam_capturing_now = true;
            esp_err_t cap_err = camera_capture_jpeg_ex(&jpg, &jpg_len, 82, true);
            s_cam_capturing_now = false;
            if (cap_err == ESP_OK) {
                int64_t cap_ms = esp_timer_get_time() / 1000;
                s_cam_last_capture_ms = cap_ms;
                s_cam_snap_flash_until_ms = cap_ms + 500;
                ESP_LOGI(TAG, "Sending instant vision snap JPEG (%u bytes)", (unsigned)jpg_len);
                ws_send_bin_safe(PKT_CAMERA_SNAP, jpg, jpg_len);
                free(jpg);
            }
            vTaskDelay(pdMS_TO_TICKS(40));
            continue;
        }

        // 24時間クラウド接続時は顔認識なしのため定期カメラ送信を省略（電池＆外出ギガを大幅節約）
        if (s_using_cloud) {
            vTaskDelay(pdMS_TO_TICKS(300));
            continue;
        }

        int64_t now_ms = esp_timer_get_time() / 1000;
        bool fast = s_cam_fast_mode && !s_using_remote;
        int64_t interval_ms = fast ? GAME_VISION_INTERVAL_MS :
            (s_on_battery ? 5000 : (s_using_remote ? FACE_CHECK_INTERVAL_REMOTE_MS : FACE_CHECK_INTERVAL_LAN_RT_MS));
        if (s_cam_enabled && !g_speaking && (now_ms - last_sent_ms) >= interval_ms) {
            last_sent_ms = now_ms;
            uint8_t *jpg = NULL;
            size_t jpg_len = 0;
            uint8_t q = fast ? 66 : 72;
            bool drop_stale = !fast;
            s_cam_capturing_now = true;
            esp_err_t cap_err = camera_capture_jpeg_ex(&jpg, &jpg_len, q, drop_stale);
            s_cam_capturing_now = false;
            if (cap_err == ESP_OK) {
                s_cam_last_capture_ms = esp_timer_get_time() / 1000;
                ws_send_bin_safe(PKT_CAMERA_FRAME, jpg, jpg_len);
                free(jpg);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(fast ? 25 : (s_on_battery ? 200 : 40)));
    }
}

// ── 公開 API ──

esp_err_t realtime_start(void)
{
    if (s_started) return ESP_OK;

    if (!ring_init(&s_spk_ring, 1536 * 1024)) {
        ESP_LOGE(TAG, "Failed to alloc speaker ring buffer");
        return ESP_ERR_NO_MEM;
    }
    if (!ring_init(&s_up_ring, 128 * 1024)) {
        ESP_LOGE(TAG, "Failed to alloc uplink ring buffer");
        return ESP_ERR_NO_MEM;
    }
    if (!ring_init(&s_stream_up_ring, 64 * 1024)) {
        ESP_LOGE(TAG, "Failed to alloc stream uplink ring buffer");
        return ESP_ERR_NO_MEM;
    }
    s_ws_tx_mux = xSemaphoreCreateMutex();
    s_ev_queue = xQueueCreate(16, sizeof(rt_event_t));

    snprintf(s_lan_ws_url, sizeof(s_lan_ws_url), "ws://%s:%d%s",
             MEEBO_SERVER_HOST, MEEBO_SERVER_PORT, MEEBO_WS_PATH);
    nvs_load_remote_url();

    xTaskCreatePinnedToCore(realtime_spk_task,  "rt_spk_task",  4096, NULL, 6, NULL, 1);
    xTaskCreatePinnedToCore(realtime_tx_task,   "rt_tx_task",   4096, NULL, 4, NULL, 0);
    xTaskCreatePinnedToCore(realtime_conn_task, "rt_conn_task", 5120, NULL, 3, NULL, 0);
    xTaskCreatePinnedToCore(realtime_cam_task,  "rt_cam_task",  6144, NULL, 2, NULL, 0);

    s_started = true;
    ESP_LOGI(TAG, "Realtime engine started (LAN=%s, remote_saved=%d, cloud_saved=%d)",
             s_lan_ws_url, s_remote_ws_url[0] ? 1 : 0, s_cloud_ws_url[0] ? 1 : 0);
    return ESP_OK;
}

bool realtime_is_connected(void)
{
    return s_ws_connected && s_ws != NULL && esp_websocket_client_is_connected(s_ws);
}
bool realtime_is_remote(void)       { return s_using_remote; }
bool realtime_is_cloud(void)        { return s_using_cloud; }
int  realtime_get_conn_mode(void)
{
    if (!realtime_is_connected()) return 0;
    return s_using_remote ? 2 : 1;
}
bool realtime_has_remote_url(void)  { return (s_remote_ws_url[0] != '\0') || (s_cloud_ws_url[0] != '\0'); }
bool realtime_get_force_remote(void){ return s_force_remote; }

void realtime_set_force_remote(bool force)
{
    if (s_force_remote != force) {
        s_force_remote = force;
        s_reconnect_req = true;
        ESP_LOGI(TAG, "Force remote WSS toggled -> %d", force);
    }
}

void realtime_force_reconnect(void)
{
    s_reconnect_req = true;
    ESP_LOGI(TAG, "Manual server reconnect requested");
}

void realtime_abort_playback(void)
{
    s_stream_abort = true;
    s_stream_eos = true;
    ring_clear(&s_spk_ring);
    ring_clear(&s_up_ring);
    ring_clear(&s_stream_up_ring);
    s_up_speech_end_pending = false;
}

void realtime_speech_start(const char *trigger, const int16_t *preroll, size_t preroll_samples)
{
    if (!s_ws_connected) return;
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

void realtime_feed_stream_pcm(const int16_t *samples, size_t count)
{
    if (!s_ws_connected || !samples || count == 0) return;
    // 再生中および再生終了直後 (700ms) はエコー防止のためストリーム停止
    if (g_speaking || s_stream_active) {
        if (ring_len(&s_stream_up_ring) > 0) ring_clear(&s_stream_up_ring);
        return;
    }
    int64_t now_ms = esp_timer_get_time() / 1000;
    if ((now_ms - s_last_speak_end_ms) < 700) {
        return;
    }
    // お出かけ WSS 接続時はギガ節約のため、簡易ハイパス後の音声帯域に反応がある時だけ送信
    if (s_using_remote) {
        static float hp_px = 0.0f, hp_py = 0.0f;
        static int64_t keep_until_ms = 0;
        double sum_sq = 0.0;
        for (size_t i = 0; i < count; i++) {
            float cx = (float)samples[i] / 32768.0f;
            float cy = 0.92f * (hp_py + cx - hp_px);
            hp_px = cx;
            hp_py = cy;
            sum_sq += (double)cy * (double)cy;
        }
        float rms = sqrtf((float)(sum_sq / (double)count));
        if (rms >= 0.008f) {
            keep_until_ms = now_ms + 1400;
        }
        if (now_ms > keep_until_ms) {
            return;
        }
    }
    // 遅延が溜まらないようリング残量が 8KB を超えたら古いデータを捨てて最新優先
    if (ring_len(&s_stream_up_ring) > 8192) {
        ring_clear(&s_stream_up_ring);
    }
    ring_write(&s_stream_up_ring, (const uint8_t *)samples, count * sizeof(int16_t));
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

int realtime_get_camera_status(void)
{
    if (!s_ws_connected || !camera_module_is_ready() || s_using_cloud) {
        return 0;
    }
    int64_t now_ms = esp_timer_get_time() / 1000;
    // 1) 即時視覚スナップ / 顔登録の撮影中およびシャッター直後 (500ms) のみ赤LIVE点灯
    if (s_cam_snap_req || s_face_reg_req || now_ms < s_cam_snap_flash_until_ms) {
        return 2;
    }
    // 2) カメラ撮影が無効または発話中は物理撮影が停止しているため即消灯
    if (!s_cam_enabled || g_speaking) {
        return 0;
    }
    // 3) カメラゲーム高速ビジョン (じゃんけん / あっち向いてホイ): 実際に連続撮影中のみ赤LIVE点灯
    if (s_cam_fast_mode && !s_using_remote) {
        if (s_cam_capturing_now ||
            (s_cam_last_capture_ms > 0 && (now_ms - s_cam_last_capture_ms) <= 600)) {
            return 2;
        }
        return 0;
    }
    // 4) 通常顔認識: 連続撮影 (LAN 350ms) 中は緑点灯、間欠撮影 (電池5s/外出2.5s) は撮影中+450msのみ点灯
    if (s_cam_capturing_now) {
        return 1;
    }
    int64_t hold_ms = (!s_on_battery && !s_using_remote) ? 650 : 450;
    if (s_cam_last_capture_ms > 0 && (now_ms - s_cam_last_capture_ms) <= hold_ms) {
        return 1;
    }
    return 0;
}

void realtime_set_battery_mode(bool on_battery)
{
    s_on_battery = on_battery;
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

int realtime_get_played_ms(void)
{
    return (int)s_played_audio_ms;
}

void realtime_send_petted(void)
{
    ws_send_text_safe("{\"type\":\"petted\"}");
}

void realtime_send_sleep_state(bool sleeping)
{
    ws_send_text_safe(sleeping ? "{\"type\":\"sleep\",\"sleeping\":true}"
                               : "{\"type\":\"sleep\",\"sleeping\":false}");
}

void realtime_send_janken_choice(const char *hand)
{
    if (!hand || !hand[0]) return;
    char msg[64];
    snprintf(msg, sizeof(msg), "{\"type\":\"janken_choice\",\"hand\":\"%s\"}", hand);
    ws_send_text_safe(msg);
}

void realtime_send_face_reg_action(const char *action)
{
    if (!action || !action[0]) return;
    char msg[64];
    snprintf(msg, sizeof(msg), "{\"type\":\"face_reg_action\",\"action\":\"%s\"}", action);
    ws_send_text_safe(msg);
}

void realtime_play_adpcm(const uint8_t *adpcm_data, size_t num_samples, int sample_rate)
{
    static const int8_t k_idx_tbl[16] = {
        -1, -1, -1, -1, 2, 4, 6, 8,
        -1, -1, -1, -1, 2, 4, 6, 8
    };
    static const int16_t k_step_tbl[89] = {
        7, 8, 9, 10, 11, 12, 13, 14, 16, 17,
        19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
        50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
        130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
        337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
        876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
        2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
        5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
        15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767
    };

    if (!s_started || !adpcm_data || num_samples == 0) return;

    // 既存ストリーム再生中なら綺麗に停止完了を待つ
    if (s_stream_active || g_speaking) {
        s_stream_abort = true;
        for (int w = 0; w < 12 && (s_stream_abort || s_stream_active); w++) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }

    s_stream_abort = false;
    s_stream_eos = false;
    s_rx_has_odd = false;
    s_played_audio_ms = 0;
    s_stream_sample_rate = (sample_rate > 0) ? sample_rate : 24000;
    ring_clear(&s_spk_ring);

    int32_t pred = 0;
    int32_t idx = 0;
    int16_t chunk[256];
    size_t chunk_n = 0;

    for (size_t i = 0; i < num_samples; i++) {
        uint8_t byte = adpcm_data[i >> 1];
        uint8_t nib = (i & 1u) ? ((byte >> 4) & 0x0Fu) : (byte & 0x0Fu);
        int32_t step = k_step_tbl[idx];
        int32_t vpdiff = step >> 3;
        if (nib & 4) vpdiff += step;
        if (nib & 2) vpdiff += (step >> 1);
        if (nib & 1) vpdiff += (step >> 2);
        if (nib & 8) pred -= vpdiff;
        else         pred += vpdiff;
        if (pred > 32767)  pred = 32767;
        if (pred < -32768) pred = -32768;
        idx += k_idx_tbl[nib];
        if (idx < 0)  idx = 0;
        if (idx > 88) idx = 88;

        chunk[chunk_n++] = (int16_t)pred;
        if (chunk_n == 256) {
            ring_write(&s_spk_ring, (const uint8_t *)chunk, chunk_n * sizeof(int16_t));
            chunk_n = 0;
        }
    }
    if (chunk_n > 0) {
        ring_write(&s_spk_ring, (const uint8_t *)chunk, chunk_n * sizeof(int16_t));
    }

    s_stream_eos = true;
    s_stream_active = true;
    ESP_LOGI(TAG, "Playing embedded ADPCM voice (%u samples @ %dHz)", (unsigned)num_samples, s_stream_sample_rate);
}

void realtime_play_chime(bool gentle)
{
    if (!s_started) return;
    if (s_stream_active || g_speaking) {
        s_stream_abort = true;
        for (int w = 0; w < 12 && (s_stream_abort || s_stream_active); w++) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }

    s_stream_abort = false;
    s_stream_eos = false;
    s_rx_has_odd = false;
    s_played_audio_ms = 0;
    s_stream_sample_rate = 24000;
    ring_clear(&s_spk_ring);

    const int sr = 24000;
    const float freqs[4] = {
        gentle ? 440.0f : 880.0f,
        gentle ? 440.0f : 880.0f,
        gentle ? 440.0f : 880.0f,
        gentle ? 880.0f : 1760.0f
    };
    const int durs_ms[4] = { 80, 80, 80, 380 };
    const int gaps_ms[4] = { 65, 65, 65, 100 };
    const float amp = gentle ? 9500.0f : 11500.0f;

    int16_t chunk[256];
    for (int n = 0; n < 4; n++) {
        int total_s = (sr * durs_ms[n]) / 1000;
        float w1 = 2.0f * (float)M_PI * freqs[n] / (float)sr;
        float w2 = 2.0f * w1;
        float decay = (n == 3) ? 5.5f : 8.5f;
        int idx = 0;
        while (idx < total_s) {
            int cnt = total_s - idx;
            if (cnt > 256) cnt = 256;
            for (int k = 0; k < cnt; k++) {
                int s = idx + k;
                float t = (float)s / (float)sr;
                float env = expf(-t * decay);
                if (s < 120) env *= (float)s / 120.0f;
                float v = (0.80f * sinf(w1 * (float)s) + 0.20f * sinf(w2 * (float)s)) * env * amp;
                if (v > 32767.0f) v = 32767.0f;
                if (v < -32768.0f) v = -32768.0f;
                chunk[k] = (int16_t)v;
            }
            ring_write(&s_spk_ring, (const uint8_t *)chunk, (size_t)cnt * sizeof(int16_t));
            idx += cnt;
        }
        int gap_s = (sr * gaps_ms[n]) / 1000;
        memset(chunk, 0, sizeof(chunk));
        while (gap_s > 0) {
            int cnt = gap_s > 256 ? 256 : gap_s;
            ring_write(&s_spk_ring, (const uint8_t *)chunk, (size_t)cnt * sizeof(int16_t));
            gap_s -= cnt;
        }
    }

    s_stream_eos = true;
    s_stream_active = true;
    ESP_LOGI(TAG, "Playing embedded offline chime (gentle=%d)", gentle ? 1 : 0);
}
