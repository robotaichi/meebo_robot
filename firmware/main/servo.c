// servo.c — Feetech SCS0009 シリアルバスサーボドライバ (1Mbps 半二重 / Big-Endian)
#include "servo.h"
#include "driver/uart.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <math.h>
#include <string.h>

static const char *TAG = "servo";

#define SERVO_UART_PORT   UART_NUM_1
#define SERVO_BAUD_RATE   1000000

// Feetech SCS 命令コード
#define SCS_INST_PING     0x01
#define SCS_INST_READ     0x02
#define SCS_INST_WRITE    0x03

// Feetech SCS0009 SRAM レジスタアドレス
#define SCS_REG_TORQUE_EN    0x28
#define SCS_REG_GOAL_POS     0x2A  // 6バイト連続: Position(2B) + Time(2B) + Speed(2B) [Big-Endian]
#define SCS_REG_PRESENT_POS  0x38  // 現在位置 (2B Big-Endian)

static bool s_uart_ready = false;
static bool s_pan_found  = false;
static bool s_tilt_found = false;
static int  s_tx_pin     = 6;   // デフォルト: Stack-chan K151 内部 UART (G6=TX, G7=RX)
static int  s_rx_pin     = 7;
static bool s_is_k151    = true;
static bool s_sleep_posed = false;
static uint16_t s_pan_center  = 460;
static uint16_t s_tilt_center = 660;
static uint16_t s_cur_pan     = 460;
static uint16_t s_cur_tilt    = 660;

// 非ブロッキング・モーションシーケンサ (あたり見渡し / うなずき / 首振り)
typedef struct {
    int16_t  d_pan;
    int16_t  d_tilt; // 正=+上, 負=-下
    uint16_t move_ms;
    uint16_t hold_ms;
} servo_step_t;

static const servo_step_t *s_seq = NULL;
static int     s_seq_len = 0;
static int     s_seq_idx = 0;
static int64_t s_seq_next_ms = 0;

// 連続・低速パン/チルト見渡しスイープ状態 (断続ゼロの滑らか正弦曲線)
static bool    s_sweep_active = false;
static int64_t s_sweep_start_ms = 0;
static int64_t s_sweep_last_ms = 0;
#define SERVO_SWEEP_DURATION_MS  5600
#define SERVO_SWEEP_STEP_MS      70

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
    uart_wait_tx_done(SERVO_UART_PORT, pdMS_TO_TICKS(20));
}

static bool scs_ping(uint8_t id)
{
    uint8_t pkt[6] = { 0xFF, 0xFF, id, 0x02, SCS_INST_PING, 0x00 };
    pkt[5] = scs_checksum(pkt, sizeof(pkt));
    scs_send_packet(pkt, sizeof(pkt));

    // 半二重バスでは自身の送信エコー(6B)が先頭に返ることがあるため、
    // エコーをスキップしつつ応答ステータスフレーム (FF FF ID 02 ERR CHK) を探索する
    uint8_t rx[32];
    int n = uart_read_bytes(SERVO_UART_PORT, rx, sizeof(rx), pdMS_TO_TICKS(12));
    if (n < 6) return false;

    int start = 0;
    if (n >= 6 && memcmp(rx, pkt, 6) == 0) {
        start = 6;
    }
    for (int i = start; i <= n - 6; i++) {
        if (rx[i] == 0xFF && rx[i + 1] == 0xFF && rx[i + 2] == id && rx[i + 3] == 0x02) {
            if (scs_checksum(&rx[i], 6) == rx[i + 5]) {
                return true;
            }
        }
    }
    return false;
}

static bool scs_read_word(uint8_t id, uint8_t reg, uint16_t *out_val)
{
    uint8_t pkt[8] = { 0xFF, 0xFF, id, 0x04, SCS_INST_READ, reg, 0x02, 0x00 };
    pkt[7] = scs_checksum(pkt, sizeof(pkt));
    scs_send_packet(pkt, sizeof(pkt));

    uint8_t rx[32];
    int n = uart_read_bytes(SERVO_UART_PORT, rx, sizeof(rx), pdMS_TO_TICKS(12));
    if (n < 8) return false;

    int start = 0;
    if (n >= 8 && memcmp(rx, pkt, 8) == 0) {
        start = 8;
    }
    for (int i = start; i <= n - 8; i++) {
        if (rx[i] == 0xFF && rx[i + 1] == 0xFF && rx[i + 2] == id && rx[i + 3] == 0x04) {
            if (scs_checksum(&rx[i], 8) == rx[i + 7]) {
                *out_val = (uint16_t)(((uint16_t)rx[i + 5] << 8) | rx[i + 6]);
                return true;
            }
        }
    }
    return false;
}

