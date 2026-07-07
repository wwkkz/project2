/**
 * This example takes a picture every 5s and print its size on serial monitor.
 */

// =============================== SETUP ======================================

// 1. Board setup (Uncomment):
// #define BOARD_WROVER_KIT
// #define BOARD_ESP32CAM_AITHINKER
// #define BOARD_ESP32S3_WROOM
#define BOARD_ESP32S3_XIAO
// #define BOARD_ESP32S3_GOOUUU

/**
 * 2. Kconfig setup
 *
 * If you have a Kconfig file, copy the content from
 *  https://github.com/espressif/esp32-camera/blob/master/Kconfig into it.
 * In case you haven't, copy and paste this Kconfig file inside the src directory.
 * This Kconfig file has definitions that allows more control over the camera and
 * how it will be initialized.
 */

/**
 * 3. Enable PSRAM on sdkconfig:
 *
 * CONFIG_ESP32_SPIRAM_SUPPORT=y
 *
 * More info on
 * https://docs.espressif.com/projects/esp-idf/en/latest/esp32/api-reference/kconfig.html#config-esp32-spiram-support
 */

// ================================ CODE ======================================

#include "sdkconfig.h"

#include <esp_log.h>
#include <esp_system.h>
#include <nvs_flash.h>
#include <sys/param.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

// support IDF 5.x
#ifndef portTICK_RATE_MS
#define portTICK_RATE_MS portTICK_PERIOD_MS
#endif

#include "esp_camera.h"
#include "wifi.h"
#include "http_stream.h"
#include "tts.h"
#include "tcp_server.h"
#include "baidu_hand.h"
#include "baidu_hand_config.h"
#include "camera_shared.h"
#include "gesture_motion.h"
#include "remote_speech.h"

#if defined(CONFIG_CAMERA_AF_SUPPORT) && CONFIG_CAMERA_AF_SUPPORT
#include "esp_camera_af.h"
#endif

// #define BOARD_WROVER_KIT 1  // 注释掉，改用 BOARD_ESP32S3_XIAO

#include "camera_pinout.h"

static const char *TAG = "example:take_picture";

#define ENABLE_FPS_MONITOR 0
#define ENABLE_TTS_SINE_TEST 0

#if ESP_CAMERA_SUPPORTED
static camera_config_t camera_config = {
    .pin_pwdn = CAM_PIN_PWDN,
    .pin_reset = CAM_PIN_RESET,
    .pin_xclk = CAM_PIN_XCLK,
    .pin_sccb_sda = CAM_PIN_SIOD,
    .pin_sccb_scl = CAM_PIN_SIOC,

    .pin_d7 = CAM_PIN_D7,
    .pin_d6 = CAM_PIN_D6,
    .pin_d5 = CAM_PIN_D5,
    .pin_d4 = CAM_PIN_D4,
    .pin_d3 = CAM_PIN_D3,
    .pin_d2 = CAM_PIN_D2,
    .pin_d1 = CAM_PIN_D1,
    .pin_d0 = CAM_PIN_D0,
    .pin_vsync = CAM_PIN_VSYNC,
    .pin_href = CAM_PIN_HREF,
    .pin_pclk = CAM_PIN_PCLK,

    //XCLK 20MHz or 10MHz for OV2640 double FPS (Experimental)
    .xclk_freq_hz = 20000000,
    .ledc_timer = LEDC_TIMER_0,
    .ledc_channel = LEDC_CHANNEL_0,

    .pixel_format = PIXFORMAT_JPEG,
    .frame_size = FRAMESIZE_QVGA,   //320x240, clearer hand landmarks
    // Two frame buffers plus latest-frame grabbing makes the web preview much smoother.
    .fb_count = 2,
    .fb_location = CAMERA_FB_IN_PSRAM,

    .jpeg_quality = 18,             //smaller JPEGs for faster preview/cloud upload
    .grab_mode = CAMERA_GRAB_LATEST,
};

