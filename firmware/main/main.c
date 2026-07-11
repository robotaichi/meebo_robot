#include "board.h"
#include "display.h"
#include "audio.h"
#include "wifi.h"
#include "gemini.h"
#include "settings.h"
#include "meebo_config.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <math.h>
#include <string.h>

static const char *TAG = "robot";

// ── 対話状態定義とバックグラウンドタスク (Phase 3 拡張) ──
typedef enum {
    ROBOT_STATE_IDLE,
    ROBOT_STATE_RECORDING,
    ROBOT_STATE_THINKING_GEMINI,
    ROBOT_STATE_THINKING_VOICEVOX,
    ROBOT_STATE_SPEAKING,
    ROBOT_STATE_ERROR
} robot_state_t;

// UTF-8 文字列の文字数をカウントする
static size_t get_utf8_char_count(const char *str)
{
    size_t count = 0;
    size_t i = 0;
    while (str[i] != '\0') {
        unsigned char c = (unsigned char)str[i];
        if ((c & 0x80) == 0) {
            i += 1;
        } else if ((c & 0xE0) == 0xC0) {
            i += 2;
        } else if ((c & 0xF0) == 0xE0) {
            i += 3;
        } else if ((c & 0xF8) == 0xF0) {
            i += 4;
        } else {
            i += 1;
        }
        count++;
    }
    return count;
}


static int g_last_eye_open = -1;
static void robot_update_eyes(spi_device_handle_t spi, int open_pct)
{
    extern bool g_tilt_changed;
    extern bool g_lips_open;
    if (g_tilt_changed || abs(open_pct - g_last_eye_open) >= 3 || (open_pct == 0 && g_last_eye_open != 0) || (open_pct == 100 && g_last_eye_open != 100)) {
        g_last_eye_open = open_pct;
        bool tilt_was_changed = g_tilt_changed;
        display_draw_eyes(spi, open_pct);
        // 傾き変化時は display_draw_eyes 内で口も更新済み。それ以外のみ別途更新。
        if (!tilt_was_changed || g_lips_open) {
            display_draw_mouth(spi, false);
        }
    }
}

static volatile robot_state_t g_state = ROBOT_STATE_IDLE;
static char g_status_msg[128] = "";
static char g_error_msg[128] = "";

// 音声同期スクロール表示用のグローバル変数
char g_response_text[512] = "";
static char g_gemini_resp[512] = "";
volatile bool g_speaking = false;
volatile int64_t g_speaking_start_ms = 0;
volatile int g_mouth_open_pct = 0;
float g_audio_duration_sec = 0.0f;  // WAVヘッダーから取得した音声長 (秒)

static const int16_t *g_samples_ptr = NULL;
static size_t g_samples_count = 0;
static spi_device_handle_t g_lcd_spi_global;
static volatile bool g_lip_sync_active = false;

typedef struct {
    spi_device_handle_t spi;
    const int16_t *samples;
    size_t count;
} gemini_task_args_t;

static gemini_task_args_t g_gemini_args;

// タスクスタックとTCB: スタックはWiFi/audio init前に heap から先取りして断片化を防ぐ
// TCB は BSS (240バイト) に置く。スタックは robot_main_task 先頭で malloc する。
static StaticTask_t  s_miibo_tcb;
static StackType_t  *s_miibo_stack_ptr = NULL;

static void miibo_async_task(void *pvParameters)
{
    gemini_task_args_t *args = (gemini_task_args_t *)pvParameters;
    g_gemini_resp[0] = '\0';

    // THINKING_VOICEVOX に即移行: miibo_chat が text + audio を一体処理するため
    // g_response_text は miibo_chat 内部でサーバー返答受信後にセットされる
    g_state = ROBOT_STATE_THINKING_VOICEVOX;
    strncpy(g_status_msg, "接続中...", sizeof(g_status_msg) - 1);

    esp_err_t err = miibo_chat(args->spi, args->samples, args->count,
                               g_gemini_resp, sizeof(g_gemini_resp));
    if (err != ESP_OK) {
        const char *emsg = g_gemini_resp[0] ? g_gemini_resp : "サーバー接続エラー";
        strncpy(g_error_msg, emsg, sizeof(g_error_msg) - 1);
        g_lip_sync_active = false;
        g_state = ROBOT_STATE_ERROR;
        // display_set_tilt はメインループの ERROR init で呼ぶ (レースコンディション回避)
    }
    // 成功時も傾きリセットをメインループに任せる
    vTaskDelete(NULL);
}




