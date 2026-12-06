// system_voice.c — オフライン内蔵音声 (ずんだもん 12kHz IMA-ADPCM) 再生 + 起床/就寝/Wi-Fi 演出
#include "system_voice.h"
#include "system_voices_adpcm.h"
#include "audio.h"
#include "board.h"
#include "display.h"
#include "realtime.h"
#include "settings.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <math.h>
#include <stdint.h>
#include <string.h>

static const char *TAG = "sys_voice";

static SemaphoreHandle_t s_sys_voice_mux = NULL;

static void sys_voice_lock(void)
{
    if (!s_sys_voice_mux) {
        s_sys_voice_mux = xSemaphoreCreateMutex();
    }
    if (s_sys_voice_mux) {
        xSemaphoreTake(s_sys_voice_mux, portMAX_DELAY);
    }
}

static void sys_voice_unlock(void)
{
    if (s_sys_voice_mux) {
        xSemaphoreGive(s_sys_voice_mux);
    }
}

typedef void (*sys_anim_cb_t)(spi_device_handle_t spi, float progress, int64_t now_ms, int mouth_pct);

// 9.6kHz IMA-ADPCM をデコードしつつ 5倍線形補間 (48kHz) で直接スピーカー再生し、
// リアルタイム RMS 口パク＆演出コールバックを駆動する (完全オフライン・Wi-Fi不要!)
static void play_adpcm_12k_animated(spi_device_handle_t spi,
                                    const uint8_t *adpcm_data,
                                    size_t num_samples,
                                    sys_anim_cb_t anim_cb)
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

    if (!adpcm_data || num_samples == 0) return;

    // もしリアルタイム会話が再生中なら先に停止させる
    if (realtime_is_speaking()) {
        realtime_barge_in();
        for (int w = 0; w < 15 && realtime_is_speaking(); w++) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }

    audio_spk_enable(true);

    int32_t pred = 0;
    int32_t idx = 0;
    int16_t prev_s = 0;
    int16_t out48[1000]; // 200 samples @9.6kHz -> 1000 samples @48kHz (~20.8ms)
    int smooth_mouth = 0;
    int64_t last_anim_ms = 0;

    size_t pos = 0;
    while (pos < num_samples) {
        size_t chunk_in = num_samples - pos;
        if (chunk_in > 200) chunk_in = 200;

        int64_t sum_sq = 0;
        for (size_t k = 0; k < chunk_in; k++) {
            size_t i = pos + k;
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

            int16_t cur = (int16_t)pred;
            sum_sq += (int64_t)cur * (int64_t)cur;

            // 9.6kHz -> 48kHz 5倍線形補間
            int32_t d = (int32_t)cur - (int32_t)prev_s;
            out48[k * 5 + 0] = (int16_t)((int32_t)prev_s + d / 5);
            out48[k * 5 + 1] = (int16_t)((int32_t)prev_s + (d * 2) / 5);
            out48[k * 5 + 2] = (int16_t)((int32_t)prev_s + (d * 3) / 5);
            out48[k * 5 + 3] = (int16_t)((int32_t)prev_s + (d * 4) / 5);
            out48[k * 5 + 4] = cur;
            prev_s = cur;
        }

        // 実音声 RMS から口パク開度 (0..95) を算出
        int rms = (int)sqrtf((float)sum_sq / (float)chunk_in);
        int target_m = (rms > 250) ? ((rms - 250) * 100 / 5500) : 0;
        if (target_m > 95) target_m = 95;
        if (target_m < 0)  target_m = 0;
        smooth_mouth = (smooth_mouth * 2 + target_m * 3) / 5;

        int64_t now_ms = esp_timer_get_time() / 1000;
        if (anim_cb && spi && (now_ms - last_anim_ms) >= 30) {
            last_anim_ms = now_ms;
            float prog = (float)pos / (float)num_samples;
            anim_cb(spi, prog, now_ms, smooth_mouth);
        }

        audio_spk_play(out48, chunk_in * 5);
        pos += chunk_in;
    }

    audio_spk_clear();
    audio_spk_enable(false);
}

// ── 1. 電源ON 起床演出 (「あーよく寝た！おはよう！」) ──

static int s_wake_phase = 0;

static void wakeup_anim_cb(spi_device_handle_t spi, float prog, int64_t now_ms, int mouth_pct)
{
    if (prog < 0.36f) {
        // 眠そうにゆっくり目を開けてぱちぱち (12% -> 58% -> 28% -> 82%) + 首かしげ
        float u = prog / 0.36f;
        int open_pct;
        if (u < 0.45f)      open_pct = 12 + (int)(u / 0.45f * 46.0f);
        else if (u < 0.65f) open_pct = 58 - (int)((u - 0.45f) / 0.20f * 32.0f);
        else                open_pct = 26 + (int)((u - 0.65f) / 0.35f * 64.0f);
        display_set_tilt_f(sinf(u * (float)M_PI) * 0.45f);
        display_draw_eyes(spi, open_pct);
        display_draw_mouth_open(spi, mouth_pct);
    } else if (prog < 0.56f) {
        // ぱっちり目覚めて正面へ!
        float u = (prog - 0.36f) / 0.20f;
        display_set_tilt_f((1.0f - u) * 0.15f);
        display_draw_eyes(spi, 92 + (int)(u * 8.0f));
        display_draw_mouth_open(spi, mouth_pct);
    } else {
        // 「おはよう！」でニコニコ笑顔目 + 口パク + 吹き出し切替 (7文字+5文字で全文字くっきり中央!)
        if (s_wake_phase == 0) {
            s_wake_phase = 1;
            display_set_tilt_f(0.0f);
            display_draw_balloon_colored(spi, "おはよう！", COLOR_BLACK);
        }
        display_draw_mood(spi, DISPLAY_MOOD_HAPPY, now_ms, true);
        display_draw_mouth_open(spi, mouth_pct);
    }
}