#if ENABLE_FPS_MONITOR
static void fps_monitor_task(void *arg)
{
    uint32_t count = 0;
    TickType_t last = xTaskGetTickCount();

    while (1) {
        camera_fb_t *fb = camera_shared_fb_get(1000);
        if (fb) {
            count++;
            camera_shared_fb_return(fb);
        }
        TickType_t now = xTaskGetTickCount();
        if (now - last >= 1000) {  // every ~1 second
            ESP_LOGI(TAG, "Capture FPS: %"PRIu32, count);
            count = 0;
            last = now;
        }
    }
}
#endif

static void http_delayed_start(void *arg)
{
#if WIFI_AP_ENABLE
    while (!wifi_is_ap_ready()) { vTaskDelay(500 / portTICK_RATE_MS); }
    ESP_LOGI(TAG, "AP ready, starting HTTP on http://%s", wifi_get_ap_ip());
#else
    while (!wifi_is_sta_connected()) { vTaskDelay(500 / portTICK_RATE_MS); }
    ESP_LOGI(TAG, "STA connected, starting HTTP server");
#endif
    http_stream_start();
    vTaskDelete(NULL);
}

static esp_err_t init_camera(void)
{
    //initialize the camera
    esp_err_t err = esp_camera_init(&camera_config);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Camera Init Failed");
        return err;
    }

    sensor_t *s = esp_camera_sensor_get();
    if (s) {
        s->set_quality(s, 18);
        s->set_brightness(s, 0);
        s->set_contrast(s, 1);
        s->set_saturation(s, 0);
        s->set_sharpness(s, 2);
        s->set_denoise(s, 1);
        s->set_whitebal(s, 1);
        s->set_awb_gain(s, 1);
        s->set_exposure_ctrl(s, 1);
        s->set_gain_ctrl(s, 1);
        s->set_lenc(s, 1);
    }

    return camera_shared_init();
}

#if defined(CONFIG_CAMERA_AF_SUPPORT) && CONFIG_CAMERA_AF_SUPPORT
static void maybe_init_autofocus(void)
{
    sensor_t *s = esp_camera_sensor_get();
    if (!s) {
        ESP_LOGW(TAG, "AF: no sensor handle");
        return;
    }

    if (!esp_camera_af_is_supported(s)) {
        ESP_LOGI(TAG, "AF: not supported by this sensor");
        return;
    }

    esp_camera_af_config_t af_cfg = {
        .mode = ESP_CAMERA_AF_MODE_AUTO,
        .timeout_ms = CONFIG_CAMERA_AF_DEFAULT_TIMEOUT_MS,
    };

    esp_err_t ret = esp_camera_af_init(s, &af_cfg);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "AF init failed: %s", esp_err_to_name(ret));
        return;
    }

    ESP_LOGI(TAG, "AF initialized (AUTO mode)");
}
#endif
#endif

void app_main(void)
{
#if ESP_CAMERA_SUPPORTED
    // ---- 1. 初始化摄像头 ----
    if(ESP_OK != init_camera()) {
        return;
    }

#if defined(CONFIG_CAMERA_AF_SUPPORT) && CONFIG_CAMERA_AF_SUPPORT
    maybe_init_autofocus();
#endif

    // ---- 2. TTS 初始化 ----
    tts_init();
    tts_speak("系统已启动");

    // ---- 3. 硬件测试：1kHz 正弦波 ----
#if ENABLE_TTS_SINE_TEST
    tts_sine_test();
#endif

    // ---- 4. WiFi（后台连接，不阻塞）----
    wifi_init();

    gesture_motion_load_templates();
    remote_speech_start();

    // ---- 5. FPS 监控 ----
#if ENABLE_FPS_MONITOR
    xTaskCreatePinnedToCore(fps_monitor_task, "fps_mon", 4096, NULL, 5, NULL, 1);
#endif

    // ---- 6. TCP text receiver ----
#if APP_TCP_CLIENT_ENABLE
    tcp_server_start();
#endif

    // ---- 7. Baidu AI Cloud hand keypoint recognition ----
    baidu_hand_start();

    // ---- 8. HTTP 调试画面（后台等 WiFi 就绪后启动）----
    xTaskCreate(http_delayed_start, "http_start", 4096, NULL, 5, NULL);
#else
    ESP_LOGE(TAG, "Camera support is not available for this chip");
    return;
#endif
}
