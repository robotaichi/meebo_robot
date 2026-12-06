// servo.c — Feetech SCS0009 シリアルバスサーボドライバ (1Mbps 半二重 / Big-Endian)
#include "servo.h"
#include "driver/uart.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>

static const char *TAG = "servo";

#define SERVO_UART_PORT   UART_NUM_1
#define SERVO_BAUD_RATE   1000000

// Feetech SCS 命令コード
#define SCS_INST_PING     0x01
#define SCS_INST_READ     0x02
#define SCS_INST_WRITE    0x03

// Feetech SCS0009 SRAM レジスタアドレス
#define SCS_REG_TORQUE_EN 0x28
#define SCS_REG_GOAL_POS  0x2A  // 6バイト連続: Position(2B) + Time(2B) + Speed(2B) [Big-Endian]

static bool s_uart_ready = false;
static bool s_pan_found  = false;
static bool s_tilt_found = false;
static int  s_tx_pin     = 2;   // デフォルト: CoreS3 Port A (G2=TX, G1=RX)
static int  s_rx_pin     = 1;
static bool s_sleep_posed = false;

static uint8_t scs_checksum(const uint8_t *pkt, size_t len)
{
    uint32_t sum = 0;
    for (size_t i = 2; i < len - 1; i++) {
        sum += pkt[i];
    }
    return (uint8_t)((~sum) & 0xFF);
}

static void scs_send_packet(const uint8_t *pkt, size_t len)
{
    if (!s_uart_ready) return;
    uart_flush_input(SERVO_UART_PORT);
    uart_write_bytes(SERVO_UART_PORT, (const char *)pkt, len);
    uart_wait_tx_done(SERVO_UART_PORT, pdMS_TO_TICKS(10));
}

static bool scs_ping(uint8_t id)
{
    uint8_t pkt[6] = { 0xFF, 0xFF, id, 0x02, SCS_INST_PING, 0x00 };
    pkt[5] = scs_checksum(pkt, sizeof(pkt));
    scs_send_packet(pkt, sizeof(pkt));

    // 半二重バスでは自身の送信エコー(6B)が返ることがあるため、少し余裕を持って最大32B受信し
    // 応答ステータスフレーム (FF FF ID 02 ERR CHK) を探索する
    uint8_t rx[32];
    int n = uart_read_bytes(SERVO_UART_PORT, rx, sizeof(rx), pdMS_TO_TICKS(10));
    if (n < 6) return false;

    for (int i = 0; i <= n - 6; i++) {
        if (rx[i] == 0xFF && rx[i + 1] == 0xFF && rx[i + 2] == id && rx[i + 3] == 0x02) {
            // 送信エコー (rx[i+4] == SCS_INST_PING == 0x01 かつエラーなしではない PING 命令そのまま) を除外
            // サーボからの応答は rx[i+4] = error byte (正常時は 0x00)
            if (rx[i + 4] == 0x00 && scs_checksum(&rx[i], 6) == rx[i + 5]) {
                return true;
            }
        }
    }
    return false;
}

static void scs_set_torque(uint8_t id, bool enable)
{
    uint8_t pkt[8] = {
        0xFF, 0xFF, id, 0x04, SCS_INST_WRITE,
        SCS_REG_TORQUE_EN, enable ? 1 : 0, 0x00
    };
    pkt[7] = scs_checksum(pkt, sizeof(pkt));
    scs_send_packet(pkt, sizeof(pkt));
}

static uint16_t clamp_u16(int v, int lo, int hi)
{
    if (v < lo) return (uint16_t)lo;
    if (v > hi) return (uint16_t)hi;
    return (uint16_t)v;
}

