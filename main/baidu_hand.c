#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "cJSON.h"
#include "esp_camera.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "mbedtls/base64.h"
#include "baidu_hand.h"
#include "baidu_hand_config.h"
#include "camera_shared.h"
#include "gesture_motion.h"
#include "gesture_recognizer.h"
#include "tts.h"
#include "wifi.h"

static const char *TAG = "baidu_hand";

#define BAIDU_TOKEN_URL \
    "https://aip.baidubce.com/oauth/2.0/token"
#define BAIDU_HAND_URL_PREFIX \
    "https://aip.baidubce.com/rest/2.0/image-classify/v1/hand_analysis?access_token="

#define TOKEN_RESPONSE_MAX 4096
#define HAND_RESPONSE_MAX  8192
#define TOKEN_REFRESH_MARGIN_US (60LL * 1000000LL)
#define FINAL_LOCK_MIN_US (4500LL * 1000LL)
#define FINAL_LOCK_SWITCH_COUNT 3
#define BAIDU_QUOTA_BACKOFF_MS (30 * 60 * 1000)

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} http_response_buf_t;

static char s_access_token[256];
static int64_t s_token_expire_at_us;
static int64_t s_last_tts_us;
static bool s_final_locked_until_no_hand;
static int64_t s_final_locked_at_us;
static gesture_id_t s_lock_switch_candidate = GESTURE_NONE;
static int s_lock_switch_count;
static baidu_hand_overlay_t s_overlay;

static void *psram_calloc(size_t count, size_t size)
{
    void *ptr = heap_caps_calloc(count, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ptr) {
        ptr = calloc(count, size);
    }
    return ptr;
}

static void *psram_malloc(size_t size)
{
    void *ptr = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ptr) {
        ptr = malloc(size);
    }
    return ptr;
}

static const char *meaning_to_cn(const char *meaning)
{
    if (!meaning) {
        return "";
    }
    if (strcmp(meaning, "HELLO") == 0) {
        return "ni hao";
    }
    if (strcmp(meaning, "THANKS") == 0) {
        return "xie xie";
    }
    if (strcmp(meaning, "EAT") == 0) {
        return "chi fan";
    }
    if (strcmp(meaning, "ME") == 0) {
        return "wo";
    }
    if (strcmp(meaning, "YOU") == 0) {
        return "ni";
    }
    if (strcmp(meaning, "STOP") == 0) {
        return "ting";
    }
    if (strcmp(meaning, "HELP") == 0) {
        return "bang zhu";
    }
    if (strcmp(meaning, "GOOD") == 0) {
        return "hao";
    }
    if (strcmp(meaning, "CALL") == 0) {
        return "da dian hua";
    }
    return "";
}

static void print_serial_result(const char *kind, const char *name,
                                const char *meaning, float confidence)
{
#if BAIDU_HAND_SERIAL_RESULT_ENABLE
    bool confirmed = kind &&
                     (strcmp(kind, "STATIC_CONFIRMED") == 0 ||
                      strcmp(kind, "DYNAMIC_CONFIRMED") == 0);

    ESP_LOGI(TAG, "========== RECOGNITION RESULT ==========");
    ESP_LOGI(TAG, "type=%s gesture=%s meaning=%s cn=%s confidence=%.2f",
             kind ? kind : "",
             name ? name : "",
             meaning ? meaning : "",
             meaning_to_cn(meaning),
             confidence);
    if (confirmed && meaning && strcmp(meaning, "HELLO") == 0) {
        ESP_LOGI(TAG, "FINAL SIGN RESULT: HELLO / ni hao");
    } else if (confirmed && meaning && strcmp(meaning, "THANKS") == 0) {
        ESP_LOGI(TAG, "FINAL SIGN RESULT: THANKS / xie xie");
    } else if (confirmed && meaning && strcmp(meaning, "EAT") == 0) {
        ESP_LOGI(TAG, "FINAL SIGN RESULT: EAT / chi fan");
    }
    ESP_LOGI(TAG, "========================================");
#endif
}

