/**
 * HTTP server with camera preview
 *
 * Endpoints:
 *   GET /            HTML page with lightweight image preview
 *   GET /capture.jpg Single JPEG frame for preview
 *   GET /stream      Disabled placeholder; use /capture.jpg preview
 */

#include <string.h>
#include <stdio.h>
#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_http_server.h"
#include "esp_camera.h"
#include "esp_timer.h"
#include "camera_shared.h"
#include "baidu_hand.h"
#include "gesture_motion.h"

static const char *TAG = "http";

// Use short /capture.jpg requests instead of a long MJPEG connection. This is
// less smooth than MJPEG, but it keeps the hotspot, cloud HTTPS, and overlay
// endpoints responsive on the ESP32-S3.
static const char INDEX_HTML[] =
    "<!DOCTYPE html>\n"
    "<html>\n"
    "<head>\n"
    "  <meta charset=\"utf-8\">\n"
    "  <meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">\n"
    "  <title>ESP32 Camera</title>\n"
    "  <style>\n"
    "    body { margin:0; background:#000; color:#ddd; text-align:center; font-family:Arial,sans-serif; }\n"
    "    .stage { position:relative; display:inline-block; max-width:100vw; }\n"
    "    img { max-width:100vw; height:auto; display:block; margin:0 auto; }\n"
    "    canvas { position:absolute; left:0; top:0; pointer-events:none; }\n"
    "    .bar { padding:8px; font-size:14px; }\n"
    "    .coords { display:block; box-sizing:border-box; margin:0 auto 8px; padding:8px 10px; font-size:12px; line-height:1.45; white-space:pre-wrap; text-align:left; width:min(100vw,680px); max-height:34vh; overflow:auto; color:#9ee7ff; background:rgba(0,0,0,.72); border-top:1px solid rgba(158,231,255,.45); border-bottom:1px solid rgba(158,231,255,.25); }\n"
    "    .learn-btn { position:fixed; right:12px; bottom:12px; z-index:10; padding:10px 14px; font-size:15px; color:#fff; background:#0b84ff; border:0; border-radius:6px; box-shadow:0 2px 10px rgba(0,0,0,.45); }\n"
    "    .learn-btn:active { background:#006bd6; }\n"
    "  </style>\n"
    "</head>\n"
    "<body>\n"
    "  <div class=\"stage\">\n"
    "    <img id=\"preview\" src=\"/capture.jpg\" alt=\"camera preview\">\n"
    "    <canvas id=\"overlay\"></canvas>\n"
    "  </div>\n"
    "  <div class=\"bar\" id=\"status\">Camera preview</div>\n"
    "  <div class=\"coords\" id=\"coords\">Hand coordinates: waiting...</div>\n"
    "  <button class=\"learn-btn\" onclick=\"learnEat()\">学习吃饭</button>\n"
    "  <script>\n"
    "    const img = document.getElementById('preview');\n"
    "    const canvas = document.getElementById('overlay');\n"
    "    const ctx = canvas.getContext('2d');\n"
    "    const status = document.getElementById('status');\n"
    "    const coords = document.getElementById('coords');\n"
    "    let timer = null;\n"
    "    let overlayTimer = null;\n"
    "    const previewIntervalMs = 220;\n"
    "    const overlayIntervalMs = 250;\n"
    "    let running = false;\n"
    "    let overlayBusy = false;\n"
    "    function queueNext(){\n"
    "      if (running) timer = setTimeout(refreshPreview, previewIntervalMs);\n"
    "    }\n"
    "    function resizeOverlay(){\n"
    "      const w = img.clientWidth || img.naturalWidth || 320;\n"
    "      const h = img.clientHeight || img.naturalHeight || 240;\n"
    "      if (canvas.width !== w || canvas.height !== h) {\n"
    "        canvas.width = w;\n"
    "        canvas.height = h;\n"
    "      }\n"
    "    }\n"
    "    function drawOverlay(data){\n"
    "      resizeOverlay();\n"
    "      ctx.clearRect(0, 0, canvas.width, canvas.height);\n"
    "      if (!data || !data.has_hand) {\n"
    "        status.textContent = 'Camera preview - no hand';\n"
    "        const age = data && typeof data.age_ms === 'number' ? data.age_ms : '-';\n"
    "        coords.textContent = 'Status: no hand detected\\n' +\n"
    "          'Current: ' + ((data && data.gesture) || '-') + ' / ' + ((data && data.meaning) || '-') + '\\n' +\n"
    "          'Final: ' + ((data && data.final_gesture) || '-') + ' / ' + ((data && data.final_meaning) || '-') + '\\n' +\n"
    "          'Box: waiting for hand coordinates\\n' +\n"
    "          'Coordinate age: ' + age + ' ms';\n"
    "        return;\n"
    "      }\n"
    "      const sx = canvas.width / 320;\n"
    "      const sy = canvas.height / 240;\n"
    "      ctx.lineWidth = 2;\n"
    "      ctx.strokeStyle = '#00ff88';\n"
    "      ctx.strokeRect(data.box.left * sx, data.box.top * sy, data.box.width * sx, data.box.height * sy);\n"
    "      ctx.font = '12px Arial';\n"
    "      ctx.fillStyle = '#00ff88';\n"
    "      const currentText = 'current=' + (data.gesture || '-') + '/' + (data.meaning || '-') + ' ' + (data.confidence || 0).toFixed(2);\n"
    "      const finalText = 'final=' + (data.final_gesture || '-') + '/' + (data.final_meaning || '-') + ' ' + (data.final_confidence || 0).toFixed(2);\n"
    "      ctx.fillText('hand x=' + data.box.left + ' y=' + data.box.top + ' w=' + data.box.width + ' h=' + data.box.height, data.box.left * sx + 4, Math.max(14, data.box.top * sy - 20));\n"
    "      ctx.fillText(currentText, data.box.left * sx + 4, Math.max(28, data.box.top * sy - 6));\n"
    "      ctx.fillStyle = '#ff8a00';\n"
    "      ctx.fillText(finalText, data.box.left * sx + 4, Math.max(42, data.box.top * sy + 10));\n"
    "      ctx.fillStyle = '#ffeb3b';\n"
    "      for (const p of data.points || []) {\n"
    "        if (!p.valid) continue;\n"
    "        const x = p.x * sx;\n"
    "        const y = p.y * sy;\n"
    "        ctx.beginPath();\n"
    "        ctx.arc(x, y, 3, 0, Math.PI * 2);\n"
    "        ctx.fill();\n"
    "        ctx.fillText(p.id, x + 4, y - 4);\n"
    "      }\n"
    "      const age = typeof data.age_ms === 'number' ? data.age_ms : '-';\n"
    "      status.textContent = 'Camera preview - hand count: ' + data.hand_count + ' | current: ' + (data.gesture || '-') + '/' + (data.meaning || '-') + ' | final: ' + (data.final_gesture || '-') + '/' + (data.final_meaning || '-') + ' | age=' + age + 'ms';\n"
    "      coords.textContent = 'Status: hand detected | count=' + data.hand_count + '\\n' +\n"
    "        'Current: ' + (data.gesture || '-') + ' / ' + (data.meaning || '-') + ' confidence=' + (data.confidence || 0).toFixed(2) + '\\n' +\n"
    "        'Final: ' + (data.final_gesture || '-') + ' / ' + (data.final_meaning || '-') + ' confidence=' + (data.final_confidence || 0).toFixed(2) + '\\n' +\n"
    "        'Coordinate age: ' + age + ' ms\\n' +\n"
    "        'Box: left=' + data.box.left + ', top=' + data.box.top + ', width=' + data.box.width + ', height=' + data.box.height + '\\n' +\n"
    "        (data.points || []).filter(p => p.valid).map(p => 'p' + p.id + ': (' + p.x + ',' + p.y + ') score=' + p.score.toFixed(2)).join('  ');\n"
    "    }\n"
    "    async function refreshOverlay(){\n"
    "      if (overlayBusy) return;\n"
    "      overlayBusy = true;\n"
    "      try {\n"
    "        const res = await fetch('/hand_overlay?t=' + Date.now());\n"
    "        if (res.ok) drawOverlay(await res.json());\n"
    "      } catch(e) {}\n"
    "      finally { overlayBusy = false; }\n"
    "    }\n"
    "    function refreshPreview(){\n"
    "      if (!running) return;\n"
    "      img.src = '/capture.jpg?t=' + Date.now();\n"
    "    }\n"
    "    img.onload = function(){ resizeOverlay(); queueNext(); };\n"
    "    img.onerror = function(){\n"
    "      status.textContent = 'Camera preview retrying...';\n"
    "      queueNext();\n"
    "    };\n"
    "    window.addEventListener('resize', resizeOverlay);\n"
    "    function startPreview(){\n"
    "      if (timer) clearTimeout(timer);\n"
    "      running = true;\n"
    "      refreshPreview();\n"
    "      if (overlayTimer) clearInterval(overlayTimer);\n"
    "      overlayTimer = setInterval(refreshOverlay, overlayIntervalMs);\n"
    "      refreshOverlay();\n"
    "    }\n"
    "    async function learnEat(){\n"
    "      status.textContent = 'Learning EAT... perform the gesture now';\n"
    "      try {\n"
    "        const res = await fetch('/learn_eat?t=' + Date.now());\n"
    "        status.textContent = res.ok ? 'Learning EAT started' : 'Learning EAT failed';\n"
    "      } catch(e) { status.textContent = 'Learning EAT failed'; }\n"
    "    }\n"
    "    startPreview();\n"
    "  </script>\n"
    "</body>\n"
    "</html>";

