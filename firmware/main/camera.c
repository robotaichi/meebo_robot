// camera.c — M5Stack CoreS3 内蔵カメラ (GC0308) ドライバ
#include "camera.h"
#include "board.h"
#include "esp_camera.h"
#include "img_converters.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "driver/i2c.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <stdlib.h>
#include <string.h>

static const char *TAG = "camera";
static bool s_cam_ready = false;

// ライブミニプレビュー (64x48 RGB565 を PSRAM に確保 → 内部 DRAM 消費 0B!)
static uint16_t         *s_preview_buf   = NULL;
static SemaphoreHandle_t s_preview_mutex = NULL;
static volatile bool     s_preview_en    = false;
static volatile bool     s_preview_dirty = false;

// M5Stack CoreS3 GC0308 ピン配置
#define CAM_PIN_PWDN    -1
#define CAM_PIN_RESET   -1
#define CAM_PIN_XCLK    -1   // ボード上 20MHz 水晶発振器から供給
#define CAM_PIN_SIOD    -1   // 既存 I2C_NUM_0 (GPIO12) を再利用
#define CAM_PIN_SIOC    -1   // 既存 I2C_NUM_0 (GPIO11) を再利用
#define CAM_PIN_D7      47
#define CAM_PIN_D6      48
#define CAM_PIN_D5      16
#define CAM_PIN_D4      15
#define CAM_PIN_D3      42
#define CAM_PIN_D2      41
#define CAM_PIN_D1      40
#define CAM_PIN_D0      39
#define CAM_PIN_VSYNC   46
#define CAM_PIN_HREF    38
#define CAM_PIN_PCLK    45

void camera_i2c_scan(void)
{
    ESP_LOGI(TAG, "Scanning I2C_NUM_0...");
    int found = 0;
    for (uint8_t addr = 0x08; addr < 0x78; addr++) {
        i2c_cmd_handle_t cmd = i2c_cmd_link_create();
        i2c_master_start(cmd);
        i2c_master_write_byte(cmd, (addr << 1) | I2C_MASTER_WRITE, true);
        i2c_master_stop(cmd);
        esp_err_t ret = i2c_master_cmd_begin(I2C_PORT, cmd, pdMS_TO_TICKS(20));
        i2c_cmd_link_delete(cmd);
        if (ret == ESP_OK) {
            ESP_LOGI(TAG, "  I2C device found at 0x%02X%s",
                     addr, (addr == 0x21) ? " (GC0308 Camera!)" : "");
            found++;
        }
    }
    ESP_LOGI(TAG, "I2C scan done: %d device(s)", found);
}

