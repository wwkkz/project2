#pragma once

#if __has_include("private_config.h")
#include "private_config.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

// STA - always on, connect to phone/router for internet
#ifndef WIFI_STA_SSID
#define WIFI_STA_SSID   "YOUR_WIFI_OR_HOTSPOT_NAME"
#endif
#ifndef WIFI_STA_PASS
#define WIFI_STA_PASS   "YOUR_WIFI_OR_HOTSPOT_PASSWORD"
#endif

// AP - ESP32 hotspot (0=STA only, 1=AP+STA)
#ifndef WIFI_AP_ENABLE
#define WIFI_AP_ENABLE   1
#endif
#ifndef WIFI_AP_SSID
#define WIFI_AP_SSID    "ESP32-Camera"
#endif
#ifndef WIFI_AP_PASS
#define WIFI_AP_PASS    "12345678"
#endif

// API
void wifi_init(void);
bool wifi_is_ap_ready(void);
bool wifi_is_sta_connected(void);
bool wifi_is_sta_available(void);
const char* wifi_get_ap_ip(void);

#ifdef __cplusplus
}
#endif
