#pragma once

#include "esp_camera.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t camera_shared_init(void);
camera_fb_t *camera_shared_fb_get(uint32_t timeout_ms);
void camera_shared_fb_return(camera_fb_t *fb);

#ifdef __cplusplus
}
#endif