esp_err_t camera_module_init(void)
{
    if (s_cam_ready) return ESP_OK;

    // 定期キャプチャ間の無害なフレーム破棄ログを抑制
    esp_log_level_set("cam_hal", ESP_LOG_ERROR);

    size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    bool has_psram = (psram_free > 256 * 1024);
    ESP_LOGI(TAG, "Camera init: PSRAM=%s (free_psram=%u, free_dram=%u)",
             has_psram ? "YES" : "NO",
             (unsigned)psram_free,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));

    camera_i2c_scan();

    camera_config_t config = {
        .pin_pwdn       = CAM_PIN_PWDN,
        .pin_reset      = CAM_PIN_RESET,
        .pin_xclk       = CAM_PIN_XCLK,
        .pin_sccb_sda   = CAM_PIN_SIOD,
        .pin_sccb_scl   = CAM_PIN_SIOC,
        .sccb_i2c_port  = I2C_PORT,

        .pin_d7         = CAM_PIN_D7,
        .pin_d6         = CAM_PIN_D6,
        .pin_d5         = CAM_PIN_D5,
        .pin_d4         = CAM_PIN_D4,
        .pin_d3         = CAM_PIN_D3,
        .pin_d2         = CAM_PIN_D2,
        .pin_d1         = CAM_PIN_D1,
        .pin_d0         = CAM_PIN_D0,
        .pin_vsync      = CAM_PIN_VSYNC,
        .pin_href       = CAM_PIN_HREF,
        .pin_pclk       = CAM_PIN_PCLK,

        .xclk_freq_hz   = 20000000,
        .ledc_timer     = LEDC_TIMER_0,
        .ledc_channel   = LEDC_CHANNEL_0,

        // PSRAM あり: QVGA(320x240) RGB565 + fb_count=1 + GRAB_WHEN_EMPTY
        //   (再生中にカメラDMAが連続動作してI2S/PSRAM帯域へ干渉するのを完全に防ぐ)
        .pixel_format   = has_psram ? PIXFORMAT_RGB565 : PIXFORMAT_GRAYSCALE,
        .frame_size     = has_psram ? FRAMESIZE_QVGA   : FRAMESIZE_96X96,
        .jpeg_quality   = 12,
        .fb_count       = 1,
        .fb_location    = has_psram ? CAMERA_FB_IN_PSRAM : CAMERA_FB_IN_DRAM,
        .grab_mode      = CAMERA_GRAB_WHEN_EMPTY,
    };

    esp_err_t err = esp_camera_init(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_camera_init failed: %s (0x%x)", esp_err_to_name(err), err);
        s_cam_ready = false;
        return err;
    }

    sensor_t *s = esp_camera_sensor_get();
    if (s) {
        ESP_LOGI(TAG, "Camera sensor detected: PID=0x%04x", s->id.PID);
        // CoreS3 GC0308 画質・自動露出最適化 (室内でも顔が見えやすいように)
        s->set_vflip(s, 0);
        s->set_hmirror(s, 0);
        s->set_exposure_ctrl(s, 1);
        s->set_gain_ctrl(s, 1);
        s->set_whitebal(s, 1);
        s->set_brightness(s, 1);
        s->set_contrast(s, 1);
    }

    // 露出安定用に最初の 2 フレームを捨てる
    for (int i = 0; i < 2; i++) {
        camera_fb_t *fb = esp_camera_fb_get();
        if (fb) {
            ESP_LOGI(TAG, "Warmup frame %d: %dx%d fmt=%d len=%u",
                     i, fb->width, fb->height, fb->format, (unsigned)fb->len);
            esp_camera_fb_return(fb);
        } else {
            ESP_LOGW(TAG, "Warmup frame %d: fb_get returned NULL", i);
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    s_cam_ready = true;
    if (!s_preview_mutex) {
        s_preview_mutex = xSemaphoreCreateMutex();
    }
    if (!s_preview_buf && has_psram) {
        s_preview_buf = (uint16_t *)heap_caps_malloc(
            CAM_PREVIEW_W * CAM_PREVIEW_H * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    }
    ESP_LOGI(TAG, "Camera ready! free_dram=%u, free_psram=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return ESP_OK;
}

bool camera_module_is_ready(void)
{
    return s_cam_ready;
}

esp_err_t camera_capture_jpeg_ex(uint8_t **out_buf, size_t *out_len, uint8_t quality, bool drop_stale)
{
    if (!s_cam_ready || !out_buf || !out_len) return ESP_ERR_INVALID_STATE;
    *out_buf = NULL;
    *out_len = 0;

    // 静止画・間欠キャプチャ時は古い 1 フレームを捨てて最新を取得。高FPS連続時はスキップして低遅延化!
    if (drop_stale) {
        camera_fb_t *stale = esp_camera_fb_get();
        if (stale) {
            esp_camera_fb_return(stale);
        }
    }

    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb) {
        ESP_LOGW(TAG, "esp_camera_fb_get failed");
        return ESP_FAIL;
    }

    // ライブプレビュー有効時: 320x240 RGB565 フレームを左右ミラー反転しながら 64x48 へ 0.4ms で縮小コピー!
    if (s_preview_en && s_preview_buf && s_preview_mutex &&
        fb->format == PIXFORMAT_RGB565 && fb->width == 320 && fb->height == 240) {
        if (xSemaphoreTake(s_preview_mutex, pdMS_TO_TICKS(5)) == pdTRUE) {
            const uint16_t *src = (const uint16_t *)fb->buf;
            for (int y = 0; y < CAM_PREVIEW_H; y++) {
                int sy = y * 5 + 2;
                const uint16_t *row = src + sy * 320;
                uint16_t *dst = s_preview_buf + y * CAM_PREVIEW_W;
                for (int x = 0; x < CAM_PREVIEW_W; x++) {
                    int sx = (CAM_PREVIEW_W - 1 - x) * 5 + 2; // 鏡映しで見やすく!
                    dst[x] = row[sx];
                }
            }
            s_preview_dirty = true;
            xSemaphoreGive(s_preview_mutex);
        }
    }

    bool ok = frame2jpg(fb, quality, out_buf, out_len);
    esp_camera_fb_return(fb);

    if (!ok || !*out_buf || *out_len == 0) {
        ESP_LOGW(TAG, "frame2jpg failed");
        if (*out_buf) { free(*out_buf); *out_buf = NULL; }
        return ESP_FAIL;
    }
    return ESP_OK;
}

void camera_set_preview_enabled(bool enabled)
{
    s_preview_en = enabled;
    if (!enabled) {
        s_preview_dirty = false;
    }
}

bool camera_take_preview_frame(uint16_t *dst_buf)
{
    if (!s_preview_dirty || !s_preview_buf || !s_preview_mutex || !dst_buf) return false;
    if (xSemaphoreTake(s_preview_mutex, pdMS_TO_TICKS(5)) != pdTRUE) return false;
    bool got = s_preview_dirty;
    if (got) {
        memcpy(dst_buf, s_preview_buf, CAM_PREVIEW_W * CAM_PREVIEW_H * sizeof(uint16_t));
        s_preview_dirty = false;
    }
    xSemaphoreGive(s_preview_mutex);
    return got;
}

esp_err_t camera_capture_jpeg(uint8_t **out_buf, size_t *out_len, uint8_t quality)
{
    return camera_capture_jpeg_ex(out_buf, out_len, quality, true);
}