static void scs_write_pos(uint8_t id, uint16_t pos, uint16_t time_ms, uint16_t speed)
{
    // SCS0009 (SCSCL) は Big-Endian (上位バイト先、下位バイト後)
    uint8_t pkt[13] = {
        0xFF, 0xFF, id, 0x09, SCS_INST_WRITE, SCS_REG_GOAL_POS,
        (uint8_t)((pos >> 8) & 0xFF),     (uint8_t)(pos & 0xFF),
        (uint8_t)((time_ms >> 8) & 0xFF), (uint8_t)(time_ms & 0xFF),
        (uint8_t)((speed >> 8) & 0xFF),   (uint8_t)(speed & 0xFF),
        0x00
    };
    pkt[12] = scs_checksum(pkt, sizeof(pkt));
    scs_send_packet(pkt, sizeof(pkt));
}

static bool probe_pin_pair(int tx_pin, int rx_pin)
{
    uart_set_pin(SERVO_UART_PORT, tx_pin, rx_pin, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    vTaskDelay(pdMS_TO_TICKS(5));
    bool p1 = scs_ping(SERVO_ID_PAN);
    bool p2 = scs_ping(SERVO_ID_TILT);
    if (p1 || p2) {
        s_tx_pin = tx_pin;
        s_rx_pin = rx_pin;
        s_pan_found = p1;
        s_tilt_found = p2;
        return true;
    }
    return false;
}

void servo_init(void)
{
    if (s_uart_ready) return;

    const uart_config_t cfg = {
        .baud_rate  = SERVO_BAUD_RATE,
        .data_bits  = UART_DATA_8_BITS,
        .parity     = UART_PARITY_DISABLE,
        .stop_bits  = UART_STOP_BITS_1,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    esp_err_t err = uart_driver_install(SERVO_UART_PORT, 256, 0, 0, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "uart_driver_install failed: %s", esp_err_to_name(err));
        return;
    }
    err = uart_param_config(SERVO_UART_PORT, &cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "uart_param_config failed: %s", esp_err_to_name(err));
        return;
    }
    s_uart_ready = true;

    // Port A (G2/G1 → G1/G2) を最優先で自動検出し、公式 Stack-chan 内部バス (G6/G7) もフォールバック検出
    static const int k_pairs[3][2] = {
        { 2, 1 }, // CoreS3 Port A 標準 (TX=G2, RX=G1)
        { 1, 2 }, // CoreS3 Port A 逆配線 (TX=G1, RX=G2)
        { 6, 7 }, // M5Stack 公式 Stack-chan 内部 M-Bus (TX=G6, RX=G7)
    };
    bool found = false;
    for (int i = 0; i < 3; i++) {
        if (probe_pin_pair(k_pairs[i][0], k_pairs[i][1])) {
            found = true;
            break;
        }
    }

    if (found) {
        ESP_LOGI(TAG, "SCS0009 detected on TX=GPIO%d RX=GPIO%d (Pan ID1=%s, Tilt ID2=%s)",
                 s_tx_pin, s_rx_pin, s_pan_found ? "OK" : "NO", s_tilt_found ? "OK" : "NO");
        scs_set_torque(SERVO_ID_PAN, true);
        vTaskDelay(pdMS_TO_TICKS(2));
        scs_set_torque(SERVO_ID_TILT, true);
        vTaskDelay(pdMS_TO_TICKS(2));
        servo_center(400);
    } else {
        // 未接続/電源OFF時は Port A (TX=G2, RX=G1) を標準セットしておく（後から通電しても即駆動可能）
        s_tx_pin = 2;
        s_rx_pin = 1;
        uart_set_pin(SERVO_UART_PORT, s_tx_pin, s_rx_pin, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
        ESP_LOGI(TAG, "SCS0009 not detected at boot (defaulting to Port A TX=GPIO%d RX=GPIO%d)",
                 s_tx_pin, s_rx_pin);
    }
}

bool servo_is_detected(void)
{
    return s_pan_found || s_tilt_found;
}

void servo_center(uint16_t time_ms)
{
    if (!s_uart_ready) return;
    if (time_ms < 120) time_ms = 120;
    scs_set_torque(SERVO_ID_PAN, true);
    scs_write_pos(SERVO_ID_PAN, SERVO_CENTER_POS, time_ms, 0);
    vTaskDelay(pdMS_TO_TICKS(2));
    scs_set_torque(SERVO_ID_TILT, true);
    scs_write_pos(SERVO_ID_TILT, SERVO_CENTER_POS, time_ms, 0);
    ESP_LOGI(TAG, "Servo -> CENTER (512, 512) in %ums", (unsigned)time_ms);
}

void servo_look_dir(int dir, int role)
{
    if (!s_uart_ready) return;
    if (dir < 1 || dir > 4) {
        servo_center(320);
        return;
    }

    // role==1 (防御: 顔を大きくクイッと向ける) / role==2 (攻撃: 指差し方向へさりげなく頭を向ける)
    const int pan_amp  = (role == 1) ? 150 : 88;  // 約 44度 / 約 26度
    const int tilt_amp = (role == 1) ? 96  : 58;  // 約 28度 / 約 17度
    const uint16_t move_ms = (role == 1) ? 240 : 260;

    int pan_delta  = 0;
    int tilt_delta = 0;
    if (dir == 1)      tilt_delta = -tilt_amp; // 上 (UP)
    else if (dir == 2) tilt_delta = +tilt_amp; // 下 (DOWN)
    else if (dir == 3) pan_delta  = +pan_amp;  // 左 (LEFT: プレイヤーから見て左)
    else if (dir == 4) pan_delta  = -pan_amp;  // 右 (RIGHT: プレイヤーから見て右)

#if SERVO_PAN_INVERT
    pan_delta = -pan_delta;
#endif
#if SERVO_TILT_INVERT
    tilt_delta = -tilt_delta;
#endif

    uint16_t pan_pos  = clamp_u16(SERVO_CENTER_POS + pan_delta,  SERVO_PAN_MIN,  SERVO_PAN_MAX);
    uint16_t tilt_pos = clamp_u16(SERVO_CENTER_POS + tilt_delta, SERVO_TILT_MIN, SERVO_TILT_MAX);

    scs_set_torque(SERVO_ID_PAN, true);
    scs_write_pos(SERVO_ID_PAN, pan_pos, move_ms, 0);
    vTaskDelay(pdMS_TO_TICKS(2));
    scs_set_torque(SERVO_ID_TILT, true);
    scs_write_pos(SERVO_ID_TILT, tilt_pos, move_ms, 0);

    static const char *const k_dir_names[5] = { "CENTER", "UP", "DOWN", "LEFT", "RIGHT" };
    ESP_LOGI(TAG, "Servo look %s (role=%d) -> pan=%u tilt=%u (%ums)",
             k_dir_names[dir], role, (unsigned)pan_pos, (unsigned)tilt_pos, (unsigned)move_ms);
}

void servo_set_sleep_pose(bool sleeping)
{
    if (!s_uart_ready || sleeping == s_sleep_posed) return;
    s_sleep_posed = sleeping;
    if (sleeping) {
        int tilt_d = SERVO_TILT_INVERT ? -55 : +55;
        uint16_t tilt_pos = clamp_u16(SERVO_CENTER_POS + tilt_d, SERVO_TILT_MIN, SERVO_TILT_MAX);
        scs_write_pos(SERVO_ID_PAN, SERVO_CENTER_POS, 500, 0);
        vTaskDelay(pdMS_TO_TICKS(2));
        scs_write_pos(SERVO_ID_TILT, tilt_pos, 500, 0);
        vTaskDelay(pdMS_TO_TICKS(520));
        // 睡眠中は静かに脱力して発熱・消費電力をゼロにする
        scs_set_torque(SERVO_ID_PAN, false);
        vTaskDelay(pdMS_TO_TICKS(2));
        scs_set_torque(SERVO_ID_TILT, false);
    } else {
        servo_center(450);
    }
}
