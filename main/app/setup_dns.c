#include <errno.h>
#include <stdbool.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

#include "setup_dns.h"

#define DNS_PORT 53
#define DNS_PACKET_MAX 512
#define DNS_HEADER_SIZE 12
#define DNS_TYPE_A 1
#define DNS_CLASS_IN 1

static const char *TAG = "setup_dns";
static portMUX_TYPE s_dns_lock = portMUX_INITIALIZER_UNLOCKED;
static TaskHandle_t s_dns_task;
static int s_dns_socket = -1;
static bool s_dns_enabled;
static esp_ip4_addr_t s_ap_ip;

static bool dns_is_enabled(void)
{
    bool enabled;
    portENTER_CRITICAL(&s_dns_lock);
    enabled = s_dns_enabled;
    portEXIT_CRITICAL(&s_dns_lock);
    return enabled;
}

static void dns_set_enabled(bool enabled)
{
    portENTER_CRITICAL(&s_dns_lock);
    s_dns_enabled = enabled;
    portEXIT_CRITICAL(&s_dns_lock);
}

static uint16_t read_u16(const uint8_t *data)
{
    return (uint16_t)((uint16_t)data[0] << 8) | data[1];
}

static void write_u16(uint8_t *data, uint16_t value)
{
    data[0] = (uint8_t)(value >> 8);
    data[1] = (uint8_t)value;
}

static size_t dns_question_end(const uint8_t *packet, size_t packet_len)
{
    if (packet_len < DNS_HEADER_SIZE || read_u16(packet + 4) != 1) {
        return 0;
    }

    size_t offset = DNS_HEADER_SIZE;
    size_t name_len = 0;
    while (offset < packet_len) {
        uint8_t label_len = packet[offset++];
        if (label_len == 0) {
            break;
        }
        if ((label_len & 0xc0) != 0 || label_len > 63 ||
            offset + label_len > packet_len) {
            return 0;
        }
        name_len += (size_t)label_len + 1;
        if (name_len > 255) {
            return 0;
        }
        offset += label_len;
    }

    if (offset > packet_len || packet[offset - 1] != 0 ||
        packet_len - offset < 4) {
        return 0;
    }
    return offset + 4;
}

static size_t make_dns_response(const uint8_t *query, size_t query_len,
                                uint8_t *response, size_t response_capacity)
{
    size_t question_end = dns_question_end(query, query_len);
    if (question_end == 0 || question_end + 16 > response_capacity) {
        return 0;
    }

    uint16_t flags = read_u16(query + 2);
    if ((flags & 0x8000) != 0 || (flags & 0x7800) != 0 ||
        read_u16(query + 6) != 0 || read_u16(query + 8) != 0) {
        return 0;
    }

    uint16_t qtype = read_u16(query + question_end - 4);
    uint16_t qclass = read_u16(query + question_end - 2);
    if (qclass != DNS_CLASS_IN) {
        return 0;
    }

    size_t response_len = question_end;
    bool answer_a = qtype == DNS_TYPE_A;
    if (answer_a) {
        memcpy(response, query, question_end);
        response[response_len++] = 0xc0;
        response[response_len++] = 0x0c;
        write_u16(response + response_len, DNS_TYPE_A);
        response_len += 2;
        write_u16(response + response_len, DNS_CLASS_IN);
        response_len += 2;
        memset(response + response_len, 0, 4);
        response_len += 4;
        write_u16(response + response_len, 4);
        response_len += 2;
        memcpy(response + response_len, &s_ap_ip.addr, sizeof(s_ap_ip.addr));
        response_len += sizeof(s_ap_ip.addr);
    } else {
        memcpy(response, query, question_end);
    }

    write_u16(response + 2, (uint16_t)(0x8400 | (flags & 0x0100)));
    write_u16(response + 4, 1);
    write_u16(response + 6, answer_a ? 1 : 0);
    write_u16(response + 8, 0);
    write_u16(response + 10, 0);
    return response_len;
}

static void setup_dns_task(void *arg)
{
    (void)arg;
    uint8_t query[DNS_PACKET_MAX];
    uint8_t response[DNS_PACKET_MAX];

    while (true) {
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(s_dns_socket, &read_fds);
        struct timeval timeout = {.tv_sec = 1, .tv_usec = 0};
        int ready = select(s_dns_socket + 1, &read_fds, NULL, NULL, &timeout);
        if (ready <= 0) {
            continue;
        }

        struct sockaddr_in client_addr;
        socklen_t client_addr_len = sizeof(client_addr);
        int received = recvfrom(s_dns_socket, query, sizeof(query), 0,
                                (struct sockaddr *)&client_addr, &client_addr_len);
        if (received < 0) {
            ESP_LOGW(TAG, "DNS receive failed: errno %d", errno);
            continue;
        }
        if (!dns_is_enabled()) {
            continue;
        }

        size_t response_len = make_dns_response(query, (size_t)received,
                                                response, sizeof(response));
        if (response_len == 0) {
            continue;
        }
        if (sendto(s_dns_socket, response, response_len, 0,
                   (struct sockaddr *)&client_addr, client_addr_len) < 0) {
            ESP_LOGW(TAG, "DNS response failed: errno %d", errno);
        }
    }
}

esp_err_t setup_dns_start(esp_netif_t *ap_netif)
{
    if (ap_netif == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_dns_task != NULL) {
        dns_set_enabled(true);
        return ESP_OK;
    }

    esp_netif_ip_info_t ip_info;
    esp_err_t err = esp_netif_get_ip_info(ap_netif, &ip_info);
    if (err != ESP_OK) {
        return err;
    }
    if (ip_info.ip.addr == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    s_ap_ip = ip_info.ip;

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0) {
        ESP_LOGE(TAG, "Could not create DNS socket: errno %d", errno);
        return ESP_FAIL;
    }

    struct sockaddr_in address = {
        .sin_family = AF_INET,
        .sin_port = htons(DNS_PORT),
        .sin_addr.s_addr = ip_info.ip.addr,
    };
    if (bind(sock, (struct sockaddr *)&address, sizeof(address)) < 0) {
        ESP_LOGE(TAG, "Could not bind DNS socket to setup AP: errno %d", errno);
        close(sock);
        return ESP_FAIL;
    }

    s_dns_socket = sock;
    BaseType_t task_created = xTaskCreatePinnedToCore(setup_dns_task, "setup_dns",
                                                      3072, NULL, 4,
                                                      &s_dns_task, 0);
    if (task_created != pdPASS) {
        close(s_dns_socket);
        s_dns_socket = -1;
        s_dns_task = NULL;
        return ESP_ERR_NO_MEM;
    }
    dns_set_enabled(true);
    ESP_LOGI(TAG, "Captive DNS responder bound to the setup AP");
    return ESP_OK;
}

void setup_dns_stop(void)
{
    dns_set_enabled(false);
}