static void log_hand_keypoints(const cJSON *hand)
{
#if BAIDU_HAND_LOG_KEYPOINTS
    const cJSON *hand_parts = cJSON_GetObjectItemCaseSensitive(hand, "hand_parts");
    if (!cJSON_IsObject(hand_parts)) {
        ESP_LOGI(TAG, "Hand keypoints: not returned in this result");
        return;
    }

    ESP_LOGI(TAG, "========== HAND KEYPOINTS ==========");
    for (int i = 0; i < 21; i++) {
        char key[4];
        snprintf(key, sizeof(key), "%d", i);

        const cJSON *point = cJSON_GetObjectItemCaseSensitive(hand_parts, key);
        const cJSON *x = cJSON_IsObject(point) ?
            cJSON_GetObjectItemCaseSensitive(point, "x") : NULL;
        const cJSON *y = cJSON_IsObject(point) ?
            cJSON_GetObjectItemCaseSensitive(point, "y") : NULL;

        if (cJSON_IsNumber(x) && cJSON_IsNumber(y)) {
            ESP_LOGI(TAG, "p%02d=(%d,%d)", i, x->valueint, y->valueint);
        } else {
            ESP_LOGI(TAG, "p%02d=(missing)", i);
        }
    }
    ESP_LOGI(TAG, "====================================");
#endif
}

static void speak_with_cooldown(const char *text)
{
#if BAIDU_HAND_TTS_ENABLE
    int64_t now_us = esp_timer_get_time();
    if (text && text[0] &&
        now_us - s_last_tts_us >= (int64_t)BAIDU_HAND_TTS_COOLDOWN_MS * 1000LL) {
        s_last_tts_us = now_us;
        tts_speak(text);
    }
#endif
}

static bool is_final_meaning_gesture(gesture_id_t id)
{
    (void)id;
    return false;
}

static const char *final_meaning_from_gesture(gesture_id_t id)
{
    (void)id;
    return "";
}

static bool locked_frame_can_switch(gesture_result_t gesture)
{
    int64_t now_us = esp_timer_get_time();
    if (now_us - s_final_locked_at_us < FINAL_LOCK_MIN_US) {
        return false;
    }

    if (!is_final_meaning_gesture(gesture.id)) {
        s_lock_switch_candidate = GESTURE_NONE;
        s_lock_switch_count = 0;
        return false;
    }

    if (gesture.id == s_lock_switch_candidate) {
        s_lock_switch_count++;
    } else {
        s_lock_switch_candidate = gesture.id;
        s_lock_switch_count = 1;
    }

    return s_lock_switch_count >= FINAL_LOCK_SWITCH_COUNT;
}

static void reset_final_lock(void)
{
    s_final_locked_until_no_hand = false;
    s_final_locked_at_us = 0;
    s_lock_switch_candidate = GESTURE_NONE;
    s_lock_switch_count = 0;
}

static void set_final_lock(void)
{
    s_final_locked_until_no_hand = true;
    s_final_locked_at_us = esp_timer_get_time();
    s_lock_switch_candidate = GESTURE_NONE;
    s_lock_switch_count = 0;
}

static void set_overlay_text(char *dst, size_t dst_size, const char *src)
{
    if (!dst || dst_size == 0) {
        return;
    }
    strlcpy(dst, src ? src : "", dst_size);
}

static void update_overlay_current_gesture(gesture_result_t gesture)
{
    set_overlay_text(s_overlay.gesture, sizeof(s_overlay.gesture), gesture.name);
    set_overlay_text(s_overlay.meaning, sizeof(s_overlay.meaning), gesture.meaning);
    s_overlay.confidence = gesture.confidence;
    s_overlay.updated_us = esp_timer_get_time();
}

