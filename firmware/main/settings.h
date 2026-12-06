#pragma once
#include "driver/spi_master.h"
#include <stdbool.h>

void settings_init(void);   // NVS から音量・ハンズフリー設定を復元
void settings_open(spi_device_handle_t spi);
void settings_close(spi_device_handle_t spi);
bool settings_is_open(void);
bool settings_get_handsfree(void);
bool settings_get_sleep(void);
void settings_set_sleep(bool sleeping);
bool settings_consume_poweroff_request(void);
int  settings_consume_reconnect_request(void); // 0=なし, 1=サーバー再接続(未Wi-Fi時はWi-Fiも), 2=Wi-Fi強制再接続
void settings_handle_touch(spi_device_handle_t spi, int tx, int ty,
                           bool touched, bool was_touched);
