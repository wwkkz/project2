/**
 * TCP Client - connects to ESP32 B (TCP Server), receives text, speaks via TTS
 *
 * B: AP 192.168.4.1, TCP Server on port 8888
 * A: STA, connects to B → stays connected → recv text → tts_speak()
 */

#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "lwip/sockets.h"
#include "tcp_server.h"
#include "tts.h"
#include "wifi.h"

static const char *TAG = "tcp";

#define BUF_SIZE 1024

static void tcp_task(void *arg)
{
    char buf[BUF_SIZE];

    while (!wifi_is_sta_connected()) {
        ESP_LOGI(TAG, "Waiting for STA IP before TCP connect...");
        vTaskDelay(pdMS_TO_TICKS(1000));
    }

    while (1) {
        // ① 创建 socket
        int sock = socket(AF_INET, SOCK_STREAM, 0);
        if (sock < 0) {
            ESP_LOGE(TAG, "socket failed, retry...");
            vTaskDelay(pdMS_TO_TICKS(3000));
            continue;
        }

        // ② 连接 B 的 TCP Server
        struct sockaddr_in addr = {
            .sin_family = AF_INET,
            .sin_port   = htons(TCP_PORT),
        };
        inet_aton("192.168.4.1", &addr.sin_addr);

        ESP_LOGI(TAG, "Connecting to 192.168.4.1:%d...", TCP_PORT);
        if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
            ESP_LOGW(TAG, "connect failed, retry...");
            close(sock);
            vTaskDelay(pdMS_TO_TICKS(3000));
            continue;
        }
        ESP_LOGI(TAG, "Connected to B!");

        // ③ 循环接收文本
        while (1) {
            int n = recv(sock, buf, BUF_SIZE - 1, 0);
            if (n <= 0) {
                ESP_LOGW(TAG, "Connection lost, reconnecting...");
                break;
            }
            buf[n] = '\0';
            // 去掉末尾换行
            while (n > 0 && (buf[n-1] == '\n' || buf[n-1] == '\r')) {
                buf[--n] = '\0';
            }
            ESP_LOGI(TAG, "Received: %s", buf);
            tts_speak(buf);
        }
        close(sock);
    }
}

void tcp_server_start(void)
{
    xTaskCreate(tcp_task, "tcp_cli", 4096, NULL, 5, NULL);
}