void system_voice_play_wakeup(spi_device_handle_t spi)
{
    if (!spi) return;
    sys_voice_lock();
    ESP_LOGI(TAG, "Playing wake-up sequence...");
    s_wake_phase = 0;

    // 最初はすやすや閉じた目からスタート (約300ms)
    int64_t t0 = esp_timer_get_time() / 1000;
    for (int i = 0; i < 8; i++) {
        display_draw_sleeping(spi, t0 + i * 35);
        vTaskDelay(pdMS_TO_TICKS(35));
    }
    display_clear_sleeping(spi);

    // 吹き出し表示 + 眠そうに目を開けながら「あーよく寝た！」→「おはよう！」
    display_draw_balloon_colored(spi, "あーよく寝た！", COLOR_BLACK);
    play_adpcm_12k_animated(spi, k_sys_voice_wakeup, SYS_VOICE_WAKEUP_SAMPLES, wakeup_anim_cb);

    // ニコニコ余韻 (350ms) → 通常顔へすっきり復帰
    display_draw_mouth(spi, true);
    vTaskDelay(pdMS_TO_TICKS(350));
    display_clear_mood(spi);
    display_set_tilt_f(0.0f);
    display_draw_eyes(spi, 100);
    display_draw_balloon(spi, NULL);
    sys_voice_unlock();
}

// ── 2. 電源OFF 眠そうシャットダウン演出 (「ふぁー、ねむくなっちゃった。おやすみー」) ──

static bool s_shut_sleeping = false;

static void shutdown_anim_cb(spi_device_handle_t spi, float prog, int64_t now_ms, int mouth_pct)
{
    if (prog < 0.45f) {
        // 徐々にまぶたが重くなってトロ〜ン… (100% -> 40% -> ゆっくり瞬き -> 28%)
        float u = prog / 0.45f;
        int open_pct;
        if (u < 0.45f) {
            open_pct = 100 - (int)(u / 0.45f * 58.0f);      // 100 -> 42
        } else if (u < 0.65f) {
            open_pct = 42 - (int)((u - 0.45f) / 0.20f * 28.0f); // 42 -> 14 (重い瞬き)
        } else if (u < 0.80f) {
            open_pct = 14 + (int)((u - 0.65f) / 0.15f * 20.0f); // 14 -> 34
        } else {
            open_pct = 34 - (int)((u - 0.80f) / 0.20f * 12.0f); // 34 -> 22
        }
        display_set_tilt_f(-0.35f * sinf(u * (float)M_PI * 0.85f));
        display_draw_eyes(spi, open_pct);
        display_draw_mouth_open(spi, mouth_pct);
    } else if (prog < 0.72f) {
        // さらに眠たくなって目を細めながら「おやすみー…」 (22% -> 6%)
        float u = (prog - 0.45f) / 0.27f;
        int open_pct = 22 - (int)(u * 16.0f);
        if (open_pct < 6) open_pct = 6;
        display_set_tilt_f(-0.25f * (1.0f - u));
        display_draw_eyes(spi, open_pct);
        display_draw_mouth_open(spi, mouth_pct);
    } else {
        // すやすや寝顔 (◡ ◡) + Zzz へそのまま寝落ち!
        if (!s_shut_sleeping) {
            s_shut_sleeping = true;
            display_set_tilt_f(0.0f);
            display_draw_mouth_open(spi, 0);
        }
        display_draw_sleeping(spi, now_ms);
    }
}

void system_voice_play_shutdown(spi_device_handle_t spi)
{
    sys_voice_lock();
    ESP_LOGI(TAG, "Playing sleepy shutdown sequence...");
    s_shut_sleeping = false;

    // 録音・常時ストリーム・カメラを停止
    audio_record_stop();
    audio_set_pcm_callback(NULL);
    audio_set_stream_callback(NULL);
    realtime_set_camera_enabled(false);

    if (spi) {
        display_draw_rec_indicator(spi, false);
        display_clear_thinking(spi);
        display_clear_listening(spi);
        display_clear_mood(spi);
        display_clear_scene(spi);
        display_clear_petting(spi);
        display_clear_janken_ui(spi);
        display_clear_janken_meebo_hand(spi);
        display_draw_balloon_colored(spi, "おやすみ〜...", COLOR_BLACK);
    }

    play_adpcm_12k_animated(spi, k_sys_voice_shutdown, SYS_VOICE_SHUTDOWN_SAMPLES, shutdown_anim_cb);

    // 寝落ちしたすやすや寝顔を約700ms見せてから静かに画面消灯 → 電源OFF!
    if (spi) {
        int64_t t0 = esp_timer_get_time() / 1000;
        for (int i = 0; i < 18; i++) {
            display_draw_sleeping(spi, t0 + i * 38);
            vTaskDelay(pdMS_TO_TICKS(38));
        }
        display_clear_sleeping(spi);
        display_clear(spi, COLOR_BLACK);
        display_set_brightness(spi, 0);
    }
    audio_spk_enable(false);
    vTaskDelay(pdMS_TO_TICKS(100));

    // AXP2101 ソフト電源OFF (戻らない)
    board_power_off();
    sys_voice_unlock();
}

