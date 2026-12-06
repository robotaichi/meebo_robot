// system_voice.h — オフライン内蔵音声 (ずんだもん 12kHz IMA-ADPCM) + 起床/就寝/Wi-Fi演出
#pragma once

#include "driver/spi_master.h"
#include <stdbool.h>

typedef enum {
    SYS_VOICE_WIFI_CONNECTING = 0,
    SYS_VOICE_WIFI_CONNECTED,
    SYS_VOICE_WIFI_SWITCHING,
    SYS_VOICE_WIFI_FAILED,
    SYS_VOICE_WIFI_RECONNECTING,
    SYS_VOICE_WIFI_RECONNECTED,
    SYS_VOICE_WIFI_RECONN_FAIL,
    SYS_VOICE_SRV_CONNECTING,
    SYS_VOICE_SRV_CONNECTED,
    SYS_VOICE_SRV_DISCONNECTED,
    SYS_VOICE_SRV_RECONNECTED,
} sys_voice_wifi_t;

// 電源ON時: すやすや寝顔から「あーよく寝た！おはよう！」と目を覚ます起床演出＋音声
void system_voice_play_wakeup(spi_device_handle_t spi);

// 電源OFF時: 眠そうにまぶたを閉じて「ふぁー、ねむくなっちゃった。おやすみー」と寝落ちしてから電源OFF
void system_voice_play_shutdown(spi_device_handle_t spi);

// Wi-Fi 各種状態: 吹き出し表示(「Wi-Fi」表記統一) + オフライン内蔵音声 + 口パク/表情演出
void system_voice_play_wifi(spi_device_handle_t spi, sys_voice_wifi_t kind, const char *balloon_text);
