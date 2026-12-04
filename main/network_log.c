#include "network_log.h"

#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "nvs_flash.h"

#define WIFI_SSID           "Le Sang"
#define WIFI_PASSWORD       "@1972sang"
#define LOG_PORT            5000
#define LOG_MESSAGE_SIZE    384
#define LOG_QUEUE_LENGTH    48
#define WIFI_READY_BIT      BIT0
#define LOG_CLIENT_BIT      BIT1
#define DISCOVERY_REQUEST   "MMS_DISCOVER_V1"

static const char *TAG = "NET_LOG";
static EventGroupHandle_t network_events;
static QueueHandle_t log_messages;

typedef struct {
    uint16_t length;
    char text[LOG_MESSAGE_SIZE];
} log_message_t;

static int network_log_vprintf(const char *format, va_list args)
{
    va_list console_args;
    va_copy(console_args, args);
    int result = vprintf(format, console_args);
    va_end(console_args);

    // Keep socket I/O out of the log callback and the sensor tasks.
    if ((xEventGroupGetBits(network_events) & LOG_CLIENT_BIT) != 0) {
        log_message_t message;
        va_list network_args;
        va_copy(network_args, args);
        int length = vsnprintf(message.text, sizeof(message.text), format, network_args);
        va_end(network_args);
        if (length > 0) {
            if (length >= (int)sizeof(message.text)) {
                length = sizeof(message.text) - 1;
                message.text[length - 1] = '\n';
            }
            message.length = length;
            // A full queue drops the new message instead of blocking its caller.
            xQueueSend(log_messages, &message, 0);
        }
    }
    return result;
}

int network_log_printf(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int result = network_log_vprintf(format, args);
    va_end(args);
    return result;
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = event_data;
        xEventGroupSetBits(network_events, WIFI_READY_BIT);
        ESP_LOGI(TAG, "IP=" IPSTR " TCP/UDP port=%d", IP2STR(&event->ip_info.ip), LOG_PORT);
        return;
    }

    if (event_id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *event = event_data;
        xEventGroupClearBits(network_events, WIFI_READY_BIT);
        ESP_LOGW(TAG, "Wi-Fi disconnected (reason %u); reconnecting", event->reason);
    }
    if (event_id == WIFI_EVENT_STA_START || event_id == WIFI_EVENT_STA_DISCONNECTED) {
        esp_err_t err = esp_wifi_connect();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Wi-Fi connect failed: %s", esp_err_to_name(err));
        }
    }
}

static int create_bound_socket(int type)
{
    int sock = socket(AF_INET, type, 0);
    if (sock < 0) {
        ESP_LOGE(TAG, "Socket creation failed: errno %d", errno);
        return -1;
    }

    int reuse = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    const struct sockaddr_in address = {
        .sin_family = AF_INET,
        .sin_port = htons(LOG_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (const struct sockaddr *)&address, sizeof(address)) < 0) {
        ESP_LOGE(TAG, "Socket bind failed: errno %d", errno);
        close(sock);
        return -1;
    }
    return sock;
}

static bool send_log_message(int client, const log_message_t *message)
{
    size_t sent = 0;
    while (sent < message->length) {
        int count = send(client, message->text + sent, message->length - sent, 0);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            return false;
        }
        sent += count;
    }
    return true;
}

static void stream_logs(int client)
{
    const struct timeval timeout = {.tv_sec = 2};
    if (setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) < 0) {
        ESP_LOGW(TAG, "Could not set send timeout: errno %d", errno);
        return;
    }

    xQueueReset(log_messages);
    xEventGroupSetBits(network_events, LOG_CLIENT_BIT);
    ESP_LOGI(TAG, "Log client connected");

    while ((xEventGroupGetBits(network_events) & WIFI_READY_BIT) != 0) {
        char input;
        int received = recv(client, &input, sizeof(input), MSG_DONTWAIT);
        if (received == 0 ||
            (received < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            break;
        }

        log_message_t message;
        if (xQueueReceive(log_messages, &message, pdMS_TO_TICKS(200)) == pdTRUE &&
            !send_log_message(client, &message)) {
            break;
        }
    }

    xEventGroupClearBits(network_events, LOG_CLIENT_BIT);
}

static void tcp_log_task(void *arg)
{
    for (;;) {
        xEventGroupWaitBits(network_events, WIFI_READY_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
        int server = create_bound_socket(SOCK_STREAM);
        if (server >= 0) {
            if (listen(server, 1) == 0) {
                ESP_LOGI(TAG, "TCP log server listening on port %d", LOG_PORT);
                for (;;) {
                    int client = accept(server, NULL, NULL);
                    if (client < 0) {
                        ESP_LOGW(TAG, "Accept failed: errno %d", errno);
                        break;
                    }
                    stream_logs(client);
                    shutdown(client, SHUT_RDWR);
                    close(client);
                    ESP_LOGI(TAG, "Log client disconnected");
                }
            } else {
                ESP_LOGE(TAG, "Listen failed: errno %d", errno);
            }
            close(server);
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static void discovery_task(void *arg)
{
    for (;;) {
        xEventGroupWaitBits(network_events, WIFI_READY_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
        int sock = create_bound_socket(SOCK_DGRAM);
        if (sock >= 0) {
            for (;;) {
                char request[64];
                struct sockaddr_in sender;
                socklen_t sender_length = sizeof(sender);
                int length = recvfrom(sock, request, sizeof(request), 0,
                                      (struct sockaddr *)&sender, &sender_length);
                if (length < 0) {
                    ESP_LOGW(TAG, "Discovery receive failed: errno %d", errno);
                    break;
                }
                if (length == (int)sizeof(DISCOVERY_REQUEST) - 1 &&
                    memcmp(request, DISCOVERY_REQUEST, length) == 0) {
                    char response[48];
                    int response_length = snprintf(response, sizeof(response),
                                                   "MMS_ESP32S3_V1:%d", LOG_PORT);
                    sendto(sock, response, response_length, 0,
                           (const struct sockaddr *)&sender, sender_length);
                }
            }
            close(sock);
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void network_log_init(void)
{
    network_events = xEventGroupCreate();
    log_messages = xQueueCreate(LOG_QUEUE_LENGTH, sizeof(log_message_t));
    ESP_ERROR_CHECK(network_events && log_messages ? ESP_OK : ESP_ERR_NO_MEM);
    esp_log_set_vprintf(network_log_vprintf);

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *station = esp_netif_create_default_wifi_sta();
    ESP_ERROR_CHECK(station ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(esp_netif_set_hostname(station, "mms-esp32s3"));

    const wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_config));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                              wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                              wifi_event_handler, NULL));
    wifi_config_t wifi_config = {
        .sta = {.ssid = WIFI_SSID, .password = WIFI_PASSWORD},
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_ERROR_CHECK(xTaskCreate(tcp_log_task, "tcp_log", 4096, NULL, 4, NULL) == pdPASS
                    ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(xTaskCreate(discovery_task, "log_discovery", 4096, NULL, 3, NULL) == pdPASS
                    ? ESP_OK : ESP_ERR_NO_MEM);
}