static void update_overlay_final_result(const char *name, const char *meaning, float confidence)
{
    set_overlay_text(s_overlay.final_gesture, sizeof(s_overlay.final_gesture), name);
    set_overlay_text(s_overlay.final_meaning, sizeof(s_overlay.final_meaning), meaning);
    s_overlay.final_confidence = confidence;
    s_overlay.updated_us = esp_timer_get_time();
}

void baidu_hand_get_overlay(baidu_hand_overlay_t *out_overlay)
{
    if (!out_overlay) {
        return;
    }
    *out_overlay = s_overlay;
}

static void clear_hand_overlay(int hand_count)
{
    memset(&s_overlay, 0, sizeof(s_overlay));
    s_overlay.has_hand = false;
    s_overlay.hand_count = hand_count;
    s_overlay.updated_us = esp_timer_get_time();
}

static void update_hand_overlay(const cJSON *hand, int hand_count)
{
    baidu_hand_overlay_t overlay = {0};
    overlay.has_hand = true;
    overlay.hand_count = hand_count;
    overlay.updated_us = esp_timer_get_time();

    const cJSON *location = cJSON_IsObject(hand) ?
        cJSON_GetObjectItemCaseSensitive(hand, "location") : NULL;
    if (cJSON_IsObject(location)) {
        cJSON *left = cJSON_GetObjectItemCaseSensitive(location, "left");
        cJSON *top = cJSON_GetObjectItemCaseSensitive(location, "top");
        cJSON *width = cJSON_GetObjectItemCaseSensitive(location, "width");
        cJSON *height = cJSON_GetObjectItemCaseSensitive(location, "height");
        overlay.box_left = cJSON_IsNumber(left) ? left->valueint : 0;
        overlay.box_top = cJSON_IsNumber(top) ? top->valueint : 0;
        overlay.box_width = cJSON_IsNumber(width) ? width->valueint : 0;
        overlay.box_height = cJSON_IsNumber(height) ? height->valueint : 0;
    }

    const cJSON *hand_parts = cJSON_IsObject(hand) ?
        cJSON_GetObjectItemCaseSensitive(hand, "hand_parts") : NULL;
    if (cJSON_IsObject(hand_parts)) {
        for (int i = 0; i < BAIDU_HAND_OVERLAY_POINTS; i++) {
            char key[4];
            snprintf(key, sizeof(key), "%d", i);

            const cJSON *point = cJSON_GetObjectItemCaseSensitive(hand_parts, key);
            const cJSON *x = cJSON_IsObject(point) ?
                cJSON_GetObjectItemCaseSensitive(point, "x") : NULL;
            const cJSON *y = cJSON_IsObject(point) ?
                cJSON_GetObjectItemCaseSensitive(point, "y") : NULL;
            const cJSON *score = cJSON_IsObject(point) ?
                cJSON_GetObjectItemCaseSensitive(point, "score") : NULL;

            if (cJSON_IsNumber(x) && cJSON_IsNumber(y)) {
                overlay.points[i].x = x->valueint;
                overlay.points[i].y = y->valueint;
                overlay.points[i].score = cJSON_IsNumber(score) ? (float)score->valuedouble : 1.0f;
                overlay.points[i].valid = true;
            }
        }
    }

    s_overlay = overlay;
}

static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    if (evt->event_id != HTTP_EVENT_ON_DATA || !evt->data || evt->data_len <= 0) {
        return ESP_OK;
    }

    http_response_buf_t *buf = (http_response_buf_t *)evt->user_data;
    if (!buf || !buf->data || buf->len + evt->data_len >= buf->cap) {
        ESP_LOGW(TAG, "HTTP response buffer is full");
        return ESP_FAIL;
    }

    memcpy(buf->data + buf->len, evt->data, evt->data_len);
    buf->len += evt->data_len;
    buf->data[buf->len] = '\0';
    return ESP_OK;
}

