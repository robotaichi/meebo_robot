// board.c — M5Stack CoreS3 ハードウェア初期化
// 移植元: phase2-team-sushi-main/examples/stackchan-demo/firmware/src/board.rs
#include "board.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>

static const char *TAG = "board";

// ── I2C ヘルパー ──

static void i2c_write_reg(uint8_t addr, uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = {reg, val};
    i2c_master_write_to_device(I2C_PORT, addr, buf, 2, pdMS_TO_TICKS(100));
}

static bool i2c_read_reg(uint8_t addr, uint8_t reg, uint8_t *val)
{
    // 分離 write→read (board.rs rd_reg と同一方式)
    if (i2c_master_write_to_device(I2C_PORT, addr, &reg, 1, pdMS_TO_TICKS(100)) != ESP_OK)
        return false;
    if (i2c_master_read_from_device(I2C_PORT, addr, val, 1, pdMS_TO_TICKS(100)) != ESP_OK)
        return false;
    return true;
}

// ── I2C バス初期化 ──

esp_err_t board_i2c_init(void)
{
    i2c_config_t conf = {
        .mode = I2C_MODE_MASTER,
        .sda_io_num = I2C_SDA_PIN,
        .scl_io_num = I2C_SCL_PIN,
        .sda_pullup_en = GPIO_PULLUP_ENABLE,
        .scl_pullup_en = GPIO_PULLUP_ENABLE,
        .master.clk_speed = I2C_FREQ_HZ,
    };
    esp_err_t err = i2c_param_config(I2C_PORT, &conf);
    if (err != ESP_OK) return err;
    return i2c_driver_install(I2C_PORT, I2C_MODE_MASTER, 0, 0, 0);
}

// ── 電源 ON (board.rs power_on() と同一シーケンス) ──

void board_power_on(void)
{
    ESP_LOGI(TAG, "Power ON: AXP2101 + AW9523");

    // AXP2101: LDO enable + 3.3V / 1.8V 設定
    i2c_write_reg(AXP2101_ADDR, 0x90, 0xBF);  // LDO enable control 0
    i2c_write_reg(AXP2101_ADDR, 0x92, 0x0D);  // ALDO1 = 1.8V (for AW88298 smart amp)
    i2c_write_reg(AXP2101_ADDR, 0x93, 0x1C);  // ALDO2 = 3.3V (for ES7210 mic)
    i2c_write_reg(AXP2101_ADDR, 0x94, 0x1C);  // ALDO3 = 3.3V
    i2c_write_reg(AXP2101_ADDR, 0x95, 0x1C);  // ALDO4 = 3.3V (TF/LCD)
    // PWRON 設定: ONLEVEL=128ms(00), OFFLEVEL=8s(10), IRQLEVEL=1.5s(01)
    // → 電源ボタン約1.5秒長押しで PKEY_LONG_IRQ を検知し、強制断(8秒)前に「おやすみ〜」演出を実行できる!
    i2c_write_reg(AXP2101_ADDR, 0x27, 0x18);
    i2c_write_reg(AXP2101_ADDR, 0x69, 0x11);  // CHG LED off
    // AXP2101 INTEN1 (0x41): PKEY_SHORT_IRQ (bit3) + PKEY_LONG_IRQ (bit2) 有効化 & 起動時フラグクリア
    uint8_t irq_en1 = 0;
    if (i2c_read_reg(AXP2101_ADDR, 0x41, &irq_en1)) {
        i2c_write_reg(AXP2101_ADDR, 0x41, (uint8_t)(irq_en1 | 0x0C));
    } else {
        i2c_write_reg(AXP2101_ADDR, 0x41, 0x0C);
    }
    i2c_write_reg(AXP2101_ADDR, 0x49, 0xFF);  // INTSTS1 クリア (起動時の押下残りを消去)

    // AXP2101: VBAT ADC 計測と Fuel Gauge を有効化 (バッテリー残量取得用)
    uint8_t adc_en = 0;
    if (i2c_read_reg(AXP2101_ADDR, 0x30, &adc_en)) {
        i2c_write_reg(AXP2101_ADDR, 0x30, (uint8_t)(adc_en | 0x01));  // bit0: VBAT ADC enable
    }
    uint8_t chg_en = 0;
    if (i2c_read_reg(AXP2101_ADDR, 0x18, &chg_en)) {
        i2c_write_reg(AXP2101_ADDR, 0x18, (uint8_t)(chg_en | 0x08));  // bit3: Fuel Gauge enable
    }
    vTaskDelay(pdMS_TO_TICKS(10));

    // AW9523: GPIO 拡張 — LCD/Touch reset, backlight
    i2c_write_reg(AW9523_ADDR, 0x02, 0b00000101);  // P0 出力値
    i2c_write_reg(AW9523_ADDR, 0x03, 0b00000011);  // P1 出力値
    i2c_write_reg(AW9523_ADDR, 0x04, 0b00011000);  // P0 方向 (0=出力)
    i2c_write_reg(AW9523_ADDR, 0x05, 0b00001100);  // P1 方向
    i2c_write_reg(AW9523_ADDR, 0x11, 0b00010000);  // GCR: P0 push-pull
    i2c_write_reg(AW9523_ADDR, 0x12, 0xFF);        // P0 LED→GPIO
    i2c_write_reg(AW9523_ADDR, 0x13, 0xFF);        // P1 LED→GPIO
    vTaskDelay(pdMS_TO_TICKS(10));

    // LCD reset: P1 bit1 を Low→High
    i2c_write_reg(AW9523_ADDR, 0x03, 0b00000001);
    vTaskDelay(pdMS_TO_TICKS(20));
    i2c_write_reg(AW9523_ADDR, 0x03, 0b00000011);
    vTaskDelay(pdMS_TO_TICKS(50));

    ESP_LOGI(TAG, "Power ON complete");
}