// ── 3. Wi-Fi 各種状態の内蔵音声＋表情・口パク ──

static bool s_wifi_happy = false;
static bool s_wifi_sad   = false;

static void wifi_anim_cb(spi_device_handle_t spi, float prog, int64_t now_ms, int mouth_pct)
{
    (void)prog;
    if (settings_is_open()) return;
    if (s_wifi_happy) {
        display_draw_mood(spi, DISPLAY_MOOD_HAPPY, now_ms, true);
        display_draw_mouth_open(spi, mouth_pct);
    } else if (s_wifi_sad) {
        display_draw_eyes(spi, 52);
        display_draw_mouth_open(spi, mouth_pct);
    } else {
        display_draw_mouth_open(spi, mouth_pct);
    }
}

void system_voice_play_wifi(spi_device_handle_t spi, sys_voice_wifi_t kind, const char *balloon_text)
{
    const uint8_t *data = NULL;
    size_t samples = 0;
    bool happy = false;
    bool sad = false;

    switch (kind) {
        case SYS_VOICE_WIFI_CONNECTING:
            data = k_sys_voice_wifi_connecting;
            samples = SYS_VOICE_WIFI_CONNECTING_SAMPLES;
            break;
        case SYS_VOICE_WIFI_CONNECTED:
            data = k_sys_voice_wifi_connected;
            samples = SYS_VOICE_WIFI_CONNECTED_SAMPLES;
            happy = true;
            break;
        case SYS_VOICE_WIFI_SWITCHING:
            data = k_sys_voice_wifi_switching;
            samples = SYS_VOICE_WIFI_SWITCHING_SAMPLES;
            break;
        case SYS_VOICE_WIFI_FAILED:
            data = k_sys_voice_wifi_failed;
            samples = SYS_VOICE_WIFI_FAILED_SAMPLES;
            sad = true;
            break;
        case SYS_VOICE_WIFI_RECONNECTING:
            data = k_sys_voice_wifi_reconnecting;
            samples = SYS_VOICE_WIFI_RECONNECTING_SAMPLES;
            sad = true;
            break;
        case SYS_VOICE_WIFI_RECONNECTED:
            data = k_sys_voice_wifi_reconnected;
            samples = SYS_VOICE_WIFI_RECONNECTED_SAMPLES;
            happy = true;
            break;
        case SYS_VOICE_WIFI_RECONN_FAIL:
            data = k_sys_voice_wifi_reconn_fail;
            samples = SYS_VOICE_WIFI_RECONN_FAIL_SAMPLES;
            sad = true;
            break;
        case SYS_VOICE_SRV_CONNECTING:
            data = k_sys_voice_srv_connecting;
            samples = SYS_VOICE_SRV_CONNECTING_SAMPLES;
            break;
        case SYS_VOICE_SRV_CONNECTED:
            data = k_sys_voice_srv_connected;
            samples = SYS_VOICE_SRV_CONNECTED_SAMPLES;
            happy = true;
            break;
        case SYS_VOICE_SRV_DISCONNECTED:
            data = k_sys_voice_srv_disconnected;
            samples = SYS_VOICE_SRV_DISCONNECTED_SAMPLES;
            sad = true;
            break;
        case SYS_VOICE_SRV_RECONNECTED:
            data = k_sys_voice_srv_reconnected;
            samples = SYS_VOICE_SRV_RECONNECTED_SAMPLES;
            happy = true;
            break;
        default:
            return;
    }

    sys_voice_lock();
    s_wifi_happy = happy;
    s_wifi_sad = sad;

    if (spi && balloon_text && !settings_is_open()) {
        display_draw_balloon_colored(spi, balloon_text, COLOR_BLACK);
    }

    play_adpcm_12k_animated(spi, data, samples, wifi_anim_cb);

    if (spi && !settings_is_open()) {
        display_draw_mouth_open(spi, 0);
        if (happy) {
            display_draw_mouth(spi, true);
            vTaskDelay(pdMS_TO_TICKS(250));
            display_clear_mood(spi);
            display_draw_eyes(spi, 100);
            display_draw_mouth(spi, false);
        } else if (sad) {
            display_draw_eyes(spi, 100);
            display_draw_mouth(spi, false);
        }
    }

    sys_voice_unlock();
}
