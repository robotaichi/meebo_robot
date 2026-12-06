#include "wifi.h"
#include "settings.h"
#include "system_voice.h"
#include "esp_wifi.h"
#include <stdio.h>
#include <string.h>
#include "esp_event.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "display.h"
#include "esp_sntp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

static const char *TAG = "wifi";

/* FreeRTOS イベントグループで接続状態を監視 */
static EventGroupHandle_t s_wifi_event_group;

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1

static int s_retry_num = 0;
#define WIFI_MAXIMUM_RETRY  3

// ── WiFi 状態管理 ──
static volatile bool s_wifi_connected = false;
static volatile bool s_wifi_ps_enabled = false;
static const char *s_current_ssid = "Offline";
static char s_ip_str[20] = "";
static spi_device_handle_t s_lcd_spi = NULL;

// ── 自動再接続タスク用 ──
static void wifi_reconnect_task(void *pvParams);

static void event_handler(void* arg, esp_event_base_t event_base,
                                int32_t event_id, void* event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        s_wifi_connected = false;
        if (s_retry_num < WIFI_MAXIMUM_RETRY) {
            esp_wifi_connect();
            s_retry_num++;
            ESP_LOGI(TAG, "再接続を試みています (%d/%d)", s_retry_num, WIFI_MAXIMUM_RETRY);
        } else {
            xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* event = (ip_event_got_ip_t*) event_data;
        snprintf(s_ip_str, sizeof(s_ip_str), IPSTR, IP2STR(&event->ip_info.ip));
        ESP_LOGI(TAG, "IPアドレスを取得しました: %s", s_ip_str);
        s_retry_num = 0;
        s_wifi_connected = true;

        // 接続直後は即時応答のため WIFI_PS_NONE (バッテリー待機時は main.c から動的に MIN_MODEM へ切替)
        esp_wifi_set_ps(WIFI_PS_NONE);
        s_wifi_ps_enabled = false;
        ESP_LOGI(TAG, "WiFi Power Save initialized (WIFI_PS_NONE)");

        if (!esp_sntp_enabled()) {
            ESP_LOGI(TAG, "SNTP を起動して時刻同期を開始します...");
            esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
            esp_sntp_setservername(0, "ntp.nict.jp");
            esp_sntp_setservername(1, "time.google.com");
            esp_sntp_init();
        }

        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

bool wifi_is_connected(void)
{
    return s_wifi_connected;
}

const char* wifi_get_ssid(void)
{
    return s_current_ssid;
}

int wifi_get_rssi(void)
{
    if (!s_wifi_connected) return 0;
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        return (int)ap.rssi;
    }
    return 0;
}

const char* wifi_get_ip(void)
{
    return s_wifi_connected ? s_ip_str : "";
}

void wifi_set_power_save(bool enable)
{
    if (!s_wifi_connected) return;
    if (s_wifi_ps_enabled == enable) return;
    esp_err_t err = esp_wifi_set_ps(enable ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE);
    if (err == ESP_OK) {
        s_wifi_ps_enabled = enable;
        ESP_LOGI(TAG, "WiFi PS -> %s", enable ? "MIN_MODEM (battery standby)" : "NONE (active)");
    }
}

static bool wifi_wait_with_animation(spi_device_handle_t spi, int *anim_step)
{
    if (spi) {
        display_draw_wifi_icon(spi, 1, 3); // 3: 黄色全部点灯で固定
    }
    
    EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group,
            WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
            pdTRUE,
            pdFALSE,
            portMAX_DELAY);

    if (bits & WIFI_CONNECTED_BIT) return true;
    return false;
}