#define BLINK_INTERVAL_MS  3000
#define BLINK_CLOSE_MS     130
#define BLINK_OPEN_MS      130
#define LOOP_MS            16

static void robot_main_task(void *pvParameters)
{
    ESP_LOGI(TAG, "=== ミーボ Phase 1: マイク + 録音 ===");

    // タスクスタック(12KB)をヒープが最も連続している起動直後に先行確保する。
    // WiFi (~80KB) と record_buf (160KB) の確保前に取ることで断片化による
    // xTaskCreateStatic 失敗を防ぐ。
    s_miibo_stack_ptr = malloc(12288);
    if (!s_miibo_stack_ptr) {
        ESP_LOGE(TAG, "Failed to pre-alloc task stack! free=%u", (unsigned)esp_get_free_heap_size());
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "task stack pre-alloc OK. free=%u", (unsigned)esp_get_free_heap_size());

    // ── NVS 初期化 (WiFiの設定保存・復元に必須) ──
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // ── CoreS3 ハードウェア初期化 ──
    ESP_ERROR_CHECK(board_i2c_init());
    board_power_on();

    spi_device_handle_t lcd_spi;
    ESP_ERROR_CHECK(board_lcd_init(&lcd_spi));

    // ── 先にかわいい顔を表示 ──
    display_draw_face_full(lcd_spi, 100);
    display_draw_db_gauge(lcd_spi, 0);

    // ── 設定パネル初期化 (NVS から明るさ・音量を復元) ──
    settings_init(lcd_spi);

    // ── オーディオ初期化 (WiFi より先に確保してヒープ断片化を防ぐ) ──
    ESP_ERROR_CHECK(audio_init());
    vTaskDelay(pdMS_TO_TICKS(20));
    board_es7210_init();

    // ── スピーカー受信再生タスクを起動 ──
    xTaskCreatePinnedToCore((TaskFunction_t)audio_play_receive_loop, "audio_rx_task", 4096, NULL, 5, NULL, 1);

    // ── WiFi 接続開始 (画面の吹き出し/ステータスに反映される) ──
    ESP_LOGI(TAG, "WiFi接続を開始します...");
    wifi_init_sta(lcd_spi);

    ESP_LOGI(TAG, "Ready! Touch to record.");

    // ── 状態変数 ──
    int64_t last_blink_ms = 0;
    int64_t blink_start_ms = 0;
    bool blinking = false;
    bool was_touched = false;
    int last_gauge_level = -1;
    uint8_t micbuf[MIC_READ_SIZE];
    int log_counter = 0;  // デバッグログ間引き用
    static char last_status_shown[128] = "";
    int64_t err_start_ms = 0;
    int64_t last_loop_ms = esp_timer_get_time() / 1000;
    static int64_t recording_start_ms = 0;
    static int last_rec_sec_shown = -1;
    // 環境ノイズ適応 (録音中の無音自動停止用)
    static float   ambient_avg = 20.0f;
    // 録音中の無音自動停止用
    static int64_t rec_silence_start_ms = 0;
    static bool    rec_has_speech = false;

    while (1) {
        int64_t now_ms = esp_timer_get_time() / 1000;
        float dt = (float)(now_ms - last_loop_ms) / 1000.0f;
        if (dt < 0.0f || dt > 1.0f) dt = 0.016f; // 異常値対策
        last_loop_ms = now_ms;

        // ── マイク読み出し + 音量計算 (DMAバッファに溜まっているすべてのデータをドレイン) ──
        int level = 0;
        size_t total_bytes = 0;
        while (1) {
            size_t n = audio_mic_read(micbuf, sizeof(micbuf));
            if (n == 0) break;
            total_bytes += n;
            int l = audio_calc_level(micbuf, n);
            if (l > level) level = l;
        }

        // ── 環境ノイズ適応 (IDLE 時のみ EMA 更新、録音中の無音停止閾値に使用) ──
        if (g_state == ROBOT_STATE_IDLE) {
            ambient_avg = 0.98f * ambient_avg + 0.02f * (float)level;
            if (ambient_avg < 5.0f)  ambient_avg = 5.0f;
            if (ambient_avg > 50.0f) ambient_avg = 50.0f;
        }

        // デバッグ: 音量レベルを定期的にログ出力 (約1秒ごと)
        if (++log_counter >= 60) {
            log_counter = 0;
            ESP_LOGI(TAG, "mic level=%d, bytes=%d, free=%u",
                     level, (int)total_bytes, (unsigned)esp_get_free_heap_size());
        }

        // ── 音量ゲージ更新 (変化が2以上で描画、ちらつき防止) ──
        if (abs(level - last_gauge_level) >= 2) {
            last_gauge_level = level;
            display_draw_db_gauge(lcd_spi, level);
        }

        // ── 吹き出し表示中の自動口パク (sinf ベースのスムーズ開閉) ──
        static int last_mouth_open = -1;
        int cur_mouth = 0;
        if (g_balloon_active && g_lip_sync_active) {
            // 600ms 周期のスムーズな正弦波口パク
            float lip_phase = (float)(now_ms % 600) / 600.0f * 2.0f * (float)M_PI;
            cur_mouth = (int)((sinf(lip_phase) * 0.5f + 0.5f) * 100.0f);
            if (cur_mouth < 0) cur_mouth = 0;
            if (cur_mouth > 100) cur_mouth = 100;
        } else {
            cur_mouth = 0;
        }

        // 変化が 3% 以上のときだけ描画 (過剰な SPI 転送防止)
        if (abs(cur_mouth - last_mouth_open) >= 3) {
            last_mouth_open = cur_mouth;
            display_draw_mouth_open(lcd_spi, cur_mouth);
        }

        // ── 状態に応じた顔・吹き出しの更新 ──
        if (g_state != ROBOT_STATE_THINKING_GEMINI && g_state != ROBOT_STATE_THINKING_VOICEVOX) {
            last_status_shown[0] = '\0';
        }
        if (g_state != ROBOT_STATE_ERROR) {
            err_start_ms = 0;
        }

        if (g_state == ROBOT_STATE_THINKING_GEMINI || g_state == ROBOT_STATE_THINKING_VOICEVOX) {
            if (g_state == ROBOT_STATE_THINKING_GEMINI) {
                // 処理状況を吹き出しに表示 (変化時のみ再描画) + 考え中アニメーション
                if (strcmp(last_status_shown, g_status_msg) != 0) {
                    strncpy(last_status_shown, g_status_msg, sizeof(last_status_shown) - 1);
                    last_status_shown[sizeof(last_status_shown) - 1] = '\0';
                    display_draw_balloon(lcd_spi, g_status_msg);
                }
                float tilt_angle = (float)(now_ms % 3200) / 3200.0f * 2.0f * (float)M_PI;
                display_set_tilt_f(sinf(tilt_angle));
                robot_update_eyes(lcd_spi, 0);
            } else if (g_state == ROBOT_STATE_THINKING_VOICEVOX) {
                static bool balloon_cleared = false;
                static float speech_scroll_pos = 0.0f;
                static int last_speech_scroll_px = -1;

                if (g_speaking_start_ms > 0) {
                    // ── 音声再生開始済み: テキストスクロール表示 ──
                    if (!balloon_cleared) {
                        balloon_cleared = true;
                        display_draw_balloon(lcd_spi, "");
                        speech_scroll_pos = 0.0f;
                        last_speech_scroll_px = -1;
                        g_lip_sync_active = true;
                        display_set_tilt_state(0);
                    }

                    // 音声終了時: リップシンク停止、スクロールは継続
                    if (!g_speaking) {
                        g_lip_sync_active = false;
                    }

                    // スクロール表示 (音声中・終了後とも共通)
                    {
                        size_t char_count = get_utf8_char_count(g_response_text);
                        int text_w = char_count * (8 * FONT_SCALE);
                        int loop_w = 320 + text_w;

                        // 固定速度 150px/s: 読みやすく、音声長に依存しない
                        const float scroll_speed = 150.0f;
                        speech_scroll_pos += dt * scroll_speed;
                        if (speech_scroll_pos > (float)loop_w) speech_scroll_pos = (float)loop_w;

                        int scroll_px = (int)speech_scroll_pos;
                        if (scroll_px != last_speech_scroll_px) {
                            last_speech_scroll_px = scroll_px;
                            display_draw_scroll_text(lcd_spi, g_response_text, scroll_px, COLOR_BLACK);
                        }

                        // 音声終了 かつ スクロール完了 → IDLE
                        if (!g_speaking && speech_scroll_pos >= (float)loop_w) {
                            balloon_cleared = false;
                            last_speech_scroll_px = -1;
                            speech_scroll_pos = 0.0f;
                            display_draw_balloon(lcd_spi, NULL);
                            g_speaking_start_ms = 0;
                            g_state = ROBOT_STATE_IDLE;
                        } else {
                            robot_update_eyes(lcd_spi, 100);
                        }
                    }
                } else {
                    // 接続・処理中: 処理状況を吹き出しに表示 + 考え中アニメーション
                    if (strcmp(last_status_shown, g_status_msg) != 0) {
                        strncpy(last_status_shown, g_status_msg, sizeof(last_status_shown) - 1);
                        last_status_shown[sizeof(last_status_shown) - 1] = '\0';
                        display_draw_balloon(lcd_spi, g_status_msg);
                    }
                    float tilt_angle = (float)(now_ms % 3200) / 3200.0f * 2.0f * (float)M_PI;
                    display_set_tilt_f(sinf(tilt_angle));
                    robot_update_eyes(lcd_spi, 0);
                }
            }
        }
        else if (g_state == ROBOT_STATE_ERROR) {
            static float err_scroll_pos = 0.0f;
            static int last_err_scroll_px = -1;

            if (err_start_ms == 0) {
                err_start_ms = now_ms;
                last_err_scroll_px = -1;
                err_scroll_pos = 0.0f;
                g_lip_sync_active = false;
                display_set_tilt(false);   // 先にtiltリセット → robot_update_eyesで正しい顔を描く
                display_draw_mouth(lcd_spi, false); // への字
                display_draw_balloon(lcd_spi, "");
            }

            // 困った顔：目を細める (tiltリセット後に描画)
            robot_update_eyes(lcd_spi, 45);

            size_t char_count = get_utf8_char_count(g_error_msg);
            int text_w = char_count * (8 * FONT_SCALE);
            int loop_w = 320 + text_w; // 同様に320pxに拡張

            // スクロール速度: 1秒間に150ピクセル。1周流し切る時間 + 余韻 1500ms
            int64_t keep_duration_ms = (int64_t)loop_w * 1000 / 150 + 1500;
            if (keep_duration_ms < 4000) {
                keep_duration_ms = 4000;
            }

            // 動的なキープ時間経過後にIDLEに戻す
            if (now_ms - err_start_ms >= keep_duration_ms) {
                err_start_ms = 0;
                last_err_scroll_px = -1;
                err_scroll_pos = 0.0f;
                display_draw_balloon(lcd_spi, NULL);
                g_state = ROBOT_STATE_IDLE;
            } else {
                if (char_count > 0) {
                    err_scroll_pos += (LOOP_MS * 150.0f / 1000.0f);
                    int scroll_px = (int)err_scroll_pos;
                    if (scroll_px > loop_w) {
                        scroll_px = loop_w;
                    }
                    
                    if (scroll_px != last_err_scroll_px) {
                        last_err_scroll_px = scroll_px;
                        display_draw_scroll_text(lcd_spi, g_error_msg, scroll_px, COLOR_BLACK);
                    }
                }
            }
        }
        else if (g_state == ROBOT_STATE_IDLE) {
            // 通常時のまばたき (既存のまばたきロジック)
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
        else if (g_state == ROBOT_STATE_RECORDING) {
            // 残り時間が変わったら吹き出しを更新 (1秒ごと、切り上げ)
            int elapsed_ms = (int)(now_ms - recording_start_ms);
            int remaining_ms = RECORD_MAX_MS - elapsed_ms;
            int remaining_s = (remaining_ms > 0) ? (remaining_ms + 999) / 1000 : 0;
            if (remaining_s != last_rec_sec_shown) {
                last_rec_sec_shown = remaining_s;
                char rec_msg[40];
                snprintf(rec_msg, sizeof(rec_msg), "録音中...(あと%d秒)", remaining_s);
                display_draw_balloon(lcd_spi, rec_msg);
            }

            // タイムアウト強制停止: バッファが満杯にならない場合の安全網
            if (elapsed_ms >= RECORD_MAX_MS && audio_is_recording()) {
                ESP_LOGI(TAG, "Recording timeout forced stop (%dms)", elapsed_ms);
                audio_record_stop();
            }

            // 発話後の無音検出による自動録音停止 (環境ノイズ適応閾値を流用)
            int rec_dyn_silence = (int)(ambient_avg + (float)WAKE_SILENCE_MARGIN);
            if (level >= rec_dyn_silence) {
                rec_silence_start_ms = 0;
                rec_has_speech = true;
            } else if (rec_has_speech) {
                if (rec_silence_start_ms == 0) rec_silence_start_ms = now_ms;
                if ((now_ms - rec_silence_start_ms) >= WAKE_REC_SILENCE_MS && audio_is_recording()) {
                    ESP_LOGI(TAG, "Silence %.0fs → auto-stop recording",
                             (float)WAKE_REC_SILENCE_MS / 1000.0f);
                    audio_record_stop();
                }
            }

            // 録音中は目をぱっちり開けておく
            robot_update_eyes(lcd_spi, 100);
            // バッファ満杯 or 無音自動停止の場合の処理
            if (!audio_is_recording()) {
                last_rec_sec_shown = -1;
                display_draw_rec_indicator(lcd_spi, false);
                display_set_tilt(false);
                robot_update_eyes(lcd_spi, 0);
                display_draw_mouth_open(lcd_spi, 0);
                g_lip_sync_active = false;
                size_t samples_count = 0;
                const int16_t *samples = audio_get_recording(&samples_count);
                ESP_LOGI(TAG, "Recording buffer full. Recorded %d samples", (int)samples_count);
                if (wifi_is_connected() && samples_count > 0) {
                    g_samples_ptr = samples;
                    g_samples_count = samples_count;
                    g_lcd_spi_global = lcd_spi;
                    g_error_msg[0] = '\0';
                    g_status_msg[0] = '\0';
                    // 前回の音声状態をリセット (2回目以降の会話で古いテキストが表示されるのを防ぐ)
                    g_speaking_start_ms = 0;
                    g_response_text[0] = '\0';
                    g_state = ROBOT_STATE_THINKING_GEMINI;
                    strncpy(g_status_msg, "生成中...", sizeof(g_status_msg) - 1);
                    display_draw_balloon(lcd_spi, g_status_msg);
                    // 考え中アニメーションはメインループが自動継続するため即タスク起動
                    audio_auto_gain();
                    g_gemini_args.spi = lcd_spi;
                    g_gemini_args.samples = g_samples_ptr;
                    g_gemini_args.count = g_samples_count;
                    TaskHandle_t th = xTaskCreateStatic(
                        miibo_async_task, "miibo_async_task",
                        12288, &g_gemini_args, 4,
                        s_miibo_stack_ptr, &s_miibo_tcb);
                    if (th == NULL) {
                        ESP_LOGE(TAG, "Failed to create miibo_async_task!");
                        strncpy(g_error_msg, "タスク起動失敗", sizeof(g_error_msg) - 1);
                        g_state = ROBOT_STATE_ERROR;
                    }
                } else {
                    g_state = ROBOT_STATE_IDLE;
                }
            }
        }

        // ── タッチ処理 ──
        int tx, ty;
        bool touched = board_touch_read(&tx, &ty);

        // ── 設定パネルが開いているときはすべてのタッチをパネルに委譲 ──
        if (settings_is_open()) {
            settings_handle_touch(lcd_spi, tx, ty, touched, was_touched);
            was_touched = touched;
            vTaskDelay(pdMS_TO_TICKS(LOOP_MS));
            continue;
        }

        // ── タップ vs スワイプ判別 (tap-on-release) ──
        // タッチ開始座標を保持し、移動量が 25px 超 = スワイプとみなして録音を無効化。
        // 高速スワイプで最初のサンプルが顔エリア内に入っても誤発動しない。
        static int  s_tap_sx = 0, s_tap_sy = 0;
        static bool s_tap_moved = false;
        static bool s_tap_settings_fired = false;

        if (touched && !was_touched) {
            s_tap_sx = tx;
            s_tap_sy = ty;
            s_tap_moved = false;
            s_tap_settings_fired = false;
        }
        if (touched) {
            int dx = tx - s_tap_sx;
            int dy = ty - s_tap_sy;
            if (!s_tap_moved && (dx * dx + dy * dy) > 25 * 25)
                s_tap_moved = true;
            // スワイプダウン: 開始が上端(y<=30)かつ下方向 55px 以上、IDLE 時のみ
            if (!s_tap_settings_fired && s_tap_sy <= 30 && dy >= 55
                    && g_state == ROBOT_STATE_IDLE) {
                s_tap_settings_fired = true;
                s_tap_moved = true;
                settings_open(lcd_spi);
                was_touched = touched;
                vTaskDelay(pdMS_TO_TICKS(LOOP_MS));
                continue;
            }
        }

        // ── 指を離した瞬間 (タップ確定) ──
        if (!touched && was_touched && !s_tap_moved && !s_tap_settings_fired) {
            int sx = s_tap_sx;
            int sy = s_tap_sy;

            // WiFiアイコン (右上: x>=280, y<=30) → SSID スクロール表示
            if (sx >= 280 && sy <= 30) {
                char ssid_msg[64];
                if (wifi_is_connected()) {
                    snprintf(ssid_msg, sizeof(ssid_msg), "SSID: %s", wifi_get_ssid());
                } else {
                    snprintf(ssid_msg, sizeof(ssid_msg), "WiFi: Offline");
                }
                g_lip_sync_active = false;
                display_draw_balloon(lcd_spi, "");
                {
                    int text_w = (int)strlen(ssid_msg) * (8 * FONT_SCALE);
                    int loop_w  = 320 + text_w;
                    int64_t t0  = esp_timer_get_time() / 1000;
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
                }
                display_draw_balloon(lcd_spi, NULL);

            // 顔エリア (x:40-280, y:45-165) -> 録音開始/停止
            } else if (g_state == ROBOT_STATE_IDLE && !g_speaking) {
                bool in_face = (sx >= 40 && sx <= 280 && sy >= 45 && sy <= 165);
                if (in_face && wifi_is_connected()) {
                    ESP_LOGI(TAG, "Tap! Start recording. sx=%d sy=%d", sx, sy);
                    rec_silence_start_ms = 0;
                    rec_has_speech = false;
                    g_state = ROBOT_STATE_RECORDING;
                    recording_start_ms = now_ms;
                    last_rec_sec_shown = -1;
                    audio_record_start();
                    display_draw_rec_indicator(lcd_spi, true);
                    display_draw_mouth(lcd_spi, false);
                } else if (in_face) {
                    strncpy(g_error_msg, "\xe3\x81\x8a\xe3\x81\xb5\xe3\x82\x89\xe3\x81\x84\xe3\x82\x93\xe3\x81\xaa\xe3\x81\xae\xe3\x81\xa0", sizeof(g_error_msg) - 1);
                    g_lip_sync_active = false;
                    g_state = ROBOT_STATE_ERROR;
                }
            } else if (g_state == ROBOT_STATE_RECORDING) {
                audio_record_stop();
                display_draw_rec_indicator(lcd_spi, false);
                display_set_tilt(false);
                robot_update_eyes(lcd_spi, 0);
                display_draw_mouth_open(lcd_spi, 0);
                g_lip_sync_active = false;

                size_t samples_count = 0;
                const int16_t *samples = audio_get_recording(&samples_count);
                float sec = (float)samples_count / MIC_SAMPLE_RATE;
                ESP_LOGI(TAG, "Tap! Stop recording. Recorded %.1f sec (%d samples)",
                         sec, (int)samples_count);

                if (wifi_is_connected() && samples_count > 0) {
                    g_samples_ptr    = samples;
                    g_samples_count  = samples_count;
                    g_lcd_spi_global = lcd_spi;
                    g_error_msg[0]   = '\0';
                    g_status_msg[0]  = '\0';
                    g_speaking_start_ms = 0;
                    g_response_text[0]  = '\0';
                    g_state = ROBOT_STATE_THINKING_GEMINI;
                    strncpy(g_status_msg, "\xe7\x94\x9f\xe6\x88\x90\xe4\xb8\xad...", sizeof(g_status_msg) - 1);
                    g_lip_sync_active = false;
                    display_draw_balloon(lcd_spi, g_status_msg);
                    audio_auto_gain();
                    g_gemini_args.spi     = lcd_spi;
                    g_gemini_args.samples = g_samples_ptr;
                    g_gemini_args.count   = g_samples_count;
                    TaskHandle_t th = xTaskCreateStatic(
                        miibo_async_task, "miibo_async_task",
                        12288, &g_gemini_args, 4,
                        s_miibo_stack_ptr, &s_miibo_tcb);
                    if (th == NULL) {
                        ESP_LOGE(TAG, "Failed to create miibo_async_task!");
                        strncpy(g_error_msg, "\xe3\x82\xbf\xe3\x82\xb9\xe3\x82\xaf\xe8\xb5\xb7\xe5\x8b\x95\xe5\xa4\xb1\xe6\x95\x97", sizeof(g_error_msg) - 1);
                        g_lip_sync_active = false;
                        g_state = ROBOT_STATE_ERROR;
                    }
                } else if (!wifi_is_connected()) {
                    strncpy(g_error_msg, "\xe3\x81\x8a\xe3\x81\xb5\xe3\x82\x89\xe3\x81\x84\xe3\x82\x93\xe3\x81\xaa\xe3\x81\xae\xe3\x81\xa0", sizeof(g_error_msg) - 1);
                    g_lip_sync_active = false;
                    g_state = ROBOT_STATE_ERROR;
                } else {
                    g_lip_sync_active = false;
                    g_state = ROBOT_STATE_IDLE;
                }
            }
        }

        was_touched = touched;
        vTaskDelay(pdMS_TO_TICKS(LOOP_MS));
    }
}
void app_main(void)
{
    xTaskCreate(robot_main_task, "robot_main_task", 16384, NULL, 5, NULL);
}