static esp_err_t http_post_form(const char *url, const char *body,
                                char *response, size_t response_size,
                                int *status_code)
{
    http_response_buf_t response_buf = {
        .data = response,
        .len = 0,
        .cap = response_size,
    };
    response[0] = '\0';

    esp_http_client_config_t config = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .event_handler = http_event_handler,
        .user_data = &response_buf,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 20000,
        .buffer_size = 512,
        .buffer_size_tx = 512,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        return ESP_ERR_NO_MEM;
    }

    esp_http_client_set_header(client, "Content-Type", "application/x-www-form-urlencoded");
    esp_http_client_set_header(client, "Accept", "application/json");
    esp_http_client_set_post_field(client, body, strlen(body));

    esp_err_t err = esp_http_client_perform(client);
    if (status_code) {
        *status_code = esp_http_client_get_status_code(client);
    }
    esp_http_client_cleanup(client);
    return err;
}

static esp_err_t baidu_refresh_access_token(void)
{
    int64_t now_us = esp_timer_get_time();
    if (s_access_token[0] && now_us < s_token_expire_at_us - TOKEN_REFRESH_MARGIN_US) {
        return ESP_OK;
    }

    char body[256];
    snprintf(body, sizeof(body),
             "grant_type=client_credentials&client_id=%s&client_secret=%s",
             BAIDU_HAND_API_KEY, BAIDU_HAND_SECRET_KEY);

    char *response = (char *)psram_calloc(1, TOKEN_RESPONSE_MAX);
    if (!response) {
        return ESP_ERR_NO_MEM;
    }

    int status = 0;
    esp_err_t err = http_post_form(BAIDU_TOKEN_URL, body, response, TOKEN_RESPONSE_MAX, &status);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Get token HTTP failed: %s", esp_err_to_name(err));
        free(response);
        return err;
    }
    if (status != 200) {
        ESP_LOGE(TAG, "Get token status=%d, body=%s", status, response);
        free(response);
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(response);
    if (!root) {
        ESP_LOGE(TAG, "Token JSON parse failed: %s", response);
        free(response);
        return ESP_FAIL;
    }

    cJSON *token = cJSON_GetObjectItemCaseSensitive(root, "access_token");
    cJSON *expires_in = cJSON_GetObjectItemCaseSensitive(root, "expires_in");
    if (!cJSON_IsString(token) || !token->valuestring) {
        ESP_LOGE(TAG, "Token response has no access_token: %s", response);
        cJSON_Delete(root);
        free(response);
        return ESP_FAIL;
    }

    strlcpy(s_access_token, token->valuestring, sizeof(s_access_token));

    int expires_sec = cJSON_IsNumber(expires_in) ? expires_in->valueint : 2592000;
    s_token_expire_at_us = now_us + (int64_t)expires_sec * 1000000LL;
    ESP_LOGI(TAG, "Access token refreshed, expires_in=%d seconds", expires_sec);

    cJSON_Delete(root);
    free(response);
    return ESP_OK;
}

