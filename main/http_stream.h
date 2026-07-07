#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Start HTTP server with MJPEG stream
 *
 * After calling this:
 *   Browser -> http://<ESP32_IP>/        Shows live camera feed
 *   Browser -> http://<ESP32_IP>/stream  Raw MJPEG stream
 */
void http_stream_start(void);

#ifdef __cplusplus
}
#endif
