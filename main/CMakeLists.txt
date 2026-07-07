idf_component_register(SRCS take_picture.c wifi.c http_stream.c tts.c tcp_server.c baidu_hand.c camera_shared.c gesture_recognizer.c gesture_motion.c remote_speech.c
                        PRIV_INCLUDE_DIRS .
                        PRIV_REQUIRES nvs_flash esp_psram esp_wifi esp_netif esp_event esp_timer esp_http_server esp_http_client esp-tls esp_partition driver lwip mbedtls json mqtt)
