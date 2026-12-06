// main.c — ミーボ (Meebo) リアルタイム高速会話 & 顔認識ファームウェア
// 既存の可愛い表情アニメーション（まばたき・首傾げ・口パク・吹き出しスクロール）を完全維持
#include "board.h"
#include "display.h"
#include "audio.h"
#include "wifi.h"
#include "settings.h"
#include "camera.h"
#include "realtime.h"
#include "scheduler_edge.h"
#include "system_voice.h"
#include "servo.h"
#include "meebo_config.h"
#include "error_voice_adpcm.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>

static const char *TAG = "robot";

typedef enum {
    ROBOT_STATE_IDLE,
    ROBOT_STATE_LISTENING_AUTO,    // サーバー側 Silero VAD による自動聞き取り中
    ROBOT_STATE_RECORDING,         // タップによる手動録音中
    ROBOT_STATE_THINKING_GEMINI,
    ROBOT_STATE_WEB_SEARCH,        // インターネット検索中（地球儀🌐＆虫眼鏡🔍アニメーション）
    ROBOT_STATE_THINKING_VOICEVOX, // 発話中 (既存ステート名を維持)
    ROBOT_STATE_ERROR
} robot_state_t;

// UTF-8 文字列の文字数をカウントする
static size_t get_utf8_char_count(const char *str)
{
    size_t count = 0;
    size_t i = 0;
    while (str[i] != '\0') {
        unsigned char c = (unsigned char)str[i];
        if ((c & 0x80) == 0)       i += 1;
        else if ((c & 0xE0) == 0xC0) i += 2;
        else if ((c & 0xF0) == 0xE0) i += 3;
        else if ((c & 0xF8) == 0xF0) i += 4;
        else                         i += 1;
        count++;
    }
    return count;
}

static int g_last_eye_open = -1;
static void robot_update_eyes(spi_device_handle_t spi, int open_pct)
{
    extern bool g_tilt_changed;
    extern bool g_lips_open;
    if (g_tilt_changed || abs(open_pct - g_last_eye_open) >= 3 ||
        (open_pct == 0 && g_last_eye_open != 0) ||
        (open_pct == 100 && g_last_eye_open != 100)) {
        g_last_eye_open = open_pct;
        bool tilt_was_changed = g_tilt_changed;
        display_draw_eyes(spi, open_pct);
        if (!tilt_was_changed || g_lips_open) {
            display_draw_mouth(spi, false);
        }
    }
}

static volatile robot_state_t g_state = ROBOT_STATE_IDLE;
static char g_status_msg[256] = "";
static bool g_status_is_blue = false;
static bool g_listening_has_text = false;
static char g_web_search_text[128] = "";
static float g_ws_scroll_pos = 0.0f;
static int   g_ws_last_scroll_px = -1;
static char g_error_msg[128] = "";

// ── 聞き取り青字テキストの即時表示＆自然なスクロール制御 ──
// ・認識テキストが届いた瞬間に遅延 0ms で全文表示（無理やりなバックスペース削除やタイプライター遅延なし）
// ・11文字以内は中央揃え、12文字以上の長文は吹き出し内に収めて一定速度でなめらかに全文スクロール
static char    s_blue_text[256]       = "";
static char    s_blue_last_drawn[256] = "";
static float   s_blue_cur_x           = 6.0f;
static int     s_blue_last_draw_x     = -99999;
static int     s_blue_pan_stage       = 0; // 0=先頭待機, 1=左へ全文スクロール, 2=末尾待機
static int64_t s_blue_pause_until_ms  = 0;

static int utf8_char_byte_len(unsigned char c)
{
    if (c == 0) return 0;
    if ((c & 0x80u) == 0) return 1;
    if ((c & 0xE0u) == 0xC0u) return 2;
    if ((c & 0xF0u) == 0xE0u) return 3;
    if ((c & 0xF8u) == 0xF0u) return 4;
    return 1;
}

static size_t utf8_count_chars(const char *s)
{
    size_t cnt = 0;
    for (size_t i = 0; s[i] != '\0'; ) {
        int l = utf8_char_byte_len((unsigned char)s[i]);
        if (l <= 0) break;
        for (int k = 1; k < l; k++) {
            if (s[i + k] == '\0') { l = k; break; }
        }
        i += (size_t)l;
        cnt++;
    }
    return cnt;
}

static void blue_caption_reset(void)
{
    s_blue_text[0] = '\0';
    s_blue_last_drawn[0] = '\0';
    s_blue_cur_x = 6.0f;
    s_blue_last_draw_x = -99999;
    s_blue_pan_stage = 0;
    s_blue_pause_until_ms = 0;
}

static void blue_caption_set_target(const char *txt, int64_t now_ms)
{
    if (!txt) txt = "";
    if (strcmp(s_blue_text, txt) == 0) return;

    size_t old_len = strlen(s_blue_text);
    bool is_extension = (old_len > 0 && strncmp(txt, s_blue_text, old_len) == 0);

    strncpy(s_blue_text, txt, sizeof(s_blue_text) - 1);
    s_blue_text[sizeof(s_blue_text) - 1] = '\0';

    size_t chars = utf8_count_chars(s_blue_text);
    int text_w = (int)chars * (8 * FONT_SCALE);

    if (text_w <= 280) {
        s_blue_cur_x = (280.0f - (float)text_w) * 0.5f;
        s_blue_pan_stage = 0;
    } else if (!is_extension) {
        // 新規テキストまたは別文到着: 先頭からスッキリ表示して 350ms 後に左へスクロール開始
        s_blue_cur_x = 6.0f;
        s_blue_pan_stage = 0;
        s_blue_pause_until_ms = now_ms + 350;
    } else {
        // 既存文の後ろに文字が伸びた場合: 現在のスクロール位置を保ったまま自然に続きをスクロール
        if (s_blue_pan_stage == 2) {
            s_blue_pan_stage = 1;
        }
    }
}

static void blue_caption_tick(spi_device_handle_t spi, int64_t now_ms, float dt, bool allow_full_scroll)
{
    (void)allow_full_scroll;
    if (s_blue_text[0] == '\0') return;

    size_t chars = utf8_count_chars(s_blue_text);
    int text_w = (int)chars * (8 * FONT_SCALE);

    if (text_w <= 280) {
        s_blue_cur_x = (280.0f - (float)text_w) * 0.5f;
    } else {
        float min_x = 280.0f - (float)text_w - 6.0f; // 末尾が右端に綺麗に収まる位置
        float max_x = 6.0f;                           // 先頭が左端に綺麗に収まる位置

        if (s_blue_cur_x > max_x) s_blue_cur_x = max_x;
        if (s_blue_cur_x < min_x) s_blue_cur_x = min_x;

        if (s_blue_pan_stage == 0) {
            if (now_ms >= s_blue_pause_until_ms) {
                s_blue_pan_stage = 1;
            }
        } else if (s_blue_pan_stage == 1) {
            s_blue_cur_x -= dt * 115.0f; // 聞き取り内容がスッと読める一定速度スクロール
            if (s_blue_cur_x <= min_x) {
                s_blue_cur_x = min_x;
                s_blue_pan_stage = 2;
                s_blue_pause_until_ms = now_ms + 500;
            }
        } else {
            if (now_ms >= s_blue_pause_until_ms) {
                s_blue_cur_x = max_x;
                s_blue_pan_stage = 0;
                s_blue_pause_until_ms = now_ms + 350;
            }
        }
    }

    int draw_x = (int)roundf(s_blue_cur_x);
    if (draw_x != s_blue_last_draw_x || strcmp(s_blue_last_drawn, s_blue_text) != 0) {
        s_blue_last_draw_x = draw_x;
        strncpy(s_blue_last_drawn, s_blue_text, sizeof(s_blue_last_drawn) - 1);
        s_blue_last_drawn[sizeof(s_blue_last_drawn) - 1] = '\0';
        display_draw_balloon_text_at(spi, s_blue_text, draw_x, COLOR_LISTEN_BLUE);
    }
}

// 音声同期スクロール・口パク用のグローバル変数 (realtime.c と共有)
char g_response_text[512] = "";
volatile bool g_speaking = false;
volatile int64_t g_speaking_start_ms = 0;
volatile int g_mouth_open_pct = 0;
float g_audio_duration_sec = 0.0f;
static int g_speech_duration_ms = 0;
static volatile bool g_lip_sync_active = false;
static bool g_happy_emotion = false;
static display_mood_t  g_mood = DISPLAY_MOOD_NORMAL;
static display_scene_t g_scene = DISPLAY_SCENE_NONE;
static int64_t         g_scene_until_ms = 0;
static int64_t         g_mood_until_ms = 0;
static bool            g_pending_sleep = false;
static bool            g_janken_ui_active = false;
static int             g_acchi_look_dir = 0;      // 0=なし, 1=上, 2=下, 3=左, 4=右
static int             g_acchi_look_role = 0;     // 1=顔向き(防御), 2=指差し視線(攻撃)
static int             g_acchi_look_res = 0;      // 1=ユーザー勝ち, 2=ミーボ勝ち, 3=セーフ
static int64_t         g_acchi_look_until_ms = 0;
static int64_t         g_acchi_look_start_ms = 0;
static int64_t         g_acchi_recenter_until_ms = 0;
static bool            g_acchi_servo_off_home = false;
static bool            g_face_reg_ui_active = false;
static bool            g_face_reg_face_ok = false;
static char            g_face_reg_hint[96] = "";
static bool            g_petting_now = false;
static int64_t         g_last_pet_notify_ms = 0;

#define BLINK_INTERVAL_MS  3000
#define BLINK_CLOSE_MS     130
#define BLINK_OPEN_MS      130
#define LOOP_MS            16

static int16_t s_preroll_tmp[PREROLL_SAMPLES];

__attribute__((unused))
static void start_listening(spi_device_handle_t lcd_spi, const char *trigger, int64_t now_ms,
                            int64_t *recording_start_ms, int64_t *rec_silence_start_ms, bool *rec_has_speech)
{
    size_t pre_n = 0;
    if (strcmp(trigger, "vad") == 0) {
        pre_n = audio_get_preroll(s_preroll_tmp, PREROLL_SAMPLES);
    }
    realtime_set_camera_enabled(false);
    realtime_speech_start(trigger, pre_n > 0 ? s_preroll_tmp : NULL, pre_n);
    audio_set_pcm_callback(realtime_feed_pcm);
    audio_record_start();

    *recording_start_ms = now_ms;
    *rec_silence_start_ms = 0;
    *rec_has_speech = (strcmp(trigger, "vad") == 0);
    g_lip_sync_active = false;
    g_listening_has_text = false;
    g_status_is_blue = false;
    blue_caption_reset();
    g_state = ROBOT_STATE_RECORDING;

    display_set_tilt(false);
    robot_update_eyes(lcd_spi, 100);
    display_draw_rec_indicator(lcd_spi, true);
    display_draw_mouth(lcd_spi, false);
    display_draw_balloon_colored(lcd_spi, "きいてるよ...", COLOR_BLACK);
    ESP_LOGI(TAG, "Listening started (trigger=%s, preroll=%u samples)", trigger, (unsigned)pre_n);
}