// ── LCD SPI 初期化 ──

// ILI9342C 初期化コマンド列
static void lcd_send_cmd(spi_device_handle_t spi, uint8_t cmd)
{
    gpio_set_level(LCD_DC_PIN, 0);  // Command mode
    spi_transaction_t t = { .length = 8, .tx_buffer = &cmd };
    spi_device_transmit(spi, &t);
}

static void lcd_send_data(spi_device_handle_t spi, const uint8_t *data, int len)
{
    if (len == 0) return;
    gpio_set_level(LCD_DC_PIN, 1);  // Data mode
    spi_transaction_t t = { .length = len * 8, .tx_buffer = data };
    spi_device_transmit(spi, &t);
}

static void lcd_send_data_byte(spi_device_handle_t spi, uint8_t val)
{
    lcd_send_data(spi, &val, 1);
}

esp_err_t board_lcd_init(spi_device_handle_t *out_spi)
{
    ESP_LOGI(TAG, "LCD init: ILI9342C (SPI, 320x240)");

    // DC ピンを GPIO 出力に設定
    gpio_set_direction(LCD_DC_PIN, GPIO_MODE_OUTPUT);

    // SPI バス初期化
    spi_bus_config_t buscfg = {
        .mosi_io_num = LCD_MOSI_PIN,
        .miso_io_num = -1,
        .sclk_io_num = LCD_SCLK_PIN,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LCD_WIDTH * LCD_HEIGHT * 2,
    };
    esp_err_t err = spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) return err;

    // SPI デバイス追加
    spi_device_interface_config_t devcfg = {
        .clock_speed_hz = 40 * 1000 * 1000,  // 40MHz (main.rs と同一)
        .mode = 0,
        .spics_io_num = LCD_CS_PIN,
        .queue_size = 7,
    };
    err = spi_bus_add_device(SPI2_HOST, &devcfg, out_spi);
    if (err != ESP_OK) return err;

    spi_device_handle_t spi = *out_spi;

    // ILI9342C 初期化シーケンス (mipidsi Builder と同等)
    lcd_send_cmd(spi, 0x01);  // Software Reset
    vTaskDelay(pdMS_TO_TICKS(150));

    lcd_send_cmd(spi, 0x11);  // Sleep Out
    vTaskDelay(pdMS_TO_TICKS(150));

    // MADCTL: BGR color order (main.rs ColorOrder::Bgr)
    lcd_send_cmd(spi, 0x36);
    lcd_send_data_byte(spi, 0x08);  // BGR

    // Pixel Format: 16bit (RGB565)
    lcd_send_cmd(spi, 0x3A);
    lcd_send_data_byte(spi, 0x55);

    // Display Inversion ON (main.rs ColorInversion::Inverted)
    lcd_send_cmd(spi, 0x21);

    // Display ON
    lcd_send_cmd(spi, 0x29);
    vTaskDelay(pdMS_TO_TICKS(50));

    // WRCTRLD (0x53): バックライト輝度制御を有効化 (BCTRL=1, DD=1, BL=1)
    // CABC 対応パネルでは後述の WRDISBV (0x51) で輝度を変更できる
    lcd_send_cmd(spi, 0x53);
    lcd_send_data_byte(spi, 0x2C);
    lcd_send_cmd(spi, 0x51);  // WRDISBV: 初期輝度を最大値に
    lcd_send_data_byte(spi, 0xFF);

    ESP_LOGI(TAG, "LCD init complete");
    return ESP_OK;
}