static esp_err_t make_image_form_body(const uint8_t *jpeg, size_t jpeg_len, char **out_body)
{
    size_t b64_len = 0;
    int ret = mbedtls_base64_encode(NULL, 0, &b64_len, jpeg, jpeg_len);
    if (ret != MBEDTLS_ERR_BASE64_BUFFER_TOO_SMALL) {
        ESP_LOGE(TAG, "base64 size calc failed: -0x%x", -ret);
        return ESP_FAIL;
    }

    char *b64 = (char *)psram_malloc(b64_len + 1);
    if (!b64) {
        return ESP_ERR_NO_MEM;
    }

    ret = mbedtls_base64_encode((unsigned char *)b64, b64_len + 1, &b64_len, jpeg, jpeg_len);
    if (ret != 0) {
        ESP_LOGE(TAG, "base64 encode failed: -0x%x", -ret);
        free(b64);
        return ESP_FAIL;
    }
    b64[b64_len] = '\0';

    size_t encoded_len = 0;
    for (size_t i = 0; i < b64_len; i++) {
        char c = b64[i];
        encoded_len += ((c >= 'A' && c <= 'Z') ||
                        (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') ||
                        c == '-' || c == '_' || c == '.' || c == '~') ? 1 : 3;
    }

    char *body = (char *)psram_malloc(strlen("image=") + encoded_len + 1);
    if (!body) {
        free(b64);
        return ESP_ERR_NO_MEM;
    }

    strcpy(body, "image=");
    char *dst = body + strlen("image=");
    static const char hex[] = "0123456789ABCDEF";
    for (size_t i = 0; i < b64_len; i++) {
        unsigned char c = (unsigned char)b64[i];
        if ((c >= 'A' && c <= 'Z') ||
            (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            *dst++ = (char)c;
        } else {
            *dst++ = '%';
            *dst++ = hex[c >> 4];
            *dst++ = hex[c & 0x0f];
        }
    }
    *dst = '\0';
    free(b64);

    *out_body = body;
    return ESP_OK;
}

static esp_err_t log_hand_summary(const char *response)
{
#if BAIDU_HAND_LOG_RAW_RESULT
    ESP_LOGI(TAG, "Raw result: %s", response);
#endif

    cJSON *root = cJSON_Parse(response);
    if (!root) {
        ESP_LOGW(TAG, "Hand result JSON parse failed");
        return ESP_FAIL;
    }

    cJSON *error_code = cJSON_GetObjectItemCaseSensitive(root, "error_code");
    if (cJSON_IsNumber(error_code)) {
        cJSON *error_msg = cJSON_GetObjectItemCaseSensitive(root, "error_msg");
        ESP_LOGE(TAG, "Baidu error code=%d msg=%s",
                 error_code->valueint,
                 cJSON_IsString(error_msg) ? error_msg->valuestring : "");
        cJSON_Delete(root);
        return error_code->valueint == 17 ? ESP_ERR_TIMEOUT : ESP_FAIL;
    }

    cJSON *result_num = cJSON_GetObjectItemCaseSensitive(root, "result_num");
    if (!cJSON_IsNumber(result_num)) {
        result_num = cJSON_GetObjectItemCaseSensitive(root, "hand_num");
    }
    if (!cJSON_IsNumber(result_num)) {
        result_num = cJSON_GetObjectItemCaseSensitive(root, "person_num");
    }
    int hand_count = cJSON_IsNumber(result_num) ? result_num->valueint : -1;
    ESP_LOGI(TAG, "Hand/person count=%d", hand_count);

    cJSON *result = cJSON_GetObjectItemCaseSensitive(root, "result");
    if (!cJSON_IsArray(result)) {
        result = cJSON_GetObjectItemCaseSensitive(root, "hand_info");
    }
    if (cJSON_IsArray(result)) {
        if (hand_count == 0 || cJSON_GetArraySize(result) <= 0) {
            gesture_motion_reset();
            gesture_motion_reset_last_motion();
            gesture_stabilize_reset();
            reset_final_lock();
            clear_hand_overlay(hand_count);
#if BAIDU_HAND_SERIAL_RESULT_ENABLE
            ESP_LOGI(TAG, "========== RECOGNITION RESULT ==========");
            ESP_LOGI(TAG, "type=CURRENT gesture=NONE meaning=NO_HAND confidence=0.00");
            ESP_LOGI(TAG, "========================================");
#endif
            cJSON_Delete(root);
            return ESP_OK;
        }

        cJSON *hand = cJSON_GetArrayItem(result, 0);
        cJSON *hand_info = cJSON_IsObject(hand) ?
            cJSON_GetObjectItemCaseSensitive(hand, "hand_info") : NULL;
        cJSON *location = cJSON_IsObject(hand) ?
            cJSON_GetObjectItemCaseSensitive(hand, "location") : NULL;

        update_hand_overlay(hand, hand_count);

        if (cJSON_IsString(hand_info)) {
            ESP_LOGI(TAG, "First hand type=%s", hand_info->valuestring);
        }

        gesture_result_t gesture = gesture_recognize_from_hand(hand);
        ESP_LOGI(TAG, "Gesture candidate=%s meaning=%s confidence=%.2f",
                 gesture.name, gesture.meaning, gesture.confidence);
        update_overlay_current_gesture(gesture);
        print_serial_result("CURRENT", gesture.name, gesture.meaning, gesture.confidence);
        log_hand_keypoints(hand);
#if BAIDU_HAND_MOTION_ENABLE
        motion_result_t motion = gesture_motion_update(hand, gesture);
        if (motion.id != MOTION_NONE) {
            ESP_LOGI(TAG, "Motion confirmed=%s meaning=%s speech=%s confidence=%.2f",
                     motion.name, motion.meaning, motion.speech, motion.confidence);
            print_serial_result("DYNAMIC_CONFIRMED", motion.name, motion.meaning, motion.confidence);
            update_overlay_final_result(motion.name, motion.meaning, motion.confidence);
            speak_with_cooldown(motion.speech);
            set_final_lock();
            gesture_stabilize_reset();
            cJSON_Delete(root);
            return ESP_OK;
        }
#endif
        if (s_final_locked_until_no_hand) {
            if (locked_frame_can_switch(gesture)) {
                const char *meaning = final_meaning_from_gesture(gesture.id);
                ESP_LOGI(TAG, "Final lock switched by stable gesture=%s meaning=%s",
                         gesture.name, meaning);
                print_serial_result("STATIC_CONFIRMED", gesture.name, meaning, gesture.confidence);
                update_overlay_final_result(gesture.name, meaning, gesture.confidence);
                set_final_lock();
                if (!gesture_motion_is_learning_any()) {
                    speak_with_cooldown(gesture.speech);
                }
            } else {
                ESP_LOGI(TAG, "Final result already emitted; waiting for NO_HAND or stable switch");
            }
            cJSON_Delete(root);
            return ESP_OK;
        }
        gesture_result_t stable = gesture_stabilize(gesture);
        if (stable.id != GESTURE_NONE) {
            ESP_LOGI(TAG, "Gesture confirmed=%s meaning=%s speech=%s",
                     stable.name, stable.meaning, stable.speech);
            if (is_final_meaning_gesture(stable.id)) {
                print_serial_result("STATIC_CONFIRMED", stable.name, stable.meaning, stable.confidence);
                update_overlay_final_result(stable.name, stable.meaning, stable.confidence);
                set_final_lock();
                if (!gesture_motion_is_learning_any()) {
                    speak_with_cooldown(stable.speech);
                }
            } else {
                ESP_LOGI(TAG, "Ignoring non-target stable gesture=%s meaning=%s",
                         stable.name, stable.meaning);
            }
        }

        if (cJSON_IsObject(location)) {
            cJSON *left = cJSON_GetObjectItemCaseSensitive(location, "left");
            cJSON *top = cJSON_GetObjectItemCaseSensitive(location, "top");
            cJSON *width = cJSON_GetObjectItemCaseSensitive(location, "width");
            cJSON *height = cJSON_GetObjectItemCaseSensitive(location, "height");
            ESP_LOGI(TAG, "First hand box left=%d top=%d width=%d height=%d",
                     cJSON_IsNumber(left) ? left->valueint : -1,
                     cJSON_IsNumber(top) ? top->valueint : -1,
                     cJSON_IsNumber(width) ? width->valueint : -1,
                     cJSON_IsNumber(height) ? height->valueint : -1);
        }
    }

    cJSON_Delete(root);
    return ESP_OK;
}

esp_err_t baidu_hand_analyze_current_frame(void)
{
    esp_err_t err = baidu_refresh_access_token();
    if (err != ESP_OK) {
        return err;
    }

    camera_fb_t *fb = camera_shared_fb_get(3000);
    if (!fb) {
        ESP_LOGE(TAG, "Camera frame grab failed");
        return ESP_FAIL;
    }
    if (fb->format != PIXFORMAT_JPEG) {
        ESP_LOGE(TAG, "Camera frame is not JPEG");
        camera_shared_fb_return(fb);
        return ESP_ERR_INVALID_STATE;
    }

    char *body = NULL;
    err = make_image_form_body(fb->buf, fb->len, &body);
    ESP_LOGI(TAG, "Captured JPEG size=%u bytes", fb->len);
    camera_shared_fb_return(fb);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Build image form body failed: %s", esp_err_to_name(err));
        return err;
    }

    char *url = (char *)psram_malloc(strlen(BAIDU_HAND_URL_PREFIX) + strlen(s_access_token) + 1);
    char *response = (char *)psram_calloc(1, HAND_RESPONSE_MAX);
    if (!url || !response) {
        free(body);
        free(url);
        free(response);
        return ESP_ERR_NO_MEM;
    }

    strcpy(url, BAIDU_HAND_URL_PREFIX);
    strcat(url, s_access_token);

    int status = 0;
    err = http_post_form(url, body, response, HAND_RESPONSE_MAX, &status);
    free(body);
    free(url);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Hand analysis HTTP failed: %s", esp_err_to_name(err));
        free(response);
        return err;
    }
    if (status != 200) {
        ESP_LOGE(TAG, "Hand analysis status=%d, body=%s", status, response);
        free(response);
        return ESP_FAIL;
    }

    err = log_hand_summary(response);
    free(response);
    return err;
}

