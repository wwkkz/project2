/**
 * WiFi: STA always on. AP optional (WIFI_AP_ENABLE).
 *
 * Phase 1: STA-only → find phone channel
 * Phase 2: STA-only or AP+STA, depending on WIFI_AP_ENABLE
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "wifi.h"

static const char *TAG = "wifi";

static EventGroupHandle_t s_events;
#define BIT_AP_STARTED     BIT0
#define BIT_STA_GOT_IP     BIT1

static char s_ap_ip[16] = "192.168.4.1";  // ESP-IDF default AP IP
static uint8_t s_sta_channel = 0;
static bool s_sta_available = true;
static esp_netif_t *s_sta_netif = NULL;

static void set_dns_server(esp_netif_t *netif, esp_netif_dns_type_t type, uint8_t a, uint8_t b, uint8_t c, uint8_t d)
{
    if (!netif) {
        return;
    }

    esp_netif_dns_info_t dns = {
        .ip = { .type = ESP_IPADDR_TYPE_V4, .u_addr = { .ip4 = { .addr = ESP_IP4TOADDR(a, b, c, d) } } }
    };

    esp_err_t err = esp_netif_set_dns_info(netif, type, &dns);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "set DNS %u.%u.%u.%u failed: %s", a, b, c, d, esp_err_to_name(err));
    }
}

static void set_public_dns(esp_netif_t *netif, const char *name)
{
    set_dns_server(netif, ESP_NETIF_DNS_MAIN, 8, 8, 8, 8);
    set_dns_server(netif, ESP_NETIF_DNS_BACKUP, 1, 1, 1, 1);
    ESP_LOGI(TAG, "%s DNS fixed to 8.8.8.8 / 1.1.1.1", name);
}

// ===== Phase 1: STA-only, get channel =====
static bool s_p1_got_channel = false;

static void p1_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_START) {
            esp_wifi_connect();
        } else if (id == WIFI_EVENT_STA_CONNECTED) {
            wifi_event_sta_connected_t *ev = data;
            s_sta_channel = ev->channel;
            s_p1_got_channel = true;
            ESP_LOGI(TAG, "[Phase1] STA connected, channel=%d", s_sta_channel);
        } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
            ESP_LOGW(TAG, "[Phase1] disconnected, retry...");
            vTaskDelay(1000 / portTICK_PERIOD_MS);
            esp_wifi_connect();
        }
    }
}

// ===== Phase 2: event handler (handles AP + STA events) =====
static void p2_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_AP_START) {
            ESP_LOGI(TAG, "AP started! %s -> http://%s", WIFI_AP_SSID, s_ap_ip);
            xEventGroupSetBits(s_events, BIT_AP_STARTED);
        } else if (id == WIFI_EVENT_AP_STACONNECTED) {
            wifi_event_ap_staconnected_t *ev = data;
            ESP_LOGI(TAG, "Device connected, MAC=%02x:%02x:%02x:%02x:%02x:%02x",
                     ev->mac[0],ev->mac[1],ev->mac[2],ev->mac[3],ev->mac[4],ev->mac[5]);
        } else if (id == WIFI_EVENT_AP_STADISCONNECTED) {
            wifi_event_ap_stadisconnected_t *ev = data;
            ESP_LOGI(TAG, "Device disconnected, MAC=%02x:%02x:%02x:%02x:%02x:%02x",
                     ev->mac[0],ev->mac[1],ev->mac[2],ev->mac[3],ev->mac[4],ev->mac[5]);
        } else if (id == WIFI_EVENT_STA_START) {
            esp_wifi_connect();
        } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
            wifi_event_sta_disconnected_t *ev = data;
            ESP_LOGW(TAG, "STA disconnected (reason:%d), reconnecting...", ev->reason);
            xEventGroupClearBits(s_events, BIT_STA_GOT_IP);
            vTaskDelay(2000 / portTICK_PERIOD_MS);
            esp_wifi_connect();
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = data;
        ESP_LOGI(TAG, "STA got IP: " IPSTR, IP2STR(&ev->ip_info.ip));
        set_public_dns(s_sta_netif, "STA");
        xEventGroupSetBits(s_events, BIT_STA_GOT_IP);
    }
}

// ===== Background WiFi task (non-blocking) =====
static void wifi_task(void *arg)
{
    s_events = xEventGroupCreate();

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
        ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    // ===== Phase 1: STA-only, get phone channel =====
    ESP_LOGI(TAG, "=== Phase 1: connecting STA to %s ===", WIFI_STA_SSID);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *p1_sta = esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, p1_handler, NULL));

    wifi_config_t sta_cfg = {
        .sta = {
            .ssid = WIFI_STA_SSID,
            .password = WIFI_STA_PASS,
            .pmf_cfg = { .capable = false, .required = false },
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    // Wait for STA connect with 15s timeout
    int p1_ticks = 0;
    while (!s_p1_got_channel && p1_ticks < (15000 / 200)) {
        vTaskDelay(200 / portTICK_PERIOD_MS);
        p1_ticks++;
    }

    if (s_p1_got_channel) {
        ESP_LOGI(TAG, "=== Phase 1 done: phone on channel %d ===", s_sta_channel);
    } else {
        s_sta_channel = 1;  // temporary AP channel until STA reconnects
        s_sta_available = true;
        ESP_LOGW(TAG, "=== Phase 1 timeout! Using default channel %d and keeping STA reconnect enabled ===", s_sta_channel);
    }

    // Unregister Phase 1, deinit WiFi, destroy Phase 1 netif
    ESP_ERROR_CHECK(esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, p1_handler));
    ESP_ERROR_CHECK(esp_wifi_stop());
    ESP_ERROR_CHECK(esp_wifi_deinit());
    esp_netif_destroy(p1_sta);

    // ===== Phase 2: STA-only or AP+STA =====
#if WIFI_AP_ENABLE
    ESP_LOGI(TAG, "=== Phase 2: AP+STA on channel %d ===", s_sta_channel);

    esp_netif_t *ap_netif = esp_netif_create_default_wifi_ap();
    s_sta_netif = esp_netif_create_default_wifi_sta();

    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, p2_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, p2_handler, NULL));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg));

    wifi_config_t ap_cfg = {
        .ap = {
            .ssid = WIFI_AP_SSID, .password = WIFI_AP_PASS,
            .ssid_len = strlen(WIFI_AP_SSID), .channel = s_sta_channel,
            .authmode = WIFI_AUTH_WPA2_PSK, .max_connection = 4,
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));

    esp_netif_napt_enable(ap_netif);
    set_public_dns(ap_netif, "AP");

    ESP_ERROR_CHECK(esp_wifi_start());

    // Read actual AP IP from netif
    esp_netif_ip_info_t ip_info;
    if (esp_netif_get_ip_info(ap_netif, &ip_info) == ESP_OK) {
        snprintf(s_ap_ip, sizeof(s_ap_ip), IPSTR, IP2STR(&ip_info.ip));
    }

    ESP_LOGI(TAG, "=== AP+STA ready ===");
    ESP_LOGI(TAG, "  AP:  %s  ->  http://%s", WIFI_AP_SSID, s_ap_ip);
    ESP_LOGI(TAG, "  STA: %s  (reconnecting until IP is available)", WIFI_STA_SSID);

#else  // WIFI_AP_ENABLE=0: STA-only
    ESP_LOGI(TAG, "=== Phase 2: STA-only on channel %d ===", s_sta_channel);

    s_sta_netif = esp_netif_create_default_wifi_sta();

    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, p2_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, p2_handler, NULL));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "=== STA-only ready ===");
    ESP_LOGI(TAG, "  STA: %s  (channel %d)", WIFI_STA_SSID, s_sta_channel);
#endif

    vTaskDelete(NULL);
}

void wifi_init(void)
{
    // Start WiFi connection in background — returns immediately
    xTaskCreate(wifi_task, "wifi_bg", 4096, NULL, 5, NULL);
}

bool wifi_is_ap_ready(void)
{
    return (xEventGroupGetBits(s_events) & BIT_AP_STARTED) != 0;
}

bool wifi_is_sta_connected(void)
{
    return (xEventGroupGetBits(s_events) & BIT_STA_GOT_IP) != 0;
}

bool wifi_is_sta_available(void)
{
    return s_sta_available;
}

const char* wifi_get_ap_ip(void)
{
    return s_ap_ip;
}
