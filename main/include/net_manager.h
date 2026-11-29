#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_wifi_types.h"

#define NET_MANAGER_SSID_MAX_LEN 32
#define NET_MANAGER_PASSWORD_MAX_LEN 63
#define NET_MANAGER_SCAN_MAX 20

typedef enum {
    NET_MANAGER_STATE_SETUP,
    NET_MANAGER_STATE_CONNECTING,
    NET_MANAGER_STATE_CONNECTED,
    NET_MANAGER_STATE_FAILED,
} net_manager_state_t;

typedef struct {
    char ssid[NET_MANAGER_SSID_MAX_LEN + 1];
    int8_t rssi;
    wifi_auth_mode_t authmode;
} net_manager_scan_result_t;

typedef struct {
    net_manager_state_t state;
    char ssid[NET_MANAGER_SSID_MAX_LEN + 1];
    char ip[16];
    int8_t rssi;
} net_manager_status_t;

esp_err_t net_manager_start(void);
esp_err_t net_manager_scan(net_manager_scan_result_t *results, size_t capacity, size_t *count);
esp_err_t net_manager_set_credentials(const char *ssid, const char *password);
esp_err_t net_manager_connect(void);
esp_err_t net_manager_forget_credentials(void);
esp_err_t net_manager_get_status(net_manager_status_t *status);