static void stop_listening_and_send(spi_device_handle_t lcd_spi, int64_t now_ms, int64_t *thinking_start_ms)
{
    audio_record_stop();
    audio_set_pcm_callback(NULL);
    realtime_speech_end();

    display_draw_rec_indicator(lcd_spi, false);
    display_set_tilt(false);
    display_draw_mouth_open(lcd_spi, 0);
    g_lip_sync_active = false;

    g_speaking_start_ms = 0;
    g_response_text[0] = '\0';
    *thinking_start_ms = now_ms;
    g_state = ROBOT_STATE_THINKING_GEMINI;
    if (!g_listening_has_text) {
        strncpy(g_status_msg, "考え中...", sizeof(g_status_msg) - 1);
        g_status_msg[sizeof(g_status_msg) - 1] = '\0';
        g_status_is_blue = false;
        display_draw_balloon_colored(lcd_spi, g_status_msg, COLOR_BLACK);
    }
}

static void draw_current_clock(spi_device_handle_t spi)
{
    time_t now = 0;
    time(&now);
    bool valid = (now > 1700000000);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    display_draw_clock(spi, tm_now.tm_mon + 1, tm_now.tm_mday, tm_now.tm_wday,
                       tm_now.tm_hour, tm_now.tm_min, valid);
}

