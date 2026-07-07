#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_err.h"
#include "camera_shared.h"

static SemaphoreHandle_t s_camera_mutex;

esp_err_t camera_shared_init(void)
{
    if (!s_camera_mutex) {
        s_camera_mutex = xSemaphoreCreateMutex();
    }
    return s_camera_mutex ? ESP_OK : ESP_ERR_NO_MEM;
}

camera_fb_t *camera_shared_fb_get(uint32_t timeout_ms)
{
    if (!s_camera_mutex) {
        return NULL;
    }
    if (xSemaphoreTake(s_camera_mutex, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        return NULL;
    }

    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb) {
        xSemaphoreGive(s_camera_mutex);
    }
    return fb;
}

void camera_shared_fb_return(camera_fb_t *fb)
{
    if (fb) {
        esp_camera_fb_return(fb);
    }
    if (s_camera_mutex) {
        xSemaphoreGive(s_camera_mutex);
    }
}