// ── ES7210 マイク初期化 (board.rs es7210_init_at() と同一) ──

static esp_err_t i2c_write_reg_err(uint8_t addr, uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = {reg, val};
    return i2c_master_write_to_device(I2C_PORT, addr, buf, 2, pdMS_TO_TICKS(100));
}

void board_es7210_init(void)
{
    ESP_LOGI(TAG, "ES7210 mic init");
    
    // アドレス 0x40 と 0x41 の両方でチップID (0xFD, 0xFE) の読み取りを試す
    uint8_t target_addr = ES7210_ADDR;
    uint8_t id_h = 0, id_l = 0;
    bool read_ok = false;

    // 0x40 を試す
    read_ok = i2c_read_reg(0x40, 0xFD, &id_h);
    read_ok &= i2c_read_reg(0x40, 0xFE, &id_l);
    if (read_ok && id_h == 0x72 && id_l == 0x10) {
        target_addr = 0x40;
        ESP_LOGI(TAG, "ES7210 detected at 0x40 (ID: 0x7210)");
    } else {
        if (read_ok) {
            ESP_LOGW(TAG, "Device at 0x40 returned ID: 0x%02X%02X (Not ES7210)", id_h, id_l);
        }
        // 0x41 を試す
        read_ok = i2c_read_reg(0x41, 0xFD, &id_h);
        read_ok &= i2c_read_reg(0x41, 0xFE, &id_l);
        if (read_ok && id_h == 0x72 && id_l == 0x10) {
            target_addr = 0x41;
            ESP_LOGI(TAG, "ES7210 detected at 0x41 (ID: 0x7210)");
        } else {
            if (read_ok) {
                ESP_LOGW(TAG, "Device at 0x41 returned ID: 0x%02X%02X (Not ES7210)", id_h, id_l);
            }
            ESP_LOGE(TAG, "ES7210 not detected at 0x40 or 0x41. Proceeding with default 0x40...");
        }
    }

    // リセット
    if (i2c_write_reg_err(target_addr, 0x00, 0xFF) != ESP_OK) {
        ESP_LOGE(TAG, "ES7210 Reset write failed!");
    }

    static const uint8_t seq[][2] = {
        {0x00, 0x41}, {0x01, 0x1f}, {0x06, 0x00},
        {0x07, 0x20}, {0x08, 0x10}, {0x09, 0x30},
        {0x0A, 0x30}, {0x20, 0x0a}, {0x21, 0x2a},
        {0x22, 0x0a}, {0x23, 0x2a}, {0x02, 0xC1},
        {0x04, 0x01}, {0x05, 0x00}, {0x11, 0x60},
        {0x40, 0x42}, {0x41, 0x70}, {0x42, 0x70},
        {0x43, 0x1B}, {0x44, 0x1B},  // MIC1/2 gain
        {0x45, 0x00}, {0x46, 0x00},
        {0x47, 0x00}, {0x48, 0x00}, {0x49, 0x00}, {0x4A, 0x00},
        {0x4B, 0x00},  // MIC1/2 power ON
        {0x4C, 0xFF}, {0x01, 0x14},
    };
    
    int failed_writes = 0;
    for (int i = 0; i < sizeof(seq) / sizeof(seq[0]); i++) {
        if (i2c_write_reg_err(target_addr, seq[i][0], seq[i][1]) != ESP_OK) {
            failed_writes++;
        }
    }
    
    if (failed_writes > 0) {
        ESP_LOGE(TAG, "ES7210 init: %d register writes failed on 0x%02X!", failed_writes, target_addr);
    } else {
        ESP_LOGI(TAG, "ES7210 register writes complete on 0x%02X", target_addr);
    }
    
    vTaskDelay(pdMS_TO_TICKS(10));
}