static esp_err_t hand_overlay_handler(httpd_req_t *req)
{
    baidu_hand_overlay_t overlay = {0};
    baidu_hand_get_overlay(&overlay);
    int64_t now_us = esp_timer_get_time();
    int age_ms = overlay.updated_us > 0 && now_us >= overlay.updated_us ?
        (int)((now_us - overlay.updated_us) / 1000) : -1;

    char json[2048];
    int len = snprintf(json, sizeof(json),
        "{\"has_hand\":%s,\"hand_count\":%d,\"updated_us\":%" PRId64
        ",\"age_ms\":%d"
        ",\"gesture\":\"%s\",\"meaning\":\"%s\",\"confidence\":%.2f"
        ",\"final_gesture\":\"%s\",\"final_meaning\":\"%s\",\"final_confidence\":%.2f"
        ",\"box\":{\"left\":%d,\"top\":%d,\"width\":%d,\"height\":%d},\"points\":[",
        overlay.has_hand ? "true" : "false",
        overlay.hand_count,
        overlay.updated_us,
        age_ms,
        overlay.gesture,
        overlay.meaning,
        overlay.confidence,
        overlay.final_gesture,
        overlay.final_meaning,
        overlay.final_confidence,
        overlay.box_left,
        overlay.box_top,
        overlay.box_width,
        overlay.box_height);

    for (int i = 0; i < BAIDU_HAND_OVERLAY_POINTS && len > 0 && len < (int)sizeof(json); i++) {
        baidu_hand_overlay_point_t *p = &overlay.points[i];
        len += snprintf(json + len, sizeof(json) - len,
                        "%s{\"id\":%d,\"x\":%d,\"y\":%d,\"score\":%.2f,\"valid\":%s}",
                        i == 0 ? "" : ",",
                        i,
                        p->x,
                        p->y,
                        p->score,
                        p->valid ? "true" : "false");
    }

    if (len > 0 && len < (int)sizeof(json)) {
        snprintf(json + len, sizeof(json) - len, "]}");
    } else {
        strlcpy(json, "{\"has_hand\":false,\"points\":[]}", sizeof(json));
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

// ---- GET / ----
static esp_err_t index_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_send(req, INDEX_HTML, strlen(INDEX_HTML));
    return ESP_OK;
}

// ---- GET /learn_eat ----
static esp_err_t learn_eat_handler(httpd_req_t *req)
{
    gesture_motion_start_learning_eat();
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_sendstr(req, "EAT learning started");
    return ESP_OK;
}

// ---- GET /capture.jpg ----
static esp_err_t capture_handler(httpd_req_t *req)
{
    camera_fb_t *fb = camera_shared_fb_get(160);
    if (!fb) {
        ESP_LOGW(TAG, "Camera busy, skip preview frame");
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_hdr(req, "Connection", "close");
        httpd_resp_send(req, "camera busy", HTTPD_RESP_USE_STRLEN);
        return ESP_FAIL;
    }

    if (fb->format != PIXFORMAT_JPEG) {
        ESP_LOGE(TAG, "Camera frame is not JPEG");
        camera_shared_fb_return(fb);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "camera not jpeg");
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
    httpd_resp_set_hdr(req, "Connection", "close");
    esp_err_t err = httpd_resp_send(req, (const char *)fb->buf, fb->len);
    camera_shared_fb_return(fb);
    return err;
}

// ---- GET /stream (MJPEG) ----
static esp_err_t stream_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_sendstr(req, "MJPEG stream is disabled. Use / for stable preview.");
    return ESP_OK;
}