static void robot_main_task(void *pvParameters)
{
    ESP_LOGI(TAG, "=== ミーボ v2: リアルタイム会話 & 顔認識 ===");
    // 日本標準時 (JST = UTC+9) を設定
    setenv("TZ", "JST-9", 1);
    tzset();

    // ── NVS 初期化 ──
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    scheduler_edge_init();

#if CONFIG_PM_ENABLE
    // CPU 動的周波数スケーリング (240MHz <-> 80MHz, light_sleep=false で I2S/SPI/WiFi 遅延ゼロ維持)
    esp_pm_config_t pm_cfg = {
        .max_freq_mhz = 240,
        .min_freq_mhz = 80,
        .light_sleep_enable = false,
    };
    esp_err_t pm_err = esp_pm_configure(&pm_cfg);
    ESP_LOGI(TAG, "ESP32-S3 DFS (240<->80MHz): %s", esp_err_to_name(pm_err));
#endif

    // ── CoreS3 ハードウェア初期化 ──
    ESP_ERROR_CHECK(board_i2c_init());
    board_power_on();

    // ── 内蔵カメラ (GC0308) 初期化 ──
    if (camera_module_init() != ESP_OK) {
        ESP_LOGW(TAG, "Camera init failed (continuing without face recognition)");
    }

    // ── Stack-chan サーボ (Feetech SCS0009 Pan/Tilt) 初期化 & 正面センター復帰 ──
    servo_init();

    spi_device_handle_t lcd_spi;
    ESP_ERROR_CHECK(board_lcd_init(&lcd_spi));

    // ── かわいい顔を表示 (既存表情を完全維持・テスト用音量バーは非表示) ──
    display_draw_face_full(lcd_spi, 100);
    draw_current_clock(lcd_spi);
    display_draw_server_icon(lcd_spi, 0);
    board_battery_t init_bat = { .pct = -1 };
    if (board_read_battery(&init_bat)) {
        display_draw_battery_icon(lcd_spi, init_bat.pct, init_bat.charging,
                                  init_bat.vbus_present, init_bat.battery_present);
    }

    settings_init();

    // ── オーディオ初期化 ──
    ESP_ERROR_CHECK(audio_init());
    vTaskDelay(pdMS_TO_TICKS(20));
    board_es7210_init();

    // ── 電源ON 起床演出（「あーよく寝た！おはよう！」と眠そうから目を覚ます）──
    system_voice_play_wakeup(lcd_spi);
    // 起動時の電源ボタン押下残りをクリア
    (void)board_poll_power_key();

    // ── Wi-Fi 接続開始 (内蔵音声で接続中/完了/失敗をお知らせ・IP取得時にSNTP同期) ──
    ESP_LOGI(TAG, "Wi-Fi 接続を開始します...");
    esp_err_t wifi_err = wifi_init_sta(lcd_spi);

    // ── WebSocket リアルタイムエンジン開始 ──
    ESP_ERROR_CHECK(realtime_start());
    if (wifi_err == ESP_OK) {
        // バックグラウンドでサーバー接続しつつ「サーバー接続中...」を音声でお知らせ
        system_voice_play_wifi(lcd_spi, SYS_VOICE_SRV_CONNECTING, "サーバー接続中...");
        if (!realtime_is_connected()) {
            display_draw_balloon(lcd_spi, NULL);
        }
    }

    ESP_LOGI(TAG, "Meebo v2 Ready! free_dram=%u free_psram=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    // ── 状態変数 ──
    int64_t last_blink_ms = 0;
    int64_t blink_start_ms = 0;
    bool blinking = false;
    bool was_touched = false;
    uint8_t micbuf[MIC_READ_SIZE];
    int log_counter = 0;
    static char last_status_shown[256] = "";
    bool last_status_is_blue = false;
    int64_t err_start_ms = 0;
    int64_t last_loop_ms = esp_timer_get_time() / 1000;
    int64_t recording_start_ms = 0;
    int64_t thinking_start_ms = 0;
    int64_t happy_hold_until_ms = 0;
    float   ambient_avg = 18.0f;
    int64_t rec_silence_start_ms = 0;
    bool    rec_has_speech = false;
    int     vad_onset_cnt = 0;

    // 吹き出しスクロール状態 (SPEAKING 用)
    bool  balloon_cleared = false;
    float speech_scroll_pos = 0.0f;
    float last_scroll_vel = 85.0f;
    int   last_speech_scroll_px = -1;
    int   last_mouth_open = -1;
    int   smooth_mouth = 0;
    int   last_srv_mode = -1;
    int   last_cam_status = 0;
    bool  srv_ever_connected = false;
    bool  srv_was_connected  = false;
    int64_t srv_disc_since_ms = 0;
    bool  offline_chime_active = false;
    int64_t last_clock_min = -2;
    int64_t last_bat_poll_ms = 0;
    int64_t last_pwr_poll_ms = 0;
    int     last_bat_pct  = init_bat.valid ? init_bat.pct : -99;
    bool    last_bat_chg  = init_bat.valid && init_bat.charging;
    bool    last_bat_vbus = init_bat.valid && init_bat.vbus_present;
    bool    last_bat_pres = init_bat.valid && init_bat.battery_present;
    int64_t bat_voice_gate_until_ms = 0;
    bool    prev_auto_stream_on = false;
    int64_t last_sched_poll_ms = 0;
    int64_t last_badge_sec = -1;
    int     last_badge_mode = 0;
    char    last_badge_text[16] = "";

    while (1) {
        int64_t now_ms = esp_timer_get_time() / 1000;
        float dt = (float)(now_ms - last_loop_ms) / 1000.0f;
        if (dt < 0.0f || dt > 1.0f) dt = 0.016f;
        last_loop_ms = now_ms;

        // ── 電源OFF 要求検知 (物理電源ボタン約1.5秒長押し または 設定パネル「電源OFF」) ──
        // 「ふぁー、ねむくなっちゃった。おやすみー」と眠そうに目を閉じてから安全シャットダウン!
        bool poweroff_req = settings_consume_poweroff_request();
        if (!poweroff_req && now_ms > 3000 && (now_ms - last_pwr_poll_ms) >= 120) {
            last_pwr_poll_ms = now_ms;
            if (board_poll_power_key() == 2) {
                poweroff_req = true;
            }
        }
        if (poweroff_req) {
            if (settings_is_open()) {
                settings_close(lcd_spi);
            }
            system_voice_play_shutdown(lcd_spi);
        }

        // ── 設定パネルからの手動再接続要求 (1=サーバー/未接続時Wi-Fiも, 2=Wi-Fi強制再接続) ──
        int reconn_req = settings_consume_reconnect_request();
        if (reconn_req != 0) {
            if (settings_is_open()) {
                settings_close(lcd_spi);
            }
            realtime_abort_playback();
            g_state = ROBOT_STATE_IDLE;
            g_lip_sync_active = false;
            g_happy_emotion = false;
            g_mood = DISPLAY_MOOD_NORMAL;
            g_mood_until_ms = 0;
            g_scene = DISPLAY_SCENE_NONE;
            g_scene_until_ms = 0;
            g_response_text[0] = '\0';
            speech_scroll_pos = 0.0f;
            last_speech_scroll_px = -1;
            offline_chime_active = false;
            blue_caption_reset();
            srv_was_connected = false;
            srv_disc_since_ms = 0;
            if (reconn_req == 2 || !wifi_is_connected()) {
                display_draw_wifi_icon(lcd_spi, 1, 0);
                display_draw_server_icon(lcd_spi, 0);
                last_srv_mode = 0;
                wifi_reconnect_force(1);
                realtime_force_reconnect();
                system_voice_play_wifi(lcd_spi, SYS_VOICE_WIFI_RECONNECTING, "Wi-Fi再接続中...");
            } else {
                display_draw_server_icon(lcd_spi, 0);
                last_srv_mode = 0;
                realtime_force_reconnect();
                system_voice_play_wifi(lcd_spi, SYS_VOICE_SRV_CONNECTING, "サーバー接続中...");
            }
            vTaskDelay(pdMS_TO_TICKS(350));
            display_draw_balloon(lcd_spi, NULL);
        }

        // ── マイク読み出し + 音量計算 ──
        int level = 0;
        size_t total_bytes = 0;
        while (1) {
            size_t n = audio_mic_read(micbuf, sizeof(micbuf));
            if (n == 0) break;
            total_bytes += n;
            int l = audio_calc_level(micbuf, n);
            if (l > level) level = l;
        }

    // ── サーバーからのリアルタイムイベント処理 ──
        rt_event_t ev;
        while (realtime_poll_event(&ev)) {
            if (ev.type == RT_EVENT_LISTENING) {
                const char *ltxt = ev.text[0] ? ev.text : "きいてるよ...";
                if (g_state == ROBOT_STATE_IDLE && !settings_is_open()) {
                    g_state = ROBOT_STATE_LISTENING_AUTO;
                    blue_caption_reset();
                    g_listening_has_text = ev.is_blue;
                    if (ev.is_blue) {
                        strncpy(g_status_msg, ltxt, sizeof(g_status_msg) - 1);
                        g_status_msg[sizeof(g_status_msg) - 1] = '\0';
                        g_status_is_blue = true;
                        blue_caption_set_target(ltxt, now_ms);
                    } else {
                        g_status_is_blue = false;
                        display_draw_balloon_colored(lcd_spi, ltxt, COLOR_BLACK);
                    }
                    display_set_tilt(false);
                    display_draw_rec_indicator(lcd_spi, true);
                    realtime_set_camera_enabled(false);
                } else if ((g_state == ROBOT_STATE_LISTENING_AUTO || g_state == ROBOT_STATE_RECORDING) && !settings_is_open()) {
                    // 聞き取り中のリアルタイム部分認識テキストをなめらか青字スクロールへ供給!
                    if (ev.is_blue && ev.text[0]) {
                        g_listening_has_text = true;
                        strncpy(g_status_msg, ltxt, sizeof(g_status_msg) - 1);
                        g_status_msg[sizeof(g_status_msg) - 1] = '\0';
                        g_status_is_blue = true;
                        blue_caption_set_target(ltxt, now_ms);
                    }
                }
            } else if (ev.type == RT_EVENT_THINKING) {
                if (g_state != ROBOT_STATE_RECORDING) {
                    display_draw_rec_indicator(lcd_spi, false);
                    g_state = ROBOT_STATE_THINKING_GEMINI;
                    thinking_start_ms = now_ms;
                    if (ev.is_blue && ev.text[0]) {
                        // 最終認識テキスト到着 → なめらか青字スクロールへ引き継ぎ!
                        g_listening_has_text = true;
                        strncpy(g_status_msg, ev.text, sizeof(g_status_msg) - 1);
                        g_status_msg[sizeof(g_status_msg) - 1] = '\0';
                        g_status_is_blue = true;
                        blue_caption_set_target(ev.text, now_ms);
                    } else if (ev.text[0] &&
                               (!g_listening_has_text || strcmp(ev.text, "考え中...") != 0)) {
                        // 「カメラで見てるよ...」「うたうよ!」等の明示ステータス、または未表示時の「考え中...」を表示
                        g_listening_has_text = false;
                        strncpy(g_status_msg, ev.text, sizeof(g_status_msg) - 1);
                        g_status_msg[sizeof(g_status_msg) - 1] = '\0';
                        g_status_is_blue = false;
                    }
                }
            } else if (ev.type == RT_EVENT_WEB_SEARCH) {
                if (g_state != ROBOT_STATE_RECORDING) {
                    display_draw_rec_indicator(lcd_spi, false);
                    display_clear_thinking_ex(lcd_spi, false);
                    display_clear_listening_ex(lcd_spi, false);
                    display_clear_singing_notes(lcd_spi);
                    blue_caption_reset();
                    g_listening_has_text = false;
                    g_status_is_blue = false;
                    g_state = ROBOT_STATE_WEB_SEARCH;
                    thinking_start_ms = now_ms;
                    const char *wtxt = ev.text[0] ? ev.text : "ネットで検索中...";
                    strncpy(g_web_search_text, wtxt, sizeof(g_web_search_text) - 1);
                    g_web_search_text[sizeof(g_web_search_text) - 1] = '\0';
                    g_ws_scroll_pos = 0.0f;
                    g_ws_last_scroll_px = -1;
                    if (!settings_is_open()) {
                        int tw = (int)get_utf8_char_count(g_web_search_text) * (8 * FONT_SCALE);
                        if (tw <= 280) {
                            display_draw_balloon_colored(lcd_spi, g_web_search_text, COLOR_LISTEN_BLUE);
                        } else {
                            display_draw_balloon(lcd_spi, "");
                        }
                    }
                }
            } else if (ev.type == RT_EVENT_SPEECH_START) {
                // 顔認識の「おかえり！」プッシュ挨拶や会話返答の開始
                if (settings_is_open()) {
                    settings_close(lcd_spi);
                }
                if (g_state == ROBOT_STATE_RECORDING) {
                    audio_record_stop();
                    audio_set_pcm_callback(NULL);
                }
                display_draw_rec_indicator(lcd_spi, false);
                strncpy(g_response_text, ev.text, sizeof(g_response_text) - 1);
                g_response_text[sizeof(g_response_text) - 1] = '\0';
                g_speech_duration_ms = ev.audio_duration_ms;
                g_happy_emotion = ev.happy;
                if (ev.mood >= 0 && ev.mood <= DISPLAY_MOOD_WHISTLE) {
                    g_mood = (display_mood_t)ev.mood;
                    g_mood_until_ms = (g_mood == DISPLAY_MOOD_NORMAL) ? 0 : (now_ms + 12000);
                    if (g_mood == DISPLAY_MOOD_NORMAL && !settings_is_open() && !g_face_reg_ui_active) {
                        display_clear_mood(lcd_spi);
                    }
                }
                if (ev.scene > DISPLAY_SCENE_NONE && ev.scene <= DISPLAY_SCENE_MAX) {
                    g_scene = (display_scene_t)ev.scene;
                    if (g_scene == DISPLAY_SCENE_EATING) {
                        // 食事シーン: 話し終わったあとも約5.5秒間「あーん→ぱくっ→もぐもぐ」演出をたっぷり見せる!
                        g_scene_until_ms = now_ms + (ev.duration_ms > 0 ? (ev.duration_ms + 5500) : 8500);
                    } else {
                        // 発話連動シーン: しゃべり終わって吹き出しが消えるまで維持 (g_scene_until_ms = 0)
                        g_scene_until_ms = 0;
                    }
                } else if (ev.scene == DISPLAY_SCENE_NONE && g_scene != DISPLAY_SCENE_NONE) {
                    g_scene = DISPLAY_SCENE_NONE;
                    g_scene_until_ms = 0;
                    if (!settings_is_open() && !g_face_reg_ui_active) {
                        display_clear_scene(lcd_spi);
                    }
                }
                balloon_cleared = false;
                speech_scroll_pos = 0.0f;
                last_speech_scroll_px = -1;
                g_speaking_start_ms = now_ms; // テキスト表示を即開始
                g_state = ROBOT_STATE_THINKING_VOICEVOX;
                realtime_set_camera_enabled(false);
            } else if (ev.type == RT_EVENT_EXPRESSION) {
                if (ev.mood >= 0 && ev.mood <= DISPLAY_MOOD_WHISTLE) {
                    g_mood = (display_mood_t)ev.mood;
                    g_mood_until_ms = (g_mood == DISPLAY_MOOD_NORMAL) ? 0 : (now_ms + 10000);
                    if (g_mood == DISPLAY_MOOD_NORMAL && !settings_is_open()) {
                        display_clear_mood(lcd_spi);
                    }
                }
                if (ev.scene >= 0 && ev.scene <= DISPLAY_SCENE_MAX) {
                    g_scene = (display_scene_t)ev.scene;
                    g_scene_until_ms = (g_scene == DISPLAY_SCENE_NONE)
                        ? 0 : (now_ms + (ev.duration_ms > 0 ? ev.duration_ms : 12000));
                    if (g_scene == DISPLAY_SCENE_NONE && !settings_is_open()) {
                        display_clear_scene(lcd_spi);
                    }
                }
            } else if (ev.type == RT_EVENT_SLEEP) {
                if (ev.happy) {
                    // 発話中なら「おやすみ！」を話し終えてから即おやすみモードへ移行
                    if (g_state == ROBOT_STATE_THINKING_VOICEVOX) {
                        g_pending_sleep = true;
                    } else {
                        g_pending_sleep = false;
                        settings_set_sleep(true);
                    }
                } else {
                    g_pending_sleep = false;
                    settings_set_sleep(false);
                    if (!settings_is_open()) {
                        display_clear_sleeping(lcd_spi);
                    }
                }
            } else if (ev.type == RT_EVENT_JANKEN_UI) {
                bool prev_janken_active = g_janken_ui_active;
                g_janken_ui_active = ev.happy;
                int prev_mode = display_get_game_ui_mode();
                display_set_game_ui_mode(ev.duration_ms);
                if (!settings_is_open()) {
                    if (!g_janken_ui_active) {
                        if (g_acchi_look_dir > 0 || g_acchi_servo_off_home) {
                            servo_center(320);
                            g_acchi_recenter_until_ms = now_ms + 360;
                        }
                        g_acchi_look_dir = 0;
                        g_acchi_look_until_ms = 0;
                        g_acchi_servo_off_home = false;
                        display_set_game_ui_mode(0);
                        display_clear_janken_ui(lcd_spi);
                        display_clear_janken_meebo_hand(lcd_spi);
                        display_clear_acchi_look(lcd_spi);
                    } else {
                        if ((ev.mood >= 1 && ev.mood <= 3) ||
                            (ev.mood >= 4 && ev.mood <= 7 && ev.audio_duration_ms == 2)) {
                            // じゃんけんの手(1..3)、またはあっち向いてホイでミーボが指差す(role==2)瞬間のみ右側カードを表示
                            display_draw_janken_meebo_hand(lcd_spi, ev.mood, ev.scene);
                        } else {
                            // あっち向いてホイ待機中やミーボが顔を向けるターン(role==1)は右側カードを完全消去
                            display_clear_janken_meebo_hand(lcd_spi);
                        }
                        if (ev.mood >= 4 && ev.mood <= 7 && ev.audio_duration_ms > 0) {
                            g_acchi_look_dir = ev.mood - 3;
                            g_acchi_look_role = ev.audio_duration_ms;
                            g_acchi_look_res = ev.scene;
                            g_acchi_look_start_ms = now_ms;
                            g_acchi_look_until_ms = now_ms + 2200;
                            g_acchi_servo_off_home = true;
                            // サーボモータで実際にその向きへ顔をクイッと向ける!
                            servo_look_dir(g_acchi_look_dir, g_acchi_look_role);
                        } else if (!prev_janken_active || (ev.mood == 0 && g_acchi_look_dir == 0)) {
                            // ゲーム開始時・次ラウンド待機時は毎回必ずホームポジションへ戻してカメラに顔と手が映るようにする!
                            g_acchi_servo_off_home = false;
                            servo_center(300);
                            g_acchi_recenter_until_ms = now_ms + 340;
                        }
                        if (g_janken_ui_visible && prev_mode != ev.duration_ms) {
                            display_draw_janken_ui(lcd_spi, -1);
                        }
                    }
                }
            } else if (ev.type == RT_EVENT_SERVO) {
                if (!settings_get_sleep()) {
                    if (ev.mood == 8) {
                        // 自然な顔追尾 (ゲーム・顔登録・おやすみ中は動かさない)
                        if (!g_janken_ui_active && g_acchi_look_dir == 0 && !g_face_reg_ui_active) {
                            servo_track_delta(ev.scene, ev.duration_ms, (uint16_t)ev.audio_duration_ms);
                        }
                    } else if (ev.mood >= 0 && ev.mood <= 7) {
                        servo_run_action((servo_action_t)ev.mood);
                    }
                }
            } else if (ev.type == RT_EVENT_FACE_REG_UI) {
                if (!settings_is_open()) {
                    if (ev.happy) {
                        bool first_open = !g_face_reg_ui_active;
                        g_face_reg_ui_active = true;
                        g_face_reg_face_ok = (ev.mood != 0);
                        strncpy(g_face_reg_hint, ev.text, sizeof(g_face_reg_hint) - 1);
                        g_face_reg_hint[sizeof(g_face_reg_hint) - 1] = '\0';
                        if (first_open) {
                            g_janken_ui_active = false;
                            g_acchi_look_dir = 0;
                            g_acchi_look_until_ms = 0;
                            display_set_game_ui_mode(0);
                            display_clear_janken_ui(lcd_spi);
                            display_clear_janken_meebo_hand(lcd_spi);
                            display_clear_acchi_look(lcd_spi);
                            display_clear_thinking_ex(lcd_spi, false);
                            display_clear_listening_ex(lcd_spi, false);
                            display_clear_mood_ex(lcd_spi, false);
                            display_clear_scene(lcd_spi);
                            display_draw_balloon(lcd_spi, NULL);
                        }
                        display_draw_face_reg_ui(lcd_spi, g_face_reg_face_ok, g_face_reg_hint, first_open);
                    } else if (g_face_reg_ui_active) {
                        g_face_reg_ui_active = false;
                        g_face_reg_face_ok = false;
                        g_face_reg_hint[0] = '\0';
                        camera_set_preview_enabled(false);
                        display_draw_face_full(lcd_spi, 100);
                        draw_current_clock(lcd_spi);
                        last_srv_mode = -1;
                        last_cam_status = -1;
                    }
                }
            } else if (ev.type == RT_EVENT_SPEECH_TEXT) {
                strncpy(g_response_text, ev.text, sizeof(g_response_text) - 1);
                g_response_text[sizeof(g_response_text) - 1] = '\0';
                if (ev.audio_duration_ms > g_speech_duration_ms) {
                    g_speech_duration_ms = ev.audio_duration_ms;
                }
            } else if (ev.type == RT_EVENT_IDLE) {
                if (g_state == ROBOT_STATE_THINKING_GEMINI || g_state == ROBOT_STATE_LISTENING_AUTO) {
                    display_draw_rec_indicator(lcd_spi, false);
                    display_clear_thinking(lcd_spi);
                    display_set_tilt(false);
                    display_draw_balloon(lcd_spi, NULL);
                    robot_update_eyes(lcd_spi, 100);
                    g_state = ROBOT_STATE_IDLE;
                }
            } else if (ev.type == RT_EVENT_ERROR) {
                if (settings_is_open()) {
                    settings_close(lcd_spi);
                }
                display_draw_rec_indicator(lcd_spi, false);
                // 汎用サーバーエラー文言は内蔵ずんだもん音声と一致させて案内
                if (ev.text[0] == '\0' ||
                    strcmp(ev.text, "サーバーエラー") == 0 ||
                    strcmp(ev.text, "サーバーエラーだよ") == 0) {
                    strncpy(g_error_msg, ERROR_VOICE_FALLBACK_TEXT, sizeof(g_error_msg) - 1);
                } else {
                    strncpy(g_error_msg, ev.text, sizeof(g_error_msg) - 1);
                }
                g_error_msg[sizeof(g_error_msg) - 1] = '\0';
                err_start_ms = 0; // 連続エラー時も再トリガー
                g_state = ROBOT_STATE_ERROR;
            }
        }

        bool is_sleeping = settings_get_sleep();
        bool on_battery = last_bat_pres && !last_bat_vbus && !last_bat_chg;
        realtime_set_battery_mode(on_battery);
        servo_tick(now_ms);

        // カメラ顔認識の有効/無効制御 (おやすみ中は完全OFF、IDLE または顔登録モードかつ非発話時のみ)
        // あっち向いてホイの顔向き演出中およびホームポジション復帰動作中はカメラ認識を一時停止し、
        // 正面に戻り切ってから次ラウンドを認識する!
        bool cam_active_ok = (!is_sleeping && !settings_is_open() && !realtime_is_speaking() &&
                              !(g_janken_ui_active && (g_acchi_look_dir > 0 || now_ms < g_acchi_recenter_until_ms)) &&
                              (g_state == ROBOT_STATE_IDLE || g_face_reg_ui_active));
        realtime_set_camera_enabled(cam_active_ok);
        bool want_preview = (cam_active_ok &&
                             (g_face_reg_ui_active ||
                              (g_janken_ui_visible && !g_balloon_active && display_get_game_ui_mode() >= 2)));
        camera_set_preview_enabled(want_preview);
        if (want_preview) {
            static uint16_t *s_pv_tmp = NULL;
            if (!s_pv_tmp) {
                s_pv_tmp = (uint16_t *)heap_caps_malloc(CAM_PREVIEW_W * CAM_PREVIEW_H * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
            }
            if (s_pv_tmp && camera_take_preview_frame(s_pv_tmp)) {
                if (g_face_reg_ui_active) {
                    display_draw_face_reg_preview(lcd_spi, s_pv_tmp, g_face_reg_face_ok);
                } else {
                    display_draw_camera_preview(lcd_spi, s_pv_tmp);
                }
            }
        }

        // ── 自動聞き取り (Silero VAD 常時音声ストリーム) + バッテリー待機時スマート音声ゲート ──
        // 充電中(USB接続)は従来通り常時送信、非充電(バッテリー)待機時は無音中の無駄なWiFi連続送信を止めて
        // 声を検知した瞬間(<=32ms)に直前320msプリロール付きで即送信＋WiFi全速復帰（反応速度ゼロ低下！）
        if (on_battery && !is_sleeping && settings_get_handsfree() &&
            g_state == ROBOT_STATE_IDLE && !realtime_is_speaking()) {
            int gate_thr = (int)(ambient_avg + 3.5f);
            if (gate_thr < 9) gate_thr = 9;
            if (level >= gate_thr) {
                bat_voice_gate_until_ms = now_ms + 4000;
            }
        }
        bool bat_gate_open = !on_battery ||
                             (g_state == ROBOT_STATE_LISTENING_AUTO) ||
                             (now_ms < bat_voice_gate_until_ms);

        bool auto_stream_on = !is_sleeping &&
                              settings_get_handsfree() &&
                              realtime_is_connected() &&
                              !settings_is_open() &&
                              (g_state == ROBOT_STATE_IDLE || g_state == ROBOT_STATE_LISTENING_AUTO) &&
                              !realtime_is_speaking() &&
                              bat_gate_open;

        // バッテリー待機中の音声ゲート開放瞬間: WiFi を即全速化し、320ms プリロールを先行送信して語頭欠けゼロ！
        if (auto_stream_on && !prev_auto_stream_on && on_battery) {
            wifi_set_power_save(false);
            size_t pre_n = audio_get_preroll(s_preroll_tmp, PREROLL_SAMPLES);
            if (pre_n > 0) {
                realtime_feed_stream_pcm(s_preroll_tmp, pre_n);
            }
        }
        prev_auto_stream_on = auto_stream_on;
        audio_set_stream_callback(auto_stream_on ? realtime_feed_stream_pcm : NULL);

        // バッテリー非充電時の完全静穏待機中のみ WiFi Modem Sleep (MIN_MODEM) を有効化
        bool wifi_ps_ok = on_battery &&
                          (g_state == ROBOT_STATE_IDLE) &&
                          !realtime_is_speaking() &&
                          !auto_stream_on &&
                          !settings_is_open();
        wifi_set_power_save(wifi_ps_ok);

        // ── 環境ノイズ適応 (無音時のみ緩やかに追従し、発話で閾値が上がらないように保護) ──
        if (g_state == ROBOT_STATE_IDLE && !realtime_is_speaking() && level < (int)ambient_avg + 8) {
            ambient_avg = 0.985f * ambient_avg + 0.015f * (float)level;
            if (ambient_avg < 5.0f)  ambient_avg = 5.0f;
            if (ambient_avg > 50.0f) ambient_avg = 50.0f;
        }
        (void)vad_onset_cnt;

        // デバッグログ (約2秒ごと)
        if (++log_counter >= 120) {
            log_counter = 0;
            ESP_LOGI(TAG, "st=%d ws=%d bat=%d%%(%s) ps=%d mic=%d amb=%.1f free_dram=%u free_psram=%u",
                     (int)g_state, realtime_is_connected() ? 1 : 0,
                     last_bat_pct, on_battery ? "BAT" : "CHG/USB",
                     wifi_ps_ok ? 1 : 0, level, ambient_avg,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        }

        // ── 顔描画 (設定パネル表示中はスキップ、テスト用音量バーは非表示) ──
        if (!settings_is_open()) {

            // リアルタイム時刻表示の1分ごと省電力更新 (JST HH:MM のみ、未同期→同期完了時も即反映)
            time_t cur_ts = 0;
            time(&cur_ts);
            int64_t cur_min = (cur_ts > 1700000000) ? ((int64_t)cur_ts / 60) : -1;
            if (cur_min != last_clock_min) {
                last_clock_min = cur_min;
                draw_current_clock(lcd_spi);
            }

            // エッジ・フェイルセーフ スケジューラ監視 (500msごと: オフラインやサーバー障害時も確実に発火!)
            if ((now_ms - last_sched_poll_ms) >= 500 && cur_ts > 1700000000 && !realtime_is_speaking()) {
                last_sched_poll_ms = now_ms;
                sched_edge_due_t due;
                if (scheduler_edge_poll_due((int64_t)cur_ts, realtime_is_connected(), is_sleeping, &due)) {
                    if (!due.is_hourly && is_sleeping) {
                        settings_set_sleep(false);
                        display_clear_sleeping(lcd_spi);
                        is_sleeping = false;
                    }
                    display_draw_rec_indicator(lcd_spi, false);
                    display_clear_thinking(lcd_spi);
                    display_clear_listening(lcd_spi);
                    strncpy(g_response_text, due.message, sizeof(g_response_text) - 1);
                    g_response_text[sizeof(g_response_text) - 1] = '\0';
                    g_speech_duration_ms = 2400;
                    g_happy_emotion = true;
                    g_mood = DISPLAY_MOOD_HAPPY;
                    g_mood_until_ms = now_ms + 8000;
                    g_scene = due.is_hourly ? DISPLAY_SCENE_NONE : DISPLAY_SCENE_CELEBRATE;
                    g_scene_until_ms = 0;
                    balloon_cleared = false;
                    speech_scroll_pos = 0.0f;
                    last_speech_scroll_px = -1;
                    g_speaking_start_ms = now_ms;
                    offline_chime_active = true;
                    g_state = ROBOT_STATE_THINKING_VOICEVOX;
                    realtime_play_chime(due.is_hourly);
                }
            }

            // 稼働中タイマー / ストップウォッチのミニバッジ更新 (1秒ごと・シーン/おやすみ非干渉)
            if ((int64_t)cur_ts != last_badge_sec) {
                last_badge_sec = (int64_t)cur_ts;
                char btxt[16] = "";
                int bmode = (!is_sleeping && g_scene == DISPLAY_SCENE_NONE)
                    ? scheduler_edge_get_badge((int64_t)cur_ts, btxt, sizeof(btxt))
                    : 0;
                if (bmode != last_badge_mode || strcmp(btxt, last_badge_text) != 0) {
                    last_badge_mode = bmode;
                    strncpy(last_badge_text, btxt, sizeof(last_badge_text) - 1);
                    last_badge_text[sizeof(last_badge_text) - 1] = '\0';
                    if (!is_sleeping && g_scene == DISPLAY_SCENE_NONE) {
                        display_draw_timer_badge(lcd_spi, bmode, btxt);
                    }
                }
            }

            // サーバー接続ステータスアイコン更新 (Wi-Fi左: 灰×=未接続, 緑=自宅LAN, シアン=クラウド/WSS, 赤!=エラー)
            int cur_srv_mode = (g_state == ROBOT_STATE_ERROR) ? 3 : realtime_get_conn_mode();
            if (cur_srv_mode != last_srv_mode) {
                last_srv_mode = cur_srv_mode;
                display_draw_server_icon(lcd_spi, cur_srv_mode);
            }

            // カメラ使用中ステータスアイコン (サーバーアイコンの左隣: 実際にカメラ撮影している間だけ表示!)
            int cur_cam_status = is_sleeping ? 0 : realtime_get_camera_status();
            if (cur_cam_status != last_cam_status) {
                last_cam_status = cur_cam_status;
                display_draw_camera_icon(lcd_spi, cur_cam_status);
            }

            // サーバー接続完了・切断・再接続完了のオフライン内蔵音声＆吹き出し通知
            bool cur_srv_conn = realtime_is_connected();
            if (cur_srv_conn) {
                srv_disc_since_ms = 0;
                if (!srv_was_connected) {
                    srv_was_connected = true;
                    if (!is_sleeping && !realtime_is_speaking() && g_state == ROBOT_STATE_IDLE) {
                        if (!srv_ever_connected) {
                            srv_ever_connected = true;
                            system_voice_play_wifi(lcd_spi, SYS_VOICE_SRV_CONNECTED, "サーバー接続完了！");
                        } else {
                            system_voice_play_wifi(lcd_spi, SYS_VOICE_SRV_RECONNECTED, "サーバー再接続完了");
                        }
                        vTaskDelay(pdMS_TO_TICKS(350));
                        display_draw_balloon(lcd_spi, NULL);
                    } else {
                        srv_ever_connected = true;
                    }
                }
            } else {
                // 歌唱・発話・聞き取り・考え中などサーバー依存タスク実行中に切断されたら即中止してノーマル顔(待機)へ戻す!
                if (!offline_chime_active && (g_state != ROBOT_STATE_IDLE || g_face_reg_ui_active) && g_state != ROBOT_STATE_ERROR) {
                    ESP_LOGW(TAG, "Server disconnected during task (state=%d) -> resetting to normal IDLE face", (int)g_state);
                    realtime_abort_playback();
                    g_state = ROBOT_STATE_IDLE;
                    g_lip_sync_active = false;
                    g_happy_emotion = false;
                    g_pending_sleep = false;
                    g_mood = DISPLAY_MOOD_NORMAL;
                    g_mood_until_ms = 0;
                    g_scene = DISPLAY_SCENE_NONE;
                    g_scene_until_ms = 0;
                    if (g_acchi_look_dir > 0) {
                        servo_center(360);
                    }
                    g_janken_ui_active = false;
                    g_face_reg_ui_active = false;
                    g_acchi_look_dir = 0;
                    g_acchi_look_until_ms = 0;
                    display_set_game_ui_mode(0);
                    g_response_text[0] = '\0';
                    g_status_msg[0] = '\0';
                    g_status_is_blue = false;
                    last_status_shown[0] = '\0';
                    last_status_is_blue = false;
                    speech_scroll_pos = 0.0f;
                    last_speech_scroll_px = -1;
                    balloon_cleared = false;
                    g_speaking_start_ms = 0;
                    smooth_mouth = 0;
                    last_mouth_open = -1;
                    blinking = false;
                    last_blink_ms = now_ms;
                    blue_caption_reset();
                    display_clear_thinking(lcd_spi);
                    display_clear_listening(lcd_spi);
                    display_clear_scene(lcd_spi);
                    display_clear_janken_ui(lcd_spi);
                    display_clear_janken_meebo_hand(lcd_spi);
                    display_clear_acchi_look(lcd_spi);
                    display_draw_rec_indicator(lcd_spi, false);
                    display_draw_face_full(lcd_spi, 100);
                    draw_current_clock(lcd_spi);
                    display_draw_server_icon(lcd_spi, 0);
                    last_srv_mode = 0;
                    last_cam_status = 0;
                    display_draw_wifi_icon(lcd_spi, wifi_is_connected() ? 2 : 0, 0);
                    display_draw_battery_icon(lcd_spi, last_bat_pct, last_bat_chg, last_bat_vbus, last_bat_pres);

                    if (srv_was_connected) {
                        srv_was_connected = false;
                        srv_disc_since_ms = 0;
                        if (wifi_is_connected() && !is_sleeping) {
                            system_voice_play_wifi(lcd_spi, SYS_VOICE_SRV_DISCONNECTED, "サーバー切断");
                            vTaskDelay(pdMS_TO_TICKS(450));
                            display_draw_balloon(lcd_spi, NULL);
                        }
                    }
                } else if (srv_was_connected) {
                    if (srv_disc_since_ms == 0) {
                        srv_disc_since_ms = now_ms;
                    } else if ((now_ms - srv_disc_since_ms) >= 1500) {
                        srv_was_connected = false;
                        srv_disc_since_ms = 0;
                        // Wi-Fi 自体が切れたときは wifi.c が案内するため、Wi-Fi 接続中のサーバー切断のみ音声案内
                        if (wifi_is_connected() && !is_sleeping && g_state != ROBOT_STATE_ERROR) {
                            display_draw_server_icon(lcd_spi, 0);
                            last_srv_mode = 0;
                            system_voice_play_wifi(lcd_spi, SYS_VOICE_SRV_DISCONNECTED, "サーバー切断");
                            vTaskDelay(pdMS_TO_TICKS(500));
                            display_draw_balloon(lcd_spi, NULL);
                        }
                    }
                }
            }

            // バッテリー残量＆充電ケーブル挿抜の高速ポーリング (1.5秒ごと → 抜き差しで即サンダーマーク切替)
            if ((now_ms - last_bat_poll_ms) >= 1500) {
                last_bat_poll_ms = now_ms;
                board_battery_t bat;
                if (board_read_battery(&bat)) {
                    if (bat.pct != last_bat_pct || bat.charging != last_bat_chg ||
                        bat.vbus_present != last_bat_vbus || bat.battery_present != last_bat_pres) {
                        last_bat_pct = bat.pct;
                        last_bat_chg = bat.charging;
                        last_bat_vbus = bat.vbus_present;
                        last_bat_pres = bat.battery_present;
                        display_draw_battery_icon(lcd_spi, bat.pct, bat.charging,
                                                  bat.vbus_present, bat.battery_present);
                    }
                }
            }

            // 対話型「顔登録モード」中は通常顔・吹き出し描画を止め、ライブプレビュー＆ボタンを維持
            if (g_face_reg_ui_active) {
                if (g_state == ROBOT_STATE_THINKING_VOICEVOX && !realtime_is_speaking() &&
                    (now_ms - g_speaking_start_ms) > 400) {
                    g_state = ROBOT_STATE_IDLE;
                }
            } else {
            // おやすみモード中: すやすや寝顔＋Zzz を描画（通常アニメ・気分・シーンはすべて一時停止）
            if (is_sleeping && g_state == ROBOT_STATE_IDLE) {
                servo_set_sleep_pose(true);
                display_clear_thinking(lcd_spi);
                display_clear_listening(lcd_spi);
                display_clear_mood(lcd_spi);
                display_clear_scene(lcd_spi);
                display_clear_petting(lcd_spi);
                display_clear_janken_ui(lcd_spi);
                display_clear_janken_meebo_hand(lcd_spi);
                display_clear_acchi_look(lcd_spi);
                g_janken_ui_active = false;
                g_acchi_look_dir = 0;
                g_acchi_look_until_ms = 0;
                display_set_game_ui_mode(0);
                g_mood = DISPLAY_MOOD_NORMAL;
                g_scene = DISPLAY_SCENE_NONE;
                display_draw_sleeping(lcd_spi, now_ms);
            } else {
                servo_set_sleep_pose(false);
                display_clear_sleeping(lcd_spi);
            }

            // シーン・気分タイマーの自動終了管理 (発話中・吹き出し表示中は絶対に途中終了しない!)
            if (g_scene != DISPLAY_SCENE_NONE && g_scene_until_ms > 0 && now_ms >= g_scene_until_ms &&
                g_state == ROBOT_STATE_IDLE && !g_balloon_active && !realtime_is_speaking()) {
                g_scene = DISPLAY_SCENE_NONE;
                g_scene_until_ms = 0;
                display_clear_scene(lcd_spi);
            }
            if (g_mood != DISPLAY_MOOD_NORMAL && g_mood_until_ms > 0 && now_ms >= g_mood_until_ms &&
                g_state == ROBOT_STATE_IDLE && !g_petting_now) {
                g_mood = DISPLAY_MOOD_NORMAL;
                g_mood_until_ms = 0;
                display_clear_mood(lcd_spi);
            }

            // 考え中・聞き取り中状態から抜けたら専用アニメ状態をリセット
            // 次の表情が専用アニメ(笑顔/泣き/怒り/ネット検索/あっち向いてホイ/台風)なら
            // ノーマル顔を一瞬挟まずにそのまま次の表情へ滑らか遷移させる!
            bool restore_normal_face =
                (g_state != ROBOT_STATE_WEB_SEARCH) &&
                (g_acchi_look_dir == 0) &&
                (g_scene != DISPLAY_SCENE_TYPHOON) &&
                (g_mood == DISPLAY_MOOD_NORMAL);
            if (g_state != ROBOT_STATE_THINKING_GEMINI) {
                display_clear_thinking_ex(lcd_spi, restore_normal_face);
                if (!restore_normal_face) g_last_eye_open = -1;
            }
            if (g_state != ROBOT_STATE_LISTENING_AUTO && g_state != ROBOT_STATE_RECORDING) {
                display_clear_listening_ex(lcd_spi, restore_normal_face);
                if (!restore_normal_face) g_last_eye_open = -1;
            }
            // 考え中・聞き取り中・ネット検索中・エラー時は気分目の上書きを一時解除して専用アニメを優先
            // (涙/💢/音符のみ掃除し、ノーマル顔を一瞬挟まず直接次のアニメへ移行!)
            if (g_state == ROBOT_STATE_THINKING_GEMINI || g_state == ROBOT_STATE_LISTENING_AUTO ||
                g_state == ROBOT_STATE_RECORDING || g_state == ROBOT_STATE_WEB_SEARCH ||
                g_state == ROBOT_STATE_ERROR) {
                bool restore_err = (g_state == ROBOT_STATE_ERROR || g_state == ROBOT_STATE_RECORDING);
                display_clear_mood_ex(lcd_spi, restore_err);
                if (!restore_err) g_last_eye_open = -1;
            }
            // イベント・天気・時間帯シーン演出 (IDLE / 発話中に背景＆演出を描画)
            if (g_scene != DISPLAY_SCENE_NONE &&
                (g_state == ROBOT_STATE_IDLE || g_state == ROBOT_STATE_THINKING_VOICEVOX)) {
                display_draw_scene(lcd_spi, g_scene, now_ms);
            }

            // 吹き出し表示中のリアルタイム口パク (実音声 RMS + スムージング)
            int target_mouth = 0;
            if (g_balloon_active && (g_lip_sync_active || g_state == ROBOT_STATE_WEB_SEARCH) && g_speaking) {
                target_mouth = g_mouth_open_pct;
                // 話している間は最小限の動きも保って可愛く
                if (target_mouth < 15) {
                    float lip_phase = (float)(now_ms % 500) / 500.0f * 2.0f * (float)M_PI;
                    target_mouth = (int)((sinf(lip_phase) * 0.5f + 0.5f) * 30.0f);
                }
            }
            // なめらか追従
            smooth_mouth = (smooth_mouth * 2 + target_mouth * 3) / 5;
            if (smooth_mouth < 3 && target_mouth == 0) smooth_mouth = 0;

            if ((g_state == ROBOT_STATE_THINKING_VOICEVOX || g_state == ROBOT_STATE_ERROR) &&
                g_mood != DISPLAY_MOOD_WHISTLE && g_acchi_look_dir == 0 &&
                happy_hold_until_ms == 0 && abs(smooth_mouth - last_mouth_open) >= 3) {
                last_mouth_open = smooth_mouth;
                display_draw_mouth_open(lcd_spi, smooth_mouth);
            }

            // 笑顔余韻の終了チェック
            if (happy_hold_until_ms > 0 && now_ms >= happy_hold_until_ms) {
                happy_hold_until_ms = 0;
                display_draw_mouth(lcd_spi, false);
                last_mouth_open = 0;
            }

            if (g_state != ROBOT_STATE_THINKING_GEMINI && g_state != ROBOT_STATE_THINKING_VOICEVOX) {
                last_status_shown[0] = '\0';
                last_status_is_blue = false;
            }
            if (g_state == ROBOT_STATE_IDLE || g_state == ROBOT_STATE_THINKING_VOICEVOX || g_state == ROBOT_STATE_ERROR) {
                if (g_listening_has_text || g_status_is_blue) {
                    blue_caption_reset();
                }
                g_listening_has_text = false;
                g_status_is_blue = false;
            }
            if (g_state != ROBOT_STATE_ERROR) {
                err_start_ms = 0;
            }
            if (g_state != ROBOT_STATE_THINKING_VOICEVOX) {
                display_clear_singing_notes(lcd_spi);
            }
            if (g_state != ROBOT_STATE_WEB_SEARCH) {
                display_clear_web_search_ex(lcd_spi, restore_normal_face);
                if (!restore_normal_face) g_last_eye_open = -1;
            }
            if (g_acchi_look_dir > 0) {
                int64_t look_elapsed = now_ms - g_acchi_look_start_ms;
                bool speech_finished_enough = (g_state == ROBOT_STATE_IDLE && !realtime_is_speaking() && look_elapsed >= 1300);
                bool other_state_interrupt = (g_state != ROBOT_STATE_THINKING_VOICEVOX &&
                                              g_state != ROBOT_STATE_IDLE &&
                                              !(g_state == ROBOT_STATE_THINKING_GEMINI && look_elapsed < 900));
                if (now_ms >= g_acchi_look_until_ms || speech_finished_enough || other_state_interrupt) {
                    g_acchi_look_dir = 0;
                    g_acchi_look_until_ms = 0;
                    g_acchi_servo_off_home = false;
                    display_clear_acchi_look(lcd_spi);
                    display_clear_janken_meebo_hand(lcd_spi);
                    // 次のカメラ対戦で顔・手が確実に映るよう毎回必ずホームポジションへ戻す!
                    servo_center(320);
                    g_acchi_recenter_until_ms = now_ms + 360;
                }
            } else if (g_acchi_servo_off_home) {
                // look_dir が別経路でクリアされても絶対にホームポジションへ戻すフェイルセーフ
                g_acchi_servo_off_home = false;
                servo_center(320);
                g_acchi_recenter_until_ms = now_ms + 360;
            }

            // ── 状態別アニメーション ──
            if (g_state == ROBOT_STATE_THINKING_GEMINI) {
                if (g_status_is_blue) {
                    // 青字の認識内容: なめらかタイプ更新＋長文は先頭から末尾まで全文スクロール!
                    blue_caption_tick(lcd_spi, now_ms, dt, true);
                } else if (strcmp(last_status_shown, g_status_msg) != 0 || last_status_is_blue != g_status_is_blue) {
                    strncpy(last_status_shown, g_status_msg, sizeof(last_status_shown) - 1);
                    last_status_shown[sizeof(last_status_shown) - 1] = '\0';
                    last_status_is_blue = g_status_is_blue;
                    display_draw_balloon_colored(lcd_spi, g_status_msg, COLOR_BLACK);
                }
                // 上目づかいのジト目(半目) + 連動ほっぺた + 「うーん…」波口 (ちらつきゼロ一括転送)
                display_draw_thinking(lcd_spi, now_ms);

                // サーバー応答タイムアウト保護 (35秒・keepalive受信で自動延長) -> サーバーエラーとして内蔵音声でお知らせ
                if ((now_ms - thinking_start_ms) > 35000) {
                    ESP_LOGW(TAG, "Thinking timeout -> ERROR (playing embedded error voice)");
                    display_clear_thinking(lcd_spi);
                    strncpy(g_error_msg, ERROR_VOICE_FALLBACK_TEXT, sizeof(g_error_msg) - 1);
                    g_error_msg[sizeof(g_error_msg) - 1] = '\0';
                    err_start_ms = 0;
                    g_state = ROBOT_STATE_ERROR;
                }
            }
            else if (g_state == ROBOT_STATE_WEB_SEARCH) {
                // インターネット検索中アニメーション (回転地球儀🌐 + スキャン虫眼鏡🔍 + ミーボ本来の可愛い目 + 口パク)
                int ws_mouth = realtime_is_speaking() ? smooth_mouth : -1;
                display_draw_web_search(lcd_spi, now_ms, ws_mouth);

                // 吹き出し文字が 280px を超える場合は欠けずに滑らかスクロール表示!
                int ws_tw = (int)get_utf8_char_count(g_web_search_text) * (8 * FONT_SCALE);
                if (ws_tw > 280) {
                    int loop_w = 280 + ws_tw;
                    g_ws_scroll_pos += dt * 75.0f;
                    if (g_ws_scroll_pos >= (float)loop_w) g_ws_scroll_pos = 0.0f;
                    int spx = (int)g_ws_scroll_pos;
                    if (spx != g_ws_last_scroll_px) {
                        g_ws_last_scroll_px = spx;
                        display_draw_scroll_text(lcd_spi, g_web_search_text, spx, COLOR_LISTEN_BLUE);
                    }
                }

                // サーバー応答タイムアウト保護 (18秒)
                if ((now_ms - thinking_start_ms) > 18000) {
                    ESP_LOGW(TAG, "Web search timeout -> IDLE");
                    display_clear_web_search(lcd_spi);
                    display_draw_balloon(lcd_spi, NULL);
                    g_state = ROBOT_STATE_IDLE;
                }
            }
            else if (g_state == ROBOT_STATE_THINKING_VOICEVOX) {
                if (!balloon_cleared) {
                    balloon_cleared = true;
                    display_draw_balloon(lcd_spi, "");
                    // 発話開始時に1文字目が中央付近からすぐ読める初期オフセット (140px)
                    speech_scroll_pos = (g_speech_duration_ms > 0) ? 140.0f : 0.0f;
                    last_scroll_vel = 85.0f;
                    last_speech_scroll_px = -1;
                    g_lip_sync_active = true;
                    display_set_tilt_state(0);
                    // 発話開始時に無条件でノーマル顔を描かず、即座にターゲット表情を描画!
                    if (g_acchi_look_dir > 0) {
                        display_draw_acchi_look(lcd_spi, g_acchi_look_dir, g_acchi_look_role, g_acchi_look_res, now_ms, smooth_mouth);
                    } else if (g_scene == DISPLAY_SCENE_TYPHOON) {
                        // 台風シーンは渦巻き目を維持
                    } else if (g_mood != DISPLAY_MOOD_NORMAL) {
                        bool mouth_busy = (g_mood == DISPLAY_MOOD_WHISTLE) ? false : g_lip_sync_active;
                        display_draw_mood(lcd_spi, g_mood, now_ms, mouth_busy);
                    } else {
                        robot_update_eyes(lcd_spi, 100);
                    }
                }

                if (!realtime_is_speaking() && (now_ms - g_speaking_start_ms) > 400) {
                    g_lip_sync_active = false;
                }

                size_t char_count = get_utf8_char_count(g_response_text);
                int text_w = (int)char_count * (8 * FONT_SCALE);
                int loop_w = 280 + text_w;
                // カラオケ同期時は最後の文字が中央を過ぎて自然に消える位置で終了（余韻で急加速させない）
                int end_px = (g_speech_duration_ms > 0) ? (140 + text_w + 90) : loop_w;
                if (end_px > loop_w) end_px = loop_w;

                if (g_speech_duration_ms > 0) {
                    // カラオケ連動スクロール: 実スピーカー再生経過時間 (played_ms / total_ms) に同期し、
                    // いま歌っている・読んでいる箇所が常に吹き出し中央に来るよう追従！
                    if (realtime_is_speaking()) {
                        int played_ms = realtime_get_played_ms();
                        float progress = (float)played_ms / (float)g_speech_duration_ms;
                        if (progress < 0.0f) progress = 0.0f;
                        if (progress > 1.0f) progress = 1.0f;
                        float target_px = 140.0f + progress * (float)text_w;
                        if (target_px > speech_scroll_pos) {
                            // 急ジャンプを防ぎつつ滑らかにターゲットへ追従
                            float diff = target_px - speech_scroll_pos;
                            float step = diff * 0.22f;
                            if (step < dt * 15.0f) step = dt * 15.0f;
                            if (step > diff) step = diff;
                            speech_scroll_pos += step;
                            if (dt > 0.001f) {
                                float inst_vel = step / dt;
                                if (inst_vel < 55.0f)  inst_vel = 55.0f;
                                if (inst_vel > 125.0f) inst_vel = 125.0f;
                                last_scroll_vel = 0.85f * last_scroll_vel + 0.15f * inst_vel;
                            }
                        }
                    } else {
                        // 音声再生終了後: 急加速(220px/s)せず、再生中と同じ一定速度のまま滑らかに閉じ切る！
                        speech_scroll_pos += dt * last_scroll_vel;
                    }
                    if (speech_scroll_pos > (float)end_px) speech_scroll_pos = (float)end_px;
                } else {
                    const float scroll_speed = 105.0f;
                    speech_scroll_pos += dt * scroll_speed;
                    if (speech_scroll_pos > (float)end_px) speech_scroll_pos = (float)end_px;
                }

                // 歌唱判定: 「♪」で始まる発話は歌詞を鮮やかなベリーピンク表示＋音符アニメーション!
                bool is_singing = (strncmp(g_response_text, "\xE2\x99\xAA", 3) == 0);
                display_set_singing_notes(is_singing);

                int scroll_px = (int)speech_scroll_pos;
                if (scroll_px != last_speech_scroll_px) {
                    last_speech_scroll_px = scroll_px;
                    display_draw_scroll_text(lcd_spi, g_response_text, scroll_px,
                                             is_singing ? COLOR_SING_PINK : COLOR_BLACK);
                }

                // 音声再生終了 かつ 吹き出しスクロール完了 → IDLE
                if (!realtime_is_speaking() && speech_scroll_pos >= (float)end_px) {
                    display_clear_singing_notes(lcd_spi);
                    balloon_cleared = false;
                    last_speech_scroll_px = -1;
                    speech_scroll_pos = 0.0f;
                    g_lip_sync_active = false;
                    smooth_mouth = 0;
                    last_mouth_open = 0;
                    display_draw_balloon(lcd_spi, NULL);
                    g_speaking_start_ms = 0;
                    // 発話連動シーンはしゃべり終わって吹き出しが消えるタイミングで綺麗に終了
                    if (g_scene != DISPLAY_SCENE_NONE && g_scene_until_ms == 0) {
                        g_scene = DISPLAY_SCENE_NONE;
                        display_clear_scene(lcd_spi);
                    }
                    if (g_mood == DISPLAY_MOOD_WHISTLE) {
                        g_mood = DISPLAY_MOOD_HAPPY;
                    }
                    // 発話後は数秒だけ余韻を残して自動的に通常のまばたき顔へ戻る
                    if (g_mood == DISPLAY_MOOD_HAPPY) {
                        g_mood_until_ms = now_ms + 3200;
                    } else if (g_mood == DISPLAY_MOOD_SAD || g_mood == DISPLAY_MOOD_ANGRY) {
                        g_mood_until_ms = now_ms + 6500;
                    }
                    if (g_happy_emotion && g_mood == DISPLAY_MOOD_NORMAL) {
                        display_draw_mouth(lcd_spi, true);
                        happy_hold_until_ms = now_ms + 900;
                        g_happy_emotion = false;
                    } else if (g_mood == DISPLAY_MOOD_NORMAL) {
                        display_draw_mouth(lcd_spi, false);
                    }
                    g_state = ROBOT_STATE_IDLE;
                    offline_chime_active = false;
                    if (g_pending_sleep) {
                        g_pending_sleep = false;
                        settings_set_sleep(true);
                    }
                } else {
                    if (g_scene != DISPLAY_SCENE_NONE) {
                        // クリスマス・誕生日等のシーン中: render_side_strip 内で雪/紙吹雪の上へ音符も自動1パス合成!
                    } else if (is_singing) {
                        // 通常曲の歌唱中: 左右サイドマージンにカラフルな音符 ♪/♫ をふわふわ描画!
                        display_draw_singing_notes(lcd_spi, now_ms);
                    }
                    if (g_acchi_look_dir > 0) {
                        display_draw_acchi_look(lcd_spi, g_acchi_look_dir, g_acchi_look_role, g_acchi_look_res,
                                                now_ms, g_lip_sync_active ? smooth_mouth : -1);
                    } else if (g_scene == DISPLAY_SCENE_TYPHOON) {
                        // 台風シーンは渦巻き目を維持
                    } else if (g_mood != DISPLAY_MOOD_NORMAL) {
                        // 口笛中はすぼめ口優先、食事シーンの非発話時はもぐもぐ口優先！
                        bool eat_mouth = (g_scene == DISPLAY_SCENE_EATING && !g_lip_sync_active);
                        bool mouth_busy = (g_mood == DISPLAY_MOOD_WHISTLE) ? false : (g_lip_sync_active || eat_mouth);
                        display_draw_mood(lcd_spi, g_mood, now_ms, mouth_busy);
                        if (eat_mouth) {
                            display_draw_eating_mouth(lcd_spi, now_ms);
                        }
                    } else {
                        robot_update_eyes(lcd_spi, 100);
                        if (g_scene == DISPLAY_SCENE_EATING && !g_lip_sync_active) {
                            display_draw_eating_mouth(lcd_spi, now_ms);
                        }
                    }
                }
            }
            else if (g_state == ROBOT_STATE_ERROR) {
                static float err_scroll_pos = 0.0f;
                static int last_err_scroll_px = -1;

                if (err_start_ms == 0) {
                    err_start_ms = now_ms;
                    last_err_scroll_px = -1;
                    err_scroll_pos = 140.0f;
                    if (g_scene != DISPLAY_SCENE_NONE && g_scene_until_ms == 0) {
                        g_scene = DISPLAY_SCENE_NONE;
                        display_clear_scene(lcd_spi);
                    }
                    display_clear_thinking(lcd_spi);
                    display_clear_listening(lcd_spi);
                    display_set_tilt(false);
                    display_draw_mouth(lcd_spi, false);
                    display_draw_balloon(lcd_spi, "");
                    // 予め本体フラッシュに内蔵したずんだもん音声をオフライン再生＋口パク連動
                    g_lip_sync_active = true;
                    realtime_play_adpcm(k_error_voice_adpcm, ERROR_VOICE_NUM_SAMPLES, ERROR_VOICE_SAMPLE_RATE);
                }

                if (!realtime_is_speaking() && (now_ms - err_start_ms) > 500) {
                    g_lip_sync_active = false;
                }

                robot_update_eyes(lcd_spi, 45);

                size_t char_count = get_utf8_char_count(g_error_msg);
                int text_w = (int)char_count * (8 * FONT_SCALE);
                int loop_w = 280 + text_w;
                int end_px = 140 + text_w + 90;
                if (end_px > loop_w) end_px = loop_w;

                if (realtime_is_speaking() && ERROR_VOICE_DURATION_MS > 0) {
                    int played_ms = realtime_get_played_ms();
                    float progress = (float)played_ms / (float)ERROR_VOICE_DURATION_MS;
                    if (progress < 0.0f) progress = 0.0f;
                    if (progress > 1.0f) progress = 1.0f;
                    float target_px = 140.0f + progress * (float)text_w;
                    if (target_px > err_scroll_pos) {
                        float step = (target_px - err_scroll_pos) * 0.25f;
                        if (step < dt * 20.0f) step = dt * 20.0f;
                        if (err_scroll_pos + step > target_px) err_scroll_pos = target_px;
                        else err_scroll_pos += step;
                    }
                } else {
                    err_scroll_pos += dt * 115.0f;
                }
                if (err_scroll_pos > (float)end_px) err_scroll_pos = (float)end_px;

                int scroll_px = (int)err_scroll_pos;
                if (char_count > 0 && scroll_px != last_err_scroll_px) {
                    last_err_scroll_px = scroll_px;
                    display_draw_scroll_text(lcd_spi, g_error_msg, scroll_px, COLOR_BLACK);
                }

                // 音声再生終了 かつ スクロール完了（または最大10秒保護）で IDLE へ復帰
                bool voice_done = !realtime_is_speaking() && (now_ms - err_start_ms) >= 600;
                bool scroll_done = (char_count == 0) || (err_scroll_pos >= (float)end_px);
                if ((voice_done && scroll_done) || (now_ms - err_start_ms) >= 10000) {
                    err_start_ms = 0;
                    last_err_scroll_px = -1;
                    err_scroll_pos = 0.0f;
                    g_lip_sync_active = false;
                    smooth_mouth = 0;
                    last_mouth_open = 0;
                    display_draw_mouth(lcd_spi, false);
                    display_draw_balloon(lcd_spi, NULL);
                    robot_update_eyes(lcd_spi, 100);
                    g_state = ROBOT_STATE_IDLE;
                }
            }
            else if (g_state == ROBOT_STATE_IDLE) {
                // じゃんけん/あっち向いてホイ中かつ吹き出し非表示時: 顔の下にタッチボタンを表示！
                if (!realtime_is_connected() && g_janken_ui_active) {
                    if (g_acchi_look_dir > 0) {
                        servo_center(360);
                    }
                    g_janken_ui_active = false;
                    g_acchi_look_dir = 0;
                    g_acchi_look_until_ms = 0;
                    display_set_game_ui_mode(0);
                    display_clear_janken_ui(lcd_spi);
                    display_clear_janken_meebo_hand(lcd_spi);
                    display_clear_acchi_look(lcd_spi);
                } else if (g_janken_ui_active && !g_janken_ui_visible && !g_balloon_active && !is_sleeping) {
                    display_draw_janken_ui(lcd_spi, -1);
                }
                if (is_sleeping || g_petting_now) {
                    // おやすみ中・なでなで中はそれぞれの専用描画を維持
                } else if (g_acchi_look_dir > 0) {
                    // あっち向いてホイ: 顔向きアニメーションを維持
                    display_draw_acchi_look(lcd_spi, g_acchi_look_dir, g_acchi_look_role, g_acchi_look_res, now_ms, -1);
                } else if (g_scene == DISPLAY_SCENE_TYPHOON) {
                    // 台風シーン中はぐるぐる目を維持
                } else if (g_scene == DISPLAY_SCENE_EATING) {
                    // 食事シーン中: ニコニコ笑顔目＋「あーん→ぱくっ→もぐもぐ」食べる口アニメーション!
                    display_draw_mood(lcd_spi, (g_mood != DISPLAY_MOOD_NORMAL) ? g_mood : DISPLAY_MOOD_HAPPY, now_ms, true);
                    display_draw_eating_mouth(lcd_spi, now_ms);
                } else if (g_mood != DISPLAY_MOOD_NORMAL) {
                    // 気分に応じた表情アニメーション (可愛い笑顔 / 涙 / 怒り💢 / 口笛♪)
                    display_draw_mood(lcd_spi, g_mood, now_ms, false);
                } else {
                    // 通常時のまばたき (既存ロジック完全維持)
                    if (!blinking && (now_ms - last_blink_ms) > BLINK_INTERVAL_MS) {
                        blinking = true;
                        blink_start_ms = now_ms;
                    }
                    if (blinking) {
                        int elapsed = (int)(now_ms - blink_start_ms);
                        int eye_open;
                        if (elapsed < BLINK_CLOSE_MS)
                            eye_open = 100 - (elapsed * 100 / BLINK_CLOSE_MS);
                        else if (elapsed < BLINK_CLOSE_MS + BLINK_OPEN_MS)
                            eye_open = (elapsed - BLINK_CLOSE_MS) * 100 / BLINK_OPEN_MS;
                        else {
                            eye_open = 100;
                            blinking = false;
                            last_blink_ms = now_ms;
                        }
                        if (eye_open < 0) eye_open = 0;
                        if (eye_open > 100) eye_open = 100;
                        robot_update_eyes(lcd_spi, eye_open);
                    }
                }
            }
            else if (g_state == ROBOT_STATE_LISTENING_AUTO) {
                display_draw_listening(lcd_spi, now_ms, level);
                if (g_status_is_blue) {
                    blue_caption_tick(lcd_spi, now_ms, dt, false);
                }
                if (!realtime_is_connected()) {
                    display_draw_rec_indicator(lcd_spi, false);
                    display_clear_listening(lcd_spi);
                    display_draw_balloon(lcd_spi, NULL);
                    blue_caption_reset();
                    g_state = ROBOT_STATE_IDLE;
                }
            }
            else if (g_state == ROBOT_STATE_RECORDING) {
                int elapsed_ms = (int)(now_ms - recording_start_ms);
                display_draw_listening(lcd_spi, now_ms, level);
                if (g_status_is_blue) {
                    blue_caption_tick(lcd_spi, now_ms, dt, false);
                }

                // 無音検出による超高速発話終了 (650ms)
                int rec_dyn_silence = (int)(ambient_avg + (float)VAD_SILENCE_MARGIN);
                if (rec_dyn_silence < 22) rec_dyn_silence = 22;
                if (level >= rec_dyn_silence) {
                    rec_silence_start_ms = 0;
                    rec_has_speech = true;
                } else if (rec_has_speech && elapsed_ms >= 350) {
                    if (rec_silence_start_ms == 0) rec_silence_start_ms = now_ms;
                    if ((now_ms - rec_silence_start_ms) >= VAD_END_SILENCE_MS) {
                        ESP_LOGI(TAG, "Silence %dms -> end speech (%dms total)", VAD_END_SILENCE_MS, elapsed_ms);
                        stop_listening_and_send(lcd_spi, now_ms, &thinking_start_ms);
                    }
                } else if (!rec_has_speech && elapsed_ms >= 3000) {
                    // 3秒間発話なしならキャンセルして IDLE 復帰
                    audio_record_stop();
                    audio_set_pcm_callback(NULL);
                    realtime_barge_in();
                    display_draw_rec_indicator(lcd_spi, false);
                    display_draw_balloon(lcd_spi, NULL);
                    g_state = ROBOT_STATE_IDLE;
                }

                // 最長録音時間保護
                if (g_state == ROBOT_STATE_RECORDING && elapsed_ms >= VAD_MAX_SPEECH_MS) {
                    ESP_LOGI(TAG, "Max speech duration reached -> send");
                    stop_listening_and_send(lcd_spi, now_ms, &thinking_start_ms);
                }
            }

            } // end !g_face_reg_ui_active
        } // end !settings_is_open()

        // ── タッチ処理 (2フレーム連続デバウンスで単発EMI/静電スパイクを完全除去) ──
        int raw_tx = 0, raw_ty = 0;
        bool raw_touched = board_touch_read(&raw_tx, &raw_ty);
        static int  s_touch_hit_cnt = 0;
        static int  s_touch_miss_cnt = 0;
        static int  s_filt_tx = 0, s_filt_ty = 0;
        static bool s_filt_touched = false;

        if (raw_touched) {
            s_touch_miss_cnt = 0;
            if (s_touch_hit_cnt < 10) s_touch_hit_cnt++;
            if (s_touch_hit_cnt >= 2) {
                s_filt_tx = raw_tx;
                s_filt_ty = raw_ty;
                s_filt_touched = true;
            }
        } else {
            s_touch_hit_cnt = 0;
            if (s_filt_touched) {
                s_touch_miss_cnt++;
                // 実指操作時の1フレーム欠落のみ吸収、2フレーム非接触で確実にリリース判定
                if (s_touch_miss_cnt >= 2) {
                    s_filt_touched = false;
                }
            }
        }
        int tx = s_filt_tx;
        int ty = s_filt_ty;
        bool touched = s_filt_touched;

        if (settings_is_open()) {
            last_cam_status = 0;
            settings_handle_touch(lcd_spi, tx, ty, touched, was_touched);
            was_touched = touched;
            vTaskDelay(pdMS_TO_TICKS(LOOP_MS));
            continue;
        }

        // 顔登録モード中のタッチ操作: [とうろく] / [やめる]
        if (g_face_reg_ui_active) {
            if (touched && !was_touched) {
                int fhit = display_face_reg_hit_test(tx, ty);
                if (fhit == 1) {
                    ESP_LOGI(TAG, "Face reg UI: [とうろく] tapped");
                    display_draw_face_reg_ui(lcd_spi, g_face_reg_face_ok, "チェック中...", false);
                    realtime_request_face_register();
                } else if (fhit == 2) {
                    ESP_LOGI(TAG, "Face reg UI: [やめる] tapped");
                    g_face_reg_ui_active = false;
                    g_face_reg_face_ok = false;
                    g_face_reg_hint[0] = '\0';
                    camera_set_preview_enabled(false);
                    display_draw_face_full(lcd_spi, 100);
                    draw_current_clock(lcd_spi);
                    last_srv_mode = -1;
                    last_cam_status = -1;
                    realtime_send_face_reg_action("cancel");
                }
            }
            was_touched = touched;
            vTaskDelay(pdMS_TO_TICKS(LOOP_MS));
            continue;
        }

        // タッチ処理: 上端スワイプダウン=設定 / 右上アイコン=サーバー&Wi-Fi&電池 / じゃんけんボタン / 顔なでなで
        static int     s_tap_sx = 0, s_tap_sy = 0;
        static int     s_pet_prev_x = 0, s_pet_prev_y = 0;
        static int     s_pet_travel_px = 0;
        static int     s_pet_frames = 0;
        static int64_t s_touch_start_ms = 0;
        static bool    s_tap_moved = false;
        static bool    s_tap_settings_fired = false;
        static bool    s_sleep_wake_fired = false;
        static int     s_janken_pressed = -1;

        if (touched && !was_touched) {
            s_tap_sx = tx;
            s_tap_sy = ty;
            s_pet_prev_x = tx;
            s_pet_prev_y = ty;
            s_pet_travel_px = 0;
            s_pet_frames = 1;
            s_touch_start_ms = now_ms;
            s_tap_moved = false;
            s_tap_settings_fired = false;
            s_sleep_wake_fired = false;
            s_janken_pressed = -1;
            // じゃんけんタッチボタン押下判定 (即座にハイライト表示)
            if (g_janken_ui_visible && g_state == ROBOT_STATE_IDLE && !is_sleeping) {
                int jhit = display_janken_hit_test(tx, ty);
                if (jhit >= 0) {
                    s_janken_pressed = jhit;
                    display_draw_janken_ui(lcd_spi, jhit);
                }
            }
        }
        if (touched) {
            int dx = tx - s_tap_sx;
            int dy = ty - s_tap_sy;
            if (!s_tap_moved && (dx * dx + dy * dy) > 25 * 25)
                s_tap_moved = true;

            // 滑らかな指移動量のみを累積 (1フレームで 80px 超の異常ジャンプはEMIノイズとして無視)
            int sdx = tx - s_pet_prev_x;
            int sdy = ty - s_pet_prev_y;
            int step_px = (int)sqrtf((float)(sdx * sdx + sdy * sdy));
            if (step_px >= 2 && step_px <= 80) {
                s_pet_travel_px += step_px;
            }
            s_pet_prev_x = tx;
            s_pet_prev_y = ty;
            s_pet_frames++;

            // スワイプダウン: 上端(y<=30)から下方向 55px 以上で設定パネルを開く (おやすみ中でも開閉可能)
            if (!s_tap_settings_fired && s_tap_sy <= 30 && dy >= 55 &&
                g_state == ROBOT_STATE_IDLE) {
                s_tap_settings_fired = true;
                s_tap_moved = true;
                if (g_petting_now) {
                    g_petting_now = false;
                    display_clear_petting(lcd_spi);
                }
                display_clear_janken_ui(lcd_spi);
                display_clear_janken_meebo_hand(lcd_spi);
                g_acchi_look_dir = 0;
                g_acchi_look_until_ms = 0;
                display_clear_acchi_look(lcd_spi);
                settings_open(lcd_spi);
                was_touched = touched;
                vTaskDelay(pdMS_TO_TICKS(LOOP_MS));
                continue;
            }

            // おやすみモード中: 誤タッチでは起きず、1.2秒長押しで目を覚ます！
            if (is_sleeping) {
                if (!s_sleep_wake_fired && s_tap_sy > 30 && (now_ms - s_touch_start_ms) >= 1200) {
                    s_sleep_wake_fired = true;
                    settings_set_sleep(false);
                    display_clear_sleeping(lcd_spi);
                    g_mood = DISPLAY_MOOD_HAPPY;
                    g_mood_until_ms = now_ms + 3000;
                    ESP_LOGI(TAG, "Woke up from sleep by long press!");
                }
            }
            // 通常時: 顔エリアへの意図的な「なでなで」のみ発動 (起動直後4秒・単発誤タッチ完全除外!)
            // 140ms以上の継続タッチ、または 80ms以上かつ18px以上のなで操作で手アイコン＆ハート表示
            else if (now_ms > 4000 && s_janken_pressed < 0 &&
                     !(s_tap_sx >= 220 && s_tap_sy <= 30) && s_tap_sy > 30 &&
                     !(g_janken_ui_visible && s_tap_sy >= 170) &&
                     (g_state == ROBOT_STATE_IDLE || g_state == ROBOT_STATE_THINKING_VOICEVOX)) {
                int64_t hold_ms = now_ms - s_touch_start_ms;
                if (g_petting_now || hold_ms >= 140 || (hold_ms >= 80 && s_pet_travel_px >= 18)) {
                    g_petting_now = true;
                    display_draw_petting(lcd_spi, tx, ty, now_ms);
                }
            }
        }

        // 指を離した瞬間
        if (!touched && was_touched) {
            int64_t hold_ms = now_ms - s_touch_start_ms;
            if (s_janken_pressed >= 0) {
                static const char *const k_janken_hands[4]  = { "rock", "scissors", "paper", "quit" };
                static const char *const k_acchi_choices[5] = { "up", "down", "left", "right", "quit" };
                int chosen = s_janken_pressed;
                s_janken_pressed = -1;
                int ui_mode = display_get_game_ui_mode();
                int quit_idx = (ui_mode >= 2) ? 0 : ((ui_mode == 1) ? 4 : 3);
                const char *choice_str = (ui_mode >= 2) ? "quit" :
                    ((ui_mode == 1)
                        ? ((chosen >= 0 && chosen < 5) ? k_acchi_choices[chosen] : "quit")
                        : ((chosen >= 0 && chosen < 4) ? k_janken_hands[chosen]  : "quit"));
                ESP_LOGI(TAG, "Game touch button (mode=%d) -> %s", ui_mode, choice_str);
                if (chosen == quit_idx) {
                    if (g_acchi_look_dir > 0) {
                        servo_center(360);
                    }
                    g_janken_ui_active = false;
                    g_acchi_look_dir = 0;
                    g_acchi_look_until_ms = 0;
                    display_set_game_ui_mode(0);
                    display_clear_janken_ui(lcd_spi);
                    display_clear_janken_meebo_hand(lcd_spi);
                    display_clear_acchi_look(lcd_spi);
                } else {
                    display_draw_janken_ui(lcd_spi, -1);
                }
                if (realtime_is_connected()) {
                    realtime_send_janken_choice(choice_str);
                }
            } else if (g_petting_now) {
                g_petting_now = false;
                display_clear_petting(lcd_spi);
                // 実際に「なでなで」(32px以上のストローク＆240ms以上) または しっかり長押し(650ms以上)
                // したときだけ「くすぐったいよ〜」等の音声反応を発火！(誤反応・勝手な発話を完全防止)
                bool genuine_pet = ((s_pet_travel_px >= 32 && hold_ms >= 240) ||
                                    (hold_ms >= 650 && s_pet_frames >= 20));
                if (genuine_pet) {
                    g_mood = DISPLAY_MOOD_HAPPY;
                    g_mood_until_ms = now_ms + 3200;
                    if (realtime_is_connected() && (now_ms - g_last_pet_notify_ms) >= 6000 &&
                        g_state == ROBOT_STATE_IDLE) {
                        g_last_pet_notify_ms = now_ms;
                        ESP_LOGI(TAG, "Genuine pet confirmed (travel=%dpx, hold=%lldms, frames=%d)",
                                 s_pet_travel_px, (long long)hold_ms, s_pet_frames);
                        realtime_send_petted();
                    }
                } else {
                    ESP_LOGD(TAG, "Ignored brief/phantom touch (travel=%dpx, hold=%lldms, frames=%d)",
                             s_pet_travel_px, (long long)hold_ms, s_pet_frames);
                }
            } else if (!s_tap_moved && !s_tap_settings_fired && !s_sleep_wake_fired) {
                int sx = s_tap_sx;
                int sy = s_tap_sy;
                // サーバー/WiFi/バッテリーアイコン (右上: x>=220, y<=30) → 接続状態 + 実測バッテリー残量スクロール表示
                if (sx >= 220 && sy <= 30) {
                    char ssid_msg[128];
                    board_battery_t btmp;
                    char bat_part[32] = "";
                    if (board_read_battery(&btmp) && btmp.battery_present && btmp.pct >= 0) {
                        snprintf(bat_part, sizeof(bat_part), " BAT:%d%%%s", btmp.pct, btmp.charging ? "(CHG)" : "");
                    } else {
                        snprintf(bat_part, sizeof(bat_part), " USB");
                    }
                    const char *srv_lbl = realtime_is_cloud() ? "CLOUD" : (realtime_is_remote() ? "WSS" : "LAN");
                    if (wifi_is_connected()) {
                        snprintf(ssid_msg, sizeof(ssid_msg), "Wi-Fi:%s%s %s:%s",
                                 wifi_get_ssid(),
                                 bat_part,
                                 srv_lbl,
                                 realtime_is_connected() ? "OK" : "NG");
                    } else {
                        snprintf(ssid_msg, sizeof(ssid_msg), "Wi-Fi:Offline%s", bat_part);
                    }
                    g_lip_sync_active = false;
                    display_draw_balloon(lcd_spi, "");
                    int text_w = (int)strlen(ssid_msg) * (8 * FONT_SCALE);
                    int loop_w = 320 + text_w;
                    int64_t t0 = esp_timer_get_time() / 1000;
                    int last_px = -1;
                    while (1) {
                        int64_t elapsed = esp_timer_get_time() / 1000 - t0;
                        int scroll_px = (int)(elapsed * 150 / 1000);
                        if (scroll_px > loop_w) scroll_px = loop_w;
                        if (scroll_px != last_px) {
                            last_px = scroll_px;
                            display_draw_scroll_text(lcd_spi, ssid_msg, scroll_px, COLOR_BLACK);
                        }
                        vTaskDelay(pdMS_TO_TICKS(LOOP_MS));
                        if (scroll_px >= loop_w) break;
                    }
                    display_draw_balloon(lcd_spi, NULL);
                }
            }
        }

        was_touched = touched;
        // バッテリー駆動かつ完全静穏な静止待機中のみループ間隔を 32ms へ緩めて CPU/I2C 消費を半減
        // (タッチ・発声・まばたき・アニメ・USB接続時は即 16ms=60FPS へ復帰 → 反応速度ゼロ低下)
        bool quiet_bat_idle = on_battery &&
                              (g_state == ROBOT_STATE_IDLE) &&
                              !blinking && !touched && !g_petting_now &&
                              !realtime_is_speaking() && !auto_stream_on &&
                              (g_mood == DISPLAY_MOOD_NORMAL) &&
                              (g_scene == DISPLAY_SCENE_NONE) &&
                              !is_sleeping;
        vTaskDelay(pdMS_TO_TICKS(quiet_bat_idle ? 32 : LOOP_MS));
    }
}

void app_main(void)
{
    xTaskCreatePinnedToCore(robot_main_task, "robot_main_task", 16384, NULL, 5, NULL, 1);
}