// ── バックライト輝度制御 ──
// AW9523 P0.2 の GPIO ON/OFF のみ。
// AW9523 LED DIM / AXP2101 LDO 電圧変更はいずれも副作用があるため使わない。

void board_set_brightness(int pct)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;

    i2c_write_reg(AW9523_ADDR, 0x12, 0xFF);  // GPIO モード維持
    if (pct == 0) {
        i2c_write_reg(AW9523_ADDR, 0x02, 0b00000001);  // P0.2=LOW (消灯)
    } else {
        i2c_write_reg(AW9523_ADDR, 0x02, 0b00000101);  // P0.2=HIGH (全灯)
    }
}

// ── FT6336 タッチ読み取り (I2Cノイズ・誤検知・Event Flag 厳格フィルタ付き) ──

bool board_touch_read(int *x, int *y)
{
    uint8_t buf[5];
    uint8_t reg = 0x02;  // REG_TD_STATUS
    if (i2c_master_write_to_device(I2C_PORT, FT6336_ADDR, &reg, 1, pdMS_TO_TICKS(50)) != ESP_OK)
        return false;
    if (i2c_master_read_from_device(I2C_PORT, FT6336_ADDR, buf, 5, pdMS_TO_TICKS(50)) != ESP_OK)
        return false;

    // FT6336U は最大 2 点マルチタッチ。0 や 3..15 (0xFF ノイズ含む) は無効として破棄
    uint8_t touches = buf[0] & 0x0F;
    if (touches == 0 || touches > 2)
        return false;

    // Event Flag (P1_XH bit[7:6]): 0=Press Down, 2=Contact のみ有効 (1=Lift Up, 3=No Event は除外)
    uint8_t ev = (buf[1] >> 6) & 0x03;
    if (ev != 0 && ev != 2)
        return false;

    // Touch ID (P1_YH bit[7:4]): 0x0F は未検出・バス浮き異常値のため除外
    uint8_t tid = (buf[3] >> 4) & 0x0F;
    if (tid == 0x0F)
        return false;

    int rx = (((buf[1] & 0x0F) << 8) | buf[2]);
    int ry = (((buf[3] & 0x0F) << 8) | buf[4]);

    // 画面範囲外 (0..319, 0..239) や (0,0) スパイクを完全除外
    if (rx < 0 || rx >= LCD_WIDTH || ry < 0 || ry >= LCD_HEIGHT)
        return false;
    if (rx == 0 && ry == 0)
        return false;

    *x = rx;
    *y = ry;
    return true;
}

// ── AXP2101 バッテリー残量・電源状態読み取り ──