void http_stream_start(void)
{
    httpd_handle_t server = NULL;
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    config.max_uri_handlers = 10;
    config.max_open_sockets = 7;
    config.stack_size = 10240;
    config.lru_purge_enable = true;
    config.recv_wait_timeout = 3;
    config.send_wait_timeout = 3;

    ESP_ERROR_CHECK(httpd_start(&server, &config));

    httpd_uri_t uri_index = {
        .uri       = "/",
        .method    = HTTP_GET,
        .handler   = index_handler,
    };
    httpd_register_uri_handler(server, &uri_index);

    httpd_uri_t uri_learn_eat = {
        .uri       = "/learn_eat",
        .method    = HTTP_GET,
        .handler   = learn_eat_handler,
    };
    httpd_register_uri_handler(server, &uri_learn_eat);

    httpd_uri_t uri_hand_overlay = {
        .uri       = "/hand_overlay",
        .method    = HTTP_GET,
        .handler   = hand_overlay_handler,
    };
    httpd_register_uri_handler(server, &uri_hand_overlay);

    httpd_uri_t uri_capture = {
        .uri       = "/capture.jpg",
        .method    = HTTP_GET,
        .handler   = capture_handler,
    };
    httpd_register_uri_handler(server, &uri_capture);

    httpd_uri_t uri_stream = {
        .uri       = "/stream",
        .method    = HTTP_GET,
        .handler   = stream_handler,
    };
    httpd_register_uri_handler(server, &uri_stream);

    ESP_LOGI(TAG, "HTTP server started on port 80");
    ESP_LOGI(TAG, "  Open http://<ESP32_IP>/ in your browser");
}
