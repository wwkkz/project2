#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "mqtt_client.h"
#include "tts.h"
#include "wifi.h"

static const char *TAG = "remote_speech";

#define REMOTE_SPEECH_BROKER_URI "mqtt://broker.emqx.io:1883"
#define REMOTE_SPEECH_TOPIC      "esp32/sign_speech/text"
#define REMOTE_SPEECH_MAX_TEXT   96
#define REMOTE_SPEECH_QUEUE_LEN  4

static QueueHandle_t s_speech_queue;
static esp_mqtt_client_handle_t s_mqtt;

static void copy_mqtt_field(char *dst, size_t dst_size, const char *src, int len)
{
    if (!dst || dst_size == 0) {
        return;
    }
    if (!src || len <= 0) {
        dst[0] = '\0';
        return;
    }
    size_t copy_len = (size_t)len;
    if (copy_len >= dst_size) {
        copy_len = dst_size - 1;
    }
    memcpy(dst, src, copy_len);
    dst[copy_len] = '\0';
}

static const char *shortcut_to_speech(const char *payload)
{
    if (!payload || !payload[0]) {
        return NULL;
    }

    if (strcmp(payload, "1") == 0 || strcasecmp(payload, "HELLO") == 0) {
        return "你好";
    }
    if (strcmp(payload, "2") == 0 || strcasecmp(payload, "THANKS") == 0) {
        return "谢谢";
    }
    if (strcmp(payload, "3") == 0 || strcasecmp(payload, "EAT") == 0) {
        return "吃饭";
    }

    return payload;
}

static void speech_task(void *arg)
{
    (void)arg;
    char text[REMOTE_SPEECH_MAX_TEXT];

    while (1) {
        if (xQueueReceive(s_speech_queue, text, portMAX_DELAY) == pdTRUE) {
            ESP_LOGI(TAG, "Remote speak: %s", text);
            tts_speak(text);
        }
    }
}

static void mqtt_event_handler(void *handler_args, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    (void)handler_args;
    (void)base;
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "MQTT connected, subscribing: %s", REMOTE_SPEECH_TOPIC);
        esp_mqtt_client_subscribe(event->client, REMOTE_SPEECH_TOPIC, 1);
        break;

    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "MQTT disconnected");
        break;

    case MQTT_EVENT_DATA: {
        char topic[80];
        char payload[REMOTE_SPEECH_MAX_TEXT];
        copy_mqtt_field(topic, sizeof(topic), event->topic, event->topic_len);
        copy_mqtt_field(payload, sizeof(payload), event->data, event->data_len);

        ESP_LOGI(TAG, "MQTT data topic=%s payload=%s", topic, payload);
        const char *speech = shortcut_to_speech(payload);
        if (speech && speech[0]) {
            char queued[REMOTE_SPEECH_MAX_TEXT];
            strlcpy(queued, speech, sizeof(queued));
            if (xQueueSend(s_speech_queue, queued, 0) != pdTRUE) {
                ESP_LOGW(TAG, "Speech queue full, drop: %s", queued);
            }
        }
        break;
    }

    case MQTT_EVENT_ERROR:
        ESP_LOGW(TAG, "MQTT error");
        break;

    default:
        break;
    }
}

static void mqtt_start_task(void *arg)
{
    (void)arg;

    while (!wifi_is_sta_connected()) {
        ESP_LOGI(TAG, "Waiting for STA IP before MQTT");
        vTaskDelay(pdMS_TO_TICKS(1000));
    }

    esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.uri = REMOTE_SPEECH_BROKER_URI,
    };

    s_mqtt = esp_mqtt_client_init(&mqtt_cfg);
    if (!s_mqtt) {
        ESP_LOGE(TAG, "MQTT init failed");
        vTaskDelete(NULL);
        return;
    }

    ESP_ERROR_CHECK(esp_mqtt_client_register_event(
        s_mqtt, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL));
    ESP_ERROR_CHECK(esp_mqtt_client_start(s_mqtt));
    ESP_LOGI(TAG, "MQTT remote speech started: %s / %s",
             REMOTE_SPEECH_BROKER_URI, REMOTE_SPEECH_TOPIC);

    vTaskDelete(NULL);
}

void remote_speech_start(void)
{
    if (!s_speech_queue) {
        s_speech_queue = xQueueCreate(REMOTE_SPEECH_QUEUE_LEN, REMOTE_SPEECH_MAX_TEXT);
    }
    if (!s_speech_queue) {
        ESP_LOGE(TAG, "Speech queue create failed");
        return;
    }

    xTaskCreate(speech_task, "remote_speech", 4096, NULL, 4, NULL);
    xTaskCreate(mqtt_start_task, "mqtt_speech", 4096, NULL, 4, NULL);
}