static bool scs_read_pos(uint8_t id, uint16_t *out_pos)
{
    return scs_read_word(id, SCS_REG_PRESENT_POS, out_pos);
}

// 半二重バス衝突防止: WRITE 応答 (6B ACK @ 1Mbps ≈ 210us) の完了をマイクロ秒単位で確実に待ってから排出
// (CONFIG_FREERTOS_HZ=100 環境では pdMS_TO_TICKS(4)==0 になるため esp_rom_delay_us を使用!)
static void scs_wait_ack(uint8_t id)
{
    (void)id;
    esp_rom_delay_us(1200);
    uart_flush_input(SERVO_UART_PORT);
}

static void scs_set_torque(uint8_t id, bool enable)
{
    uint8_t pkt[8] = {
        0xFF, 0xFF, id, 0x04, SCS_INST_WRITE,
        SCS_REG_TORQUE_EN, enable ? 1 : 0, 0x00
    };
    pkt[7] = scs_checksum(pkt, sizeof(pkt));
    scs_send_packet(pkt, sizeof(pkt));
    scs_wait_ack(id);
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
    scs_wait_ack(id);
}

static bool probe_pin_pair(int tx_pin, int rx_pin)
{
    uart_set_pin(SERVO_UART_PORT, tx_pin, rx_pin, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    vTaskDelay(pdMS_TO_TICKS(10));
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

static void servo_move_abs_clamped(int pan_raw, int tilt_raw, uint16_t time_ms)
{
    if (!s_uart_ready) return;
    if (time_ms < 120) time_ms = 120;
    int tilt_lo = s_is_k151 ? 620 : SERVO_TILT_MIN;
    int tilt_hi = s_is_k151 ? 875 : SERVO_TILT_MAX;
    uint16_t p = clamp_u16(pan_raw,  SERVO_PAN_MIN, SERVO_PAN_MAX);
    uint16_t t = clamp_u16(tilt_raw, tilt_lo,       tilt_hi);
    s_cur_pan  = p;
    s_cur_tilt = t;
    scs_write_pos(SERVO_ID_PAN, p, time_ms, 0);
    scs_write_pos(SERVO_ID_TILT, t, time_ms, 0);
}

// d_pan (+=左/プレイヤーから見て左), d_tilt (+=上, -=下) を物理向きへ変換して移動
static void servo_move_offset(int d_pan, int d_tilt, uint16_t time_ms)
{
#if SERVO_PAN_INVERT
    d_pan = -d_pan;
#endif
    // K151 は raw 増加=上向き (angleLimit 30..870)、外部標準サーボは raw 減少=上向き
    int raw_dt = s_is_k151 ? d_tilt : -d_tilt;
#if SERVO_TILT_INVERT
    raw_dt = -raw_dt;
#endif
    servo_move_abs_clamped((int)s_pan_center + d_pan, (int)s_tilt_center + raw_dt, time_ms);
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

    // 公式 Stack-chan K151 内部 UART (G6/G7) → Port A (G2/G1, G1/G2) → Port C (G17/G18) の順に自動検出
    static const int k_pairs[6][2] = {
        { 6,  7 }, // M5Stack 公式 Stack-chan K151 内部バス (TX=G6, RX=G7)
        { 7,  6 }, // 内部バス逆配線 (TX=G7, RX=G6)
        { 2,  1 }, // CoreS3 Port A 標準 (TX=G2, RX=G1)
        { 1,  2 }, // CoreS3 Port A 逆配線 (TX=G1, RX=G2)
        { 17, 18 }, // CoreS3 Port C 標準 (TX=G17, RX=G18)
        { 18, 17 }, // CoreS3 Port C 逆配線 (TX=G18, RX=G17)
    };
    bool found = false;
    for (int i = 0; i < 6; i++) {
        if (probe_pin_pair(k_pairs[i][0], k_pairs[i][1])) {
            found = true;
            break;
        }
    }

    if (found) {
        uint16_t cur_pan = 0, cur_tilt = 0;
        uint16_t pmin = 0, pmax = 0, tmin = 0, tmax = 0;
        bool rp = s_pan_found  && scs_read_pos(SERVO_ID_PAN,  &cur_pan);
        bool rt = s_tilt_found && scs_read_pos(SERVO_ID_TILT, &cur_tilt);
        scs_read_word(SERVO_ID_PAN,  9,  &pmin);
        scs_read_word(SERVO_ID_PAN,  11, &pmax);
        scs_read_word(SERVO_ID_TILT, 9,  &tmin);
        scs_read_word(SERVO_ID_TILT, 11, &tmax);
        ESP_LOGI(TAG, "SCS0009 detected on TX=GPIO%d RX=GPIO%d (Pan ID1=%s pos=%u [%u..%u], Tilt ID2=%s pos=%u [%u..%u])",
                 s_tx_pin, s_rx_pin,
                 s_pan_found ? "OK" : "NO", rp ? (unsigned)cur_pan : 0, (unsigned)pmin, (unsigned)pmax,
                 s_tilt_found ? "OK" : "NO", rt ? (unsigned)cur_tilt : 0, (unsigned)tmin, (unsigned)tmax);
        // K151 内部バス (G6/G7) 検出時は公式 zero_pos 基準 (Pan=460, Tilt=660: 下向き顎ストッパ余裕＋上向き可動域確保)
        s_is_k151 = (s_tx_pin == 6 && s_rx_pin == 7);
        if (s_is_k151) {
            s_pan_center  = 460;
            s_tilt_center = 660;
        } else {
            s_pan_center  = SERVO_CENTER_POS;
            s_tilt_center = SERVO_CENTER_POS;
        }
        s_cur_pan  = s_pan_center;
        s_cur_tilt = s_tilt_center;
        scs_set_torque(SERVO_ID_PAN, true);
        scs_set_torque(SERVO_ID_TILT, true);
        servo_move_offset(0, +55, 260);
        vTaskDelay(pdMS_TO_TICKS(320));
        uint16_t peak_t = 0;
        scs_read_pos(SERVO_ID_TILT, &peak_t);
        servo_center(280);
        vTaskDelay(pdMS_TO_TICKS(340));
        uint16_t after_p = 0, after_t = 0;
        scs_read_pos(SERVO_ID_PAN, &after_p);
        scs_read_pos(SERVO_ID_TILT, &after_t);
        ESP_LOGI(TAG, "Servo wake verify -> tilt_up=%u, center pan=%u tilt=%u",
                 (unsigned)peak_t, (unsigned)after_p, (unsigned)after_t);
    } else {
        // 未検出時は Stack-chan K151 標準 (TX=G6, RX=G7) をセット
        s_tx_pin = 6;
        s_rx_pin = 7;
        s_is_k151 = true;
        uart_set_pin(SERVO_UART_PORT, s_tx_pin, s_rx_pin, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
        ESP_LOGW(TAG, "SCS0009 not detected on G6/7, G2/1, G17/18 (defaulting to TX=GPIO%d RX=GPIO%d)",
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
    s_seq = NULL;
    s_seq_len = 0;
    s_sweep_active = false;
    servo_move_abs_clamped(s_pan_center, s_tilt_center, time_ms);
    ESP_LOGI(TAG, "Servo -> CENTER (%u, %u) in %ums", (unsigned)s_pan_center, (unsigned)s_tilt_center, (unsigned)time_ms);
}

void servo_look_dir(int dir, int role)
{
    if (!s_uart_ready) return;
    s_seq = NULL;
    s_seq_len = 0;
    s_sweep_active = false;
    if (dir < 1 || dir > 4) {
        servo_center(320);
        return;
    }

    // role==1 (防御: 顔を大きくクイッと向ける) / role==2 (攻撃: 指差し方向へさりげなく頭を向ける)
    const int pan_amp   = (role == 1) ? 150 : 90;  // 約 47度 / 約 28度
    const int up_amp    = (role == 1) ? 125 : 75;  // 上向き
    const int down_amp  = (role == 1) ? 40  : 30;  // 下向き (K151 下限 620 保護)
    const uint16_t move_ms = (role == 1) ? 240 : 260;

    int d_pan  = 0;
    int d_tilt = 0;
    if (dir == 1)      d_tilt = +up_amp;   // 上 (UP)
    else if (dir == 2) d_tilt = -down_amp; // 下 (DOWN)
    else if (dir == 3) d_pan  = +pan_amp;  // 左 (LEFT: プレイヤーから見て左)
    else if (dir == 4) d_pan  = -pan_amp;  // 右 (RIGHT: プレイヤーから見て右)

    servo_move_offset(d_pan, d_tilt, move_ms);
    static const char *const k_dir_names[5] = { "CENTER", "UP", "DOWN", "LEFT", "RIGHT" };
    ESP_LOGI(TAG, "Servo look %s (role=%d) -> pan=%u tilt=%u (%ums)",
             k_dir_names[dir], role, (unsigned)s_cur_pan, (unsigned)s_cur_tilt, (unsigned)move_ms);
}

void servo_run_action(servo_action_t act)
{
    if (!s_uart_ready || s_sleep_posed) return;
    s_seq = NULL;
    s_seq_len = 0;
    s_sweep_active = false;

    static const servo_step_t k_nod[] = {
        { 0, -38, 190, 220 },
        { 0, +42, 190, 220 },
        { 0, -38, 190, 220 },
        { 0,   0, 220, 120 },
    };
    static const servo_step_t k_shake[] = {
        { +105, 0, 210, 240 },
        { -105, 0, 260, 240 },
        {  +90, 0, 240, 220 },
        {    0, 0, 240, 120 },
    };

    switch (act) {
        case SERVO_ACT_CENTER:
            servo_center(380);
            return;
        case SERVO_ACT_UP:
            servo_move_offset(0, +135, 360);
            ESP_LOGI(TAG, "Servo action UP -> pan=%u tilt=%u", (unsigned)s_cur_pan, (unsigned)s_cur_tilt);
            return;
        case SERVO_ACT_DOWN:
            servo_move_offset(0, -40, 340);
            ESP_LOGI(TAG, "Servo action DOWN -> pan=%u tilt=%u", (unsigned)s_cur_pan, (unsigned)s_cur_tilt);
            return;
        case SERVO_ACT_LEFT:
            // ミーボから見て左 (-pan)
            servo_move_offset(-175, 0, 380);
            ESP_LOGI(TAG, "Servo action LEFT (Meebo's left) -> pan=%u tilt=%u", (unsigned)s_cur_pan, (unsigned)s_cur_tilt);
            return;
        case SERVO_ACT_RIGHT:
            // ミーボから見て右 (+pan)
            servo_move_offset(+175, 0, 380);
            ESP_LOGI(TAG, "Servo action RIGHT (Meebo's right) -> pan=%u tilt=%u", (unsigned)s_cur_pan, (unsigned)s_cur_tilt);
            return;
        case SERVO_ACT_LOOK_AROUND:
            // 途切れゼロでゆっくり左→正面→右→正面へ連続スイープ (5.6秒)
            s_sweep_active = true;
            s_sweep_start_ms = 0;
            s_sweep_last_ms = 0;
            ESP_LOGI(TAG, "Servo action LOOK_AROUND (continuous smooth sweep %dms)", SERVO_SWEEP_DURATION_MS);
            return;
        case SERVO_ACT_NOD:
            s_seq = k_nod;
            s_seq_len = (int)(sizeof(k_nod) / sizeof(k_nod[0]));
            break;
        case SERVO_ACT_SHAKE:
            s_seq = k_shake;
            s_seq_len = (int)(sizeof(k_shake) / sizeof(k_shake[0]));
            break;
        default:
            return;
    }
    s_seq_idx = 0;
    s_seq_next_ms = 0; // 即時 1 ステップ目を開始
    ESP_LOGI(TAG, "Servo action seq=%d (%d steps)", (int)act, s_seq_len);
}

void servo_track_delta(int dp, int dt, uint16_t time_ms)
{
    if (!s_uart_ready || s_sleep_posed || s_seq != NULL || s_sweep_active) return;
    if (dp > -4 && dp < 4 && dt > -4 && dt < 4) return;
#if SERVO_PAN_INVERT
    dp = -dp;
#endif
    int raw_dt = s_is_k151 ? dt : -dt;
#if SERVO_TILT_INVERT
    raw_dt = -raw_dt;
#endif
    int p_lo = (int)s_pan_center - 210;
    int p_hi = (int)s_pan_center + 210;
    if (p_lo < SERVO_PAN_MIN) p_lo = SERVO_PAN_MIN;
    if (p_hi > SERVO_PAN_MAX) p_hi = SERVO_PAN_MAX;
    int t_lo = s_is_k151 ? 625 : SERVO_TILT_MIN;
    int t_hi = s_is_k151 ? 810 : SERVO_TILT_MAX;

    int np = (int)s_cur_pan + dp;
    int nt = (int)s_cur_tilt + raw_dt;
    if (np < p_lo) np = p_lo;
    if (np > p_hi) np = p_hi;
    if (nt < t_lo) nt = t_lo;
    if (nt > t_hi) nt = t_hi;
    if (np == (int)s_cur_pan && nt == (int)s_cur_tilt) return;

    servo_move_abs_clamped(np, nt, time_ms < 200 ? 320 : time_ms);
}

void servo_tick(int64_t now_ms)
{
    if (s_sweep_active) {
        if (s_sweep_start_ms == 0) {
            s_sweep_start_ms = now_ms;
            s_sweep_last_ms = 0;
        }
        int64_t elapsed = now_ms - s_sweep_start_ms;
        if (elapsed >= SERVO_SWEEP_DURATION_MS) {
            s_sweep_active = false;
            servo_move_offset(0, 0, 260);
            return;
        }
        if (s_sweep_last_ms == 0 || (now_ms - s_sweep_last_ms) >= SERVO_SWEEP_STEP_MS) {
            s_sweep_last_ms = now_ms;
            float u = (float)elapsed / (float)SERVO_SWEEP_DURATION_MS;
            // 3次イージング位相: 始点・折り返し・終点がすべて速度ゼロで連続接続 (途切れ感ゼロ!)
            float ease = u * u * (3.0f - 2.0f * u);
            float phi  = 2.0f * (float)M_PI * ease;
            int d_pan  = (int)lroundf(215.0f * sinf(phi));
            // 左右を見渡しながら少しだけ興味津々に上方向へ視線を泳がせる連続チルト曲線
            int d_tilt = (int)lroundf(42.0f * sinf((float)M_PI * u) + 28.0f * (0.5f - 0.5f * cosf(2.0f * phi)));
            // 移動時間 120ms > 更新間隔 70ms でオーバーラップさせ、常に止まらず滑らかに連続移動
            servo_move_offset(d_pan, d_tilt, 120);
        }
        return;
    }

    if (!s_seq || s_seq_idx >= s_seq_len) {
        s_seq = NULL;
        return;
    }
    if (s_seq_next_ms == 0 || now_ms >= s_seq_next_ms) {
        const servo_step_t *st = &s_seq[s_seq_idx++];
        servo_move_offset(st->d_pan, st->d_tilt, st->move_ms);
        s_seq_next_ms = now_ms + st->hold_ms;
        if (s_seq_idx >= s_seq_len) {
            s_seq = NULL;
        }
    }
}

void servo_set_sleep_pose(bool sleeping)
{
    if (!s_uart_ready || sleeping == s_sleep_posed) return;
    s_sleep_posed = sleeping;
    s_seq = NULL;
    s_seq_len = 0;
    s_sweep_active = false;
    if (sleeping) {
        servo_move_offset(0, -40, 500);
        vTaskDelay(pdMS_TO_TICKS(520));
        // 睡眠中は静かに脱力して発熱・消費電力をゼロにする
        scs_set_torque(SERVO_ID_PAN, false);
        vTaskDelay(pdMS_TO_TICKS(2));
        scs_set_torque(SERVO_ID_TILT, false);
    } else {
        scs_set_torque(SERVO_ID_PAN, true);
        scs_set_torque(SERVO_ID_TILT, true);
        servo_center(450);
    }
}
