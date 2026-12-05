#ifndef WIFI_H
#define WIFI_H

#include "esp_err.h"
#include "driver/spi_master.h"

#include "meebo_config.h"

/**
 * @brief WiFi (Stationモード) の初期化と接続処理を行います。
 *        IPアドレスが取得できるまで待機（ブロッキング）します。
 *        接続中は液晶に吹き出し + WiFiアイコンアニメーションを表示します。
 *        接続後はバックグラウンドで自動再接続タスクを起動します。
 * @param spi LCDのSPIデバイスハンドル
 * @return esp_err_t ESP_OK: 接続成功, ESP_FAIL: 接続失敗
 */
esp_err_t wifi_init_sta(spi_device_handle_t spi);

/**
 * @brief 現在のWiFi接続状態を返します。
 * @return true: 接続中, false: 切断中
 */
bool wifi_is_connected(void);

/**
 * @brief 現在接続中のSSIDを返します。
 * @return SSID文字列へのポインタ（接続中のもの）。未接続時は "Offline"。
 */
const char* wifi_get_ssid(void);

/**
 * @brief 現在接続中のAPの電波強度 (RSSI [dBm]) を返します。未接続時は 0。
 */
int wifi_get_rssi(void);

/**
 * @brief 現在取得しているIPv4アドレス文字列を返します。未取得時は ""。
 */
const char* wifi_get_ip(void);

/**
 * @brief 指定SSIDへ強制再接続します (非ブロッキング)。
 * @param ssid_num 1: WIFI_SSID_1, 2: WIFI_SSID_2
 */
void wifi_reconnect_force(int ssid_num);

/**
 * @brief バッテリー待機時の WiFi Modem Sleep (WIFI_PS_MIN_MODEM) を動的に切替えます。
 *        通話・発話・音声送信時は false (WIFI_PS_NONE) にして遅延ゼロを維持します。
 */
void wifi_set_power_save(bool enable);

#endif // WIFI_H