esp_err_t wifi_init_sta(spi_device_handle_t spi)
{
    s_lcd_spi = spi;
    s_wifi_event_group = xEventGroupCreate();

    // ネットワークインターフェース初期化
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Netif init failed: %s", esp_err_to_name(err));
        return err;
    }

    // デフォルトイベントループの初期化 (二重初期化エラーを無視)
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Event loop create failed: %s", esp_err_to_name(err));
        return err;
    }

    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                        ESP_EVENT_ANY_ID,
                                                        &event_handler,
                                                        NULL,
                                                        &instance_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                        IP_EVENT_STA_GOT_IP,
                                                        &event_handler,
                                                        NULL,
                                                        &instance_got_ip));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    // ── 1. 自宅 WiFi (AP1) への接続試行 ──
    wifi_config_t wifi_config_1 = {
        .sta = {
            .ssid = WIFI_SSID_1,
            .password = WIFI_PASS_1,
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config_1));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "【接続試行 1/2】自宅 Wi-Fi に接続します: SSID:%s", WIFI_SSID_1);

    // 画面に「Wi-Fi接続中...」を表示しつつ内蔵ずんだもん音声でお知らせ（バックグラウンドで接続同時進行）
    display_draw_wifi_icon(spi, 1, 0);
    system_voice_play_wifi(spi, SYS_VOICE_WIFI_CONNECTING, "Wi-Fi接続中...");

    s_retry_num = 0;
    int anim_step = 0;

    if (wifi_wait_with_animation(spi, &anim_step)) {
        ESP_LOGI(TAG, "自宅 Wi-Fi に接続成功しました！");
        s_current_ssid = WIFI_SSID_1;
        display_draw_wifi_icon(spi, 2, 0);
        system_voice_play_wifi(spi, SYS_VOICE_WIFI_CONNECTED, "Wi-Fi接続完了！");
        vTaskDelay(pdMS_TO_TICKS(500));
        display_draw_balloon(spi, NULL);
        // 自動再接続タスクを起動
        xTaskCreatePinnedToCore(wifi_reconnect_task, "wifi_reconn", 6144, NULL, 3, NULL, 0);
        return ESP_OK;
    }

    // ── 2. 自宅が失敗した場合、テザリング (AP2) へ切り替えて接続試行 ──
    ESP_LOGW(TAG, "自宅 Wi-Fi への接続が失敗したため、テザリング Wi-Fi に切り替えます...");
    system_voice_play_wifi(spi, SYS_VOICE_WIFI_SWITCHING, "Wi-Fi切替中...");

    wifi_config_t wifi_config_2 = {
        .sta = {
            .ssid = WIFI_SSID_2,
            .password = WIFI_PASS_2,
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
        },
    };

    s_retry_num = 0;
    xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config_2));
    esp_wifi_connect();

    ESP_LOGI(TAG, "【接続試行 2/2】テザリング Wi-Fi に接続します: SSID:%s", WIFI_SSID_2);
    display_draw_wifi_icon(spi, 1, 0);
    system_voice_play_wifi(spi, SYS_VOICE_WIFI_CONNECTING, "Wi-Fi接続中...");

    if (wifi_wait_with_animation(spi, &anim_step)) {
        ESP_LOGI(TAG, "テザリング Wi-Fi に接続成功しました！");
        s_current_ssid = WIFI_SSID_2;
        display_draw_wifi_icon(spi, 2, 0);
        system_voice_play_wifi(spi, SYS_VOICE_WIFI_CONNECTED, "Wi-Fi接続完了！");
        vTaskDelay(pdMS_TO_TICKS(500));
        display_draw_balloon(spi, NULL);
        // 自動再接続タスクを起動
        xTaskCreatePinnedToCore(wifi_reconnect_task, "wifi_reconn", 6144, NULL, 3, NULL, 0);
        return ESP_OK;
    }

    ESP_LOGE(TAG, "すべての Wi-Fi 設定への接続に失敗しました。");
    s_current_ssid = "Offline";
    display_draw_wifi_icon(spi, 0, 0);
    system_voice_play_wifi(spi, SYS_VOICE_WIFI_FAILED, "Wi-Fi接続失敗");
    vTaskDelay(pdMS_TO_TICKS(800));
    display_draw_balloon(spi, NULL);
    // オフラインでも再接続タスクは起動しておく
    xTaskCreatePinnedToCore(wifi_reconnect_task, "wifi_reconn", 6144, NULL, 3, NULL, 0);
    return ESP_FAIL;
}

void wifi_reconnect_force(int ssid_num)
{
    wifi_config_t cfg = {0};
    cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    if (ssid_num == 2) {
        memcpy(cfg.sta.ssid, WIFI_SSID_2, strlen(WIFI_SSID_2));
        memcpy(cfg.sta.password, WIFI_PASS_2, strlen(WIFI_PASS_2));
        s_current_ssid = WIFI_SSID_2;
    } else {
        memcpy(cfg.sta.ssid, WIFI_SSID_1, strlen(WIFI_SSID_1));
        memcpy(cfg.sta.password, WIFI_PASS_1, strlen(WIFI_PASS_1));
        s_current_ssid = WIFI_SSID_1;
    }
    s_retry_num = 0;
    xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);
    esp_wifi_disconnect();
    esp_wifi_set_config(WIFI_IF_STA, &cfg);
    esp_wifi_connect();
    ESP_LOGI(TAG, "wifi_reconnect_force ssid_num=%d", ssid_num);
}