static void baidu_hand_task(void *arg)
{
    (void)arg;

    while (!wifi_is_ap_ready() && !wifi_is_sta_connected()) {
        vTaskDelay(pdMS_TO_TICKS(500));
    }

    while (!wifi_is_sta_connected()) {
        ESP_LOGI(TAG, "Waiting for STA IP before Baidu request; keep hotspot %s on", WIFI_STA_SSID);
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
    ESP_LOGI(TAG, "STA is online, Baidu hand analysis can use DNS/HTTPS");

#if BAIDU_HAND_MOTION_ENABLE && BAIDU_HAND_LEARN_EAT_ON_BOOT
    ESP_LOGI(TAG, "EAT learning mode: perform your dynamic EAT gesture now");
    gesture_motion_start_learning_eat();
#endif

    int fail_count = 0;
    while (1) {
        esp_err_t err = baidu_hand_analyze_current_frame();
        if (err != ESP_OK) {
            fail_count++;
            ESP_LOGW(TAG, "Hand analysis failed: %s", esp_err_to_name(err));
            if (err == ESP_ERR_TIMEOUT) {
                ESP_LOGW(TAG, "Baidu daily request limit reached; backing off for %d ms",
                         BAIDU_QUOTA_BACKOFF_MS);
                vTaskDelay(pdMS_TO_TICKS(BAIDU_QUOTA_BACKOFF_MS));
                fail_count = 0;
                continue;
            }
            if (fail_count >= 3) {
                ESP_LOGW(TAG, "Too many cloud failures, backing off for %d ms",
                         BAIDU_HAND_ERROR_BACKOFF_MS);
                vTaskDelay(pdMS_TO_TICKS(BAIDU_HAND_ERROR_BACKOFF_MS));
                fail_count = 0;
                continue;
            }
        } else {
            fail_count = 0;
        }
        vTaskDelay(pdMS_TO_TICKS(BAIDU_HAND_INTERVAL_MS));
    }
}

void baidu_hand_start(void)
{
#if BAIDU_HAND_ENABLE_AUTO_TASK
    xTaskCreatePinnedToCore(baidu_hand_task, "baidu_hand", 12288, NULL, 4, NULL, 1);
    ESP_LOGI(TAG, "Baidu hand analysis task started");
#else
    ESP_LOGI(TAG, "Baidu hand analysis auto task disabled");
#endif
}