bool board_read_battery(board_battery_t *out)
{
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    out->pct = -1;

    uint8_t st1 = 0, st2 = 0, raw_pct = 0xFF, v_hi = 0, v_lo = 0;
    bool ok = true;
    ok &= i2c_read_reg(AXP2101_ADDR, 0x00, &st1);     // PMU Status 1
    ok &= i2c_read_reg(AXP2101_ADDR, 0x01, &st2);     // PMU Status 2
    ok &= i2c_read_reg(AXP2101_ADDR, 0xA4, &raw_pct); // Battery Percentage (Fuel Gauge)
    ok &= i2c_read_reg(AXP2101_ADDR, 0x34, &v_hi);    // VBAT ADC High 6 bits
    ok &= i2c_read_reg(AXP2101_ADDR, 0x35, &v_lo);    // VBAT ADC Low 8 bits

    if (!ok) {
        ESP_LOGW(TAG, "AXP2101 battery I2C read failed");
        return false;
    }

    out->vbus_present    = (st1 & (1u << 5)) != 0;
    out->battery_present = (st1 & (1u << 3)) != 0;

    uint8_t cur_dir = (st2 >> 5) & 0x03;  // 01=charging, 10=discharging, 00=standby
    uint8_t chg_st  = st2 & 0x07;         // 4=charge done
    out->charging    = (cur_dir == 0x01);
    out->charge_done = (chg_st == 0x04);

    out->voltage_mv = (((int)(v_hi & 0x3F)) << 8) | (int)v_lo;

    if (out->battery_present) {
        if (raw_pct <= 100) {
            out->pct = (int)raw_pct;
        } else if (out->voltage_mv >= 2500 && out->voltage_mv <= 4500) {
            int est = ((out->voltage_mv - 3300) * 100) / (4200 - 3300);
            if (est < 0) est = 0;
            if (est > 100) est = 100;
            out->pct = est;
        }
    }

    out->valid = true;

    static bool s_logged_once = false;
    if (!s_logged_once) {
        s_logged_once = true;
        ESP_LOGI(TAG, "AXP2101 initial: st1=0x%02X st2=0x%02X raw_pct=%u vbat=%dmV -> pct=%d%% pres=%d chg=%d done=%d vbus=%d",
                 st1, st2, raw_pct, out->voltage_mv, out->pct,
                 out->battery_present, out->charging, out->charge_done, out->vbus_present);
    }
    return true;
}

// ── AXP2101 電源ボタンイベント検知 & 安全電源 OFF ──

int board_poll_power_key(void)
{
    uint8_t st = 0;
    if (!i2c_read_reg(AXP2101_ADDR, 0x49, &st)) {
        return 0;
    }
    uint8_t pkey_bits = st & 0x0F;
    if (pkey_bits != 0) {
        // ラッチされた電源ボタン割り込みフラグを write-1-to-clear
        i2c_write_reg(AXP2101_ADDR, 0x49, pkey_bits);
    }
    if (st & 0x04) {
        // bit2: PKEY_LONG_IRQ (約1.5秒長押し → 電源OFF要求!)
        ESP_LOGI(TAG, "AXP2101 Power Key LONG press detected (0x%02X)", st);
        return 2;
    }
    if (st & 0x08) {
        // bit3: PKEY_SHORT_IRQ (短押し)
        ESP_LOGI(TAG, "AXP2101 Power Key SHORT press detected (0x%02X)", st);
        return 1;
    }
    return 0;
}

void board_power_off(void)
{
    ESP_LOGI(TAG, "Power OFF: turning off backlight and AXP2101 rails...");
    board_set_brightness(0);
    vTaskDelay(pdMS_TO_TICKS(80));

    // AXP2101 Reg 0x10 (PMU Common Config) bit0 = SOFT_OFF
    uint8_t cfg = 0;
    if (i2c_read_reg(AXP2101_ADDR, 0x10, &cfg)) {
        i2c_write_reg(AXP2101_ADDR, 0x10, (uint8_t)(cfg | 0x01));
    } else {
        i2c_write_reg(AXP2101_ADDR, 0x10, 0x01);
    }
    vTaskDelay(pdMS_TO_TICKS(300));

    // USB給電中などでソフトOFF後も電源が維持される場合のフェイルセーフ: 完全ディープスリープへ移行
    ESP_LOGI(TAG, "Entering deep sleep standby after power off request");
    esp_deep_sleep_start();
}