// ── 自動再接続タスク ──
// WiFi切断を検知して自動再接続を試み、吹き出しで状況を表示する
static void wifi_reconnect_task(void *pvParams)
{
    bool was_connected = s_wifi_connected;
    int offline_ticks = 0;      // 未接続が続いている時間の計測 (2秒単位)
    int next_retry_ssid = 1;    // 次に試す SSID 番号 (1と2を交互に)

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(2000));  // 2秒ごとにチェック

        bool now_connected = s_wifi_connected;

        if (!now_connected && !was_connected) {
            // ── 一度も繋がっていない、または両SSIDとも失敗して未接続が続いている ──
            // 15秒ごとに SSID 1→2→1... と交互に自動再試行する
            offline_ticks++;
            if (offline_ticks >= 8) { // 2s × 8 = 16秒ごと
                offline_ticks = 0;
                ESP_LOGI(TAG, "オフライン継続中: SSID%d へ定期再接続を試みます...", next_retry_ssid);
                wifi_reconnect_force(next_retry_ssid);
                next_retry_ssid = (next_retry_ssid == 1) ? 2 : 1;
            }
            was_connected = now_connected;
            continue;
        }
        offline_ticks = 0;

        if (!was_connected && now_connected) {
            // オフライン待機から自動復旧したときも「Wi-Fi再接続完了」を音声でお知らせ
            ESP_LOGI(TAG, "オフラインから Wi-Fi 復旧完了！");
            if (s_lcd_spi && !settings_is_open()) {
                display_draw_wifi_icon(s_lcd_spi, 2, 0);
                system_voice_play_wifi(s_lcd_spi, SYS_VOICE_WIFI_RECONNECTED, "Wi-Fi再接続完了");
                vTaskDelay(pdMS_TO_TICKS(500));
                display_draw_balloon(s_lcd_spi, NULL);
            }
            was_connected = true;
            continue;
        }

        if (was_connected && !now_connected) {
            // 切断を検知！ → 内蔵音声＆吹き出しで通知しつつ再接続を同時開始
            ESP_LOGW(TAG, "Wi-Fi 切断を検知！再接続を開始します...");

            // リトライカウンタをリセットして即座に裏で再接続開始
            s_retry_num = 0;
            xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);
            esp_wifi_connect();

            if (s_lcd_spi && !settings_is_open()) {
                display_draw_wifi_icon(s_lcd_spi, 1, 0);
                system_voice_play_wifi(s_lcd_spi, SYS_VOICE_WIFI_RECONNECTING, "Wi-Fi再接続中");
                display_draw_wifi_icon(s_lcd_spi, 1, 3);
            }

            // 再接続待機 (最大15秒)
            bool reconnected = s_wifi_connected;
            if (!reconnected) {
                EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group,
                        WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
                        pdTRUE, pdFALSE,
                        pdMS_TO_TICKS(15000));
                if (bits & WIFI_CONNECTED_BIT) {
                    reconnected = true;
                }
            }

            if (reconnected) {
                ESP_LOGI(TAG, "Wi-Fi 再接続成功！");
                if (s_lcd_spi && !settings_is_open()) {
                    display_draw_wifi_icon(s_lcd_spi, 2, 0);
                    system_voice_play_wifi(s_lcd_spi, SYS_VOICE_WIFI_RECONNECTED, "Wi-Fi再接続完了");
                    vTaskDelay(pdMS_TO_TICKS(500));
                    display_draw_balloon(s_lcd_spi, NULL);
                }
            } else {
                ESP_LOGE(TAG, "Wi-Fi 再接続失敗");
                s_current_ssid = "Offline";
                if (s_lcd_spi && !settings_is_open()) {
                    display_draw_wifi_icon(s_lcd_spi, 0, 0);
                    system_voice_play_wifi(s_lcd_spi, SYS_VOICE_WIFI_RECONN_FAIL, "Wi-Fi再接続失敗");
                    vTaskDelay(pdMS_TO_TICKS(800));
                    display_draw_balloon(s_lcd_spi, NULL);
                }
            }
        }

        was_connected = now_connected;
    }
}
