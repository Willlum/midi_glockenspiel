#include <string.h>
#include <stdlib.h>

#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "mdns.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/timers.h"
#include "nvs.h"

#include "net_manager.h"
#include "setup_dns.h"

#define WIFI_NVS_NAMESPACE "glock_wifi"
#define WIFI_NVS_SSID_KEY "ssid"
#define WIFI_NVS_PASSWORD_KEY "password"
#define SETUP_AP_SSID "Glock-Setup"

static const char *TAG = "net_manager";

static esp_netif_t *s_sta_netif;
static esp_netif_t *s_ap_netif;
static SemaphoreHandle_t s_status_mutex;
static TimerHandle_t s_ap_shutdown_timer;
static bool s_started;
static bool s_has_credentials;
static bool s_setup_ap_enabled;
static bool s_connection_deferred;
static bool s_mdns_started;
static net_manager_status_t s_status = {
    .state = NET_MANAGER_STATE_SETUP,
};

static bool has_saved_credentials(void);

static esp_err_t start_mdns(void)
{
    if (s_mdns_started) {
        return ESP_OK;
    }

    esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        return err;
    }
    err = mdns_hostname_set("glock");
    if (err == ESP_OK) {
        err = mdns_instance_name_set("Glockenspiel");
    }
    if (err == ESP_OK) {
        err = mdns_service_add("Glockenspiel", "_http", "_tcp", 80, NULL, 0);
    }
    if (err != ESP_OK) {
        mdns_free();
        return err;
    }

    s_mdns_started = true;
    ESP_LOGI(TAG, "mDNS ready at glock.local with HTTP service on port 80");
    return ESP_OK;
}

static bool credentials_are_valid(const char *ssid, const char *password)
{
    size_t ssid_len = strnlen(ssid, NET_MANAGER_SSID_MAX_LEN + 1);
    size_t password_len = strnlen(password, NET_MANAGER_PASSWORD_MAX_LEN + 1);

    return ssid_len > 0 && ssid_len <= NET_MANAGER_SSID_MAX_LEN &&
           password_len >= 8 && password_len <= NET_MANAGER_PASSWORD_MAX_LEN;
}

static esp_err_t read_saved_credentials(char *ssid, size_t ssid_size,
                                       char *password, size_t password_size,
                                       bool *found)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(WIFI_NVS_NAMESPACE, NVS_READONLY, &nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        *found = false;
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }

    size_t stored_ssid_size = ssid_size;
    size_t stored_password_size = password_size;
    esp_err_t ssid_err = nvs_get_str(nvs, WIFI_NVS_SSID_KEY, ssid, &stored_ssid_size);
    esp_err_t password_err = nvs_get_str(nvs, WIFI_NVS_PASSWORD_KEY,
                                         password, &stored_password_size);
    nvs_close(nvs);

    if (ssid_err == ESP_ERR_NVS_NOT_FOUND && password_err == ESP_ERR_NVS_NOT_FOUND) {
        *found = false;
        return ESP_OK;
    }
    if (ssid_err != ESP_OK) {
        return ssid_err;
    }
    if (password_err != ESP_OK) {
        return password_err;
    }
    if (!credentials_are_valid(ssid, password)) {
        return ESP_ERR_INVALID_STATE;
    }

    *found = true;
    return ESP_OK;
}

static esp_err_t configure_station(const char *ssid, const char *password)
{
    wifi_config_t config = {0};
    memcpy(config.sta.ssid, ssid, strlen(ssid));
    memcpy(config.sta.password, password, strlen(password));
    config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    config.sta.pmf_cfg.capable = true;
    config.sta.pmf_cfg.required = false;

    return esp_wifi_set_config(WIFI_IF_STA, &config);
}

static esp_err_t save_credentials(const char *ssid, const char *password)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(WIFI_NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_str(nvs, WIFI_NVS_SSID_KEY, ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(nvs, WIFI_NVS_PASSWORD_KEY, password);
    }
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err;
}

static void set_state(net_manager_state_t state)
{
    xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    s_status.state = state;
    if (state != NET_MANAGER_STATE_CONNECTED) {
        s_status.ip[0] = '\0';
        s_status.rssi = 0;
    }
    xSemaphoreGive(s_status_mutex);
}

static void setup_ap_shutdown_timer(TimerHandle_t timer)
{
    (void)timer;
    if (!s_setup_ap_enabled || !has_saved_credentials()) {
        return;
    }

    net_manager_status_t status;
    xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    status = s_status;
    xSemaphoreGive(s_status_mutex);
    if (status.state != NET_MANAGER_STATE_CONNECTED) {
        return;
    }

    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not disable setup access point: %s", esp_err_to_name(err));
    }
}

static esp_err_t configure_setup_ap(void)
{
    wifi_config_t config = {0};
    size_t password_len = strlen(CONFIG_GLOCK_SETUP_AP_PASSWORD);
    if (password_len < 8 || password_len > NET_MANAGER_PASSWORD_MAX_LEN) {
        return ESP_ERR_INVALID_ARG;
    }

    memcpy(config.ap.ssid, SETUP_AP_SSID, sizeof(SETUP_AP_SSID));
    config.ap.ssid_len = sizeof(SETUP_AP_SSID) - 1;
    memcpy(config.ap.password, CONFIG_GLOCK_SETUP_AP_PASSWORD, password_len);
    config.ap.channel = 1;
    config.ap.max_connection = 4;
    config.ap.authmode = WIFI_AUTH_WPA2_PSK;
    config.ap.pmf_cfg.capable = true;
    config.ap.pmf_cfg.required = false;

    return esp_wifi_set_config(WIFI_IF_AP, &config);
}

static esp_err_t configure_setup_dns(esp_netif_t *ap_netif)
{
    esp_netif_ip_info_t ip_info;
    ESP_RETURN_ON_ERROR(esp_netif_get_ip_info(ap_netif, &ip_info),
                        TAG, "Could not read setup AP address");

    esp_netif_dns_info_t dns_info = {
        .ip = {
            .type = ESP_IPADDR_TYPE_V4,
            .u_addr.ip4 = ip_info.ip,
        },
    };
    ESP_RETURN_ON_ERROR(esp_netif_set_dns_info(ap_netif, ESP_NETIF_DNS_MAIN, &dns_info),
                        TAG, "Could not set setup AP DNS address");

    uint8_t offer_dns = 1;
    return esp_netif_dhcps_option(ap_netif, ESP_NETIF_OP_SET,
                                  ESP_NETIF_DOMAIN_NAME_SERVER,
                                  &offer_dns, sizeof(offer_dns));
}

static bool has_saved_credentials(void)
{
    xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    bool has_credentials = s_has_credentials;
    xSemaphoreGive(s_status_mutex);
    return has_credentials;
}

static bool connection_is_deferred(void)
{
    xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    bool deferred = s_connection_deferred;
    xSemaphoreGive(s_status_mutex);
    return deferred;
}

static void delayed_connect_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(750));

    esp_err_t err = esp_wifi_connect();
    xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    s_connection_deferred = false;
    xSemaphoreGive(s_status_mutex);

    if (err != ESP_OK) {
        set_state(NET_MANAGER_STATE_FAILED);
        ESP_LOGE(TAG, "Could not start Wi-Fi connection: %s", esp_err_to_name(err));
    }
    vTaskDelete(NULL);
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_START) {
        esp_err_t err = setup_dns_start(s_ap_netif);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Could not start captive DNS responder: %s", esp_err_to_name(err));
        }
        return;
    }

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_STOP) {
        setup_dns_stop();
        return;
    }

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        if (has_saved_credentials() && !connection_is_deferred()) {
            set_state(NET_MANAGER_STATE_CONNECTING);
            esp_err_t err = esp_wifi_connect();
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Initial Wi-Fi connection request failed: %s", esp_err_to_name(err));
            }
        }
        return;
    }

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *event = event_data;
        bool has_credentials = has_saved_credentials();
        bool deferred = connection_is_deferred();
        bool authentication_failed =
            event->reason == WIFI_REASON_AUTH_FAIL ||
            event->reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
            event->reason == WIFI_REASON_HANDSHAKE_TIMEOUT;
        bool report_failure = has_credentials && s_setup_ap_enabled && authentication_failed;
        set_state(deferred ? NET_MANAGER_STATE_CONNECTING :
                  report_failure ? NET_MANAGER_STATE_FAILED :
                  has_credentials ? NET_MANAGER_STATE_CONNECTING : NET_MANAGER_STATE_SETUP);
        if (s_setup_ap_enabled) {
            esp_err_t err = esp_wifi_set_mode(WIFI_MODE_APSTA);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Could not enable setup access point: %s", esp_err_to_name(err));
            }
        }
        if (deferred) {
            return;
        }
        if (report_failure) {
            ESP_LOGW(TAG, "Wi-Fi authentication failed; check the saved network password");
        } else if (has_credentials) {
            esp_err_t err = esp_wifi_connect();
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "Reconnect request failed: %s", esp_err_to_name(err));
            }
        }
        return;
    }

    if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = event_data;

        xSemaphoreTake(s_status_mutex, portMAX_DELAY);
        s_status.state = NET_MANAGER_STATE_CONNECTED;
        esp_ip4addr_ntoa(&event->ip_info.ip, s_status.ip, sizeof(s_status.ip));
        xSemaphoreGive(s_status_mutex);

        if (s_setup_ap_enabled &&
            xTimerChangePeriod(s_ap_shutdown_timer, pdMS_TO_TICKS(30000), 0) != pdPASS) {
            ESP_LOGE(TAG, "Could not schedule setup access point shutdown");
        }
        esp_err_t mdns_err = start_mdns();
        if (mdns_err != ESP_OK) {
            ESP_LOGE(TAG, "Could not start mDNS discovery: %s", esp_err_to_name(mdns_err));
        }
        ESP_LOGI(TAG, "Connected to the configured Wi-Fi network");
    }
}

esp_err_t net_manager_start(void)
{
    if (s_started) {
        return ESP_ERR_INVALID_STATE;
    }

    char ssid[NET_MANAGER_SSID_MAX_LEN + 1] = {0};
    char password[NET_MANAGER_PASSWORD_MAX_LEN + 1] = {0};
    esp_err_t err = read_saved_credentials(ssid, sizeof(ssid), password,
                                           sizeof(password), &s_has_credentials);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not read saved Wi-Fi settings: %s", esp_err_to_name(err));
        return err;
    }

    size_t setup_password_len = strlen(CONFIG_GLOCK_SETUP_AP_PASSWORD);
    s_setup_ap_enabled = setup_password_len >= 8 &&
                         setup_password_len <= NET_MANAGER_PASSWORD_MAX_LEN;
    if (!s_setup_ap_enabled && !s_has_credentials) {
        ESP_LOGE(TAG, "Set the per-device setup password in menuconfig to enable first-time setup");
        return ESP_ERR_INVALID_ARG;
    }

    s_status_mutex = xSemaphoreCreateMutex();
    if (s_status_mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (s_setup_ap_enabled) {
        s_ap_shutdown_timer = xTimerCreate("setup_ap_off", pdMS_TO_TICKS(30000),
                                           pdFALSE, NULL, setup_ap_shutdown_timer);
        if (s_ap_shutdown_timer == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "Network interface init failed");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "Default event loop init failed");

    if (s_setup_ap_enabled) {
        s_ap_netif = esp_netif_create_default_wifi_ap();
        if (s_ap_netif == NULL) {
            return ESP_ERR_NO_MEM;
        }
        ESP_RETURN_ON_ERROR(configure_setup_dns(s_ap_netif),
                            TAG, "Could not configure setup AP DNS");
    }
    s_sta_netif = esp_netif_create_default_wifi_sta();
    if (s_sta_netif == NULL) {
        return ESP_ERR_NO_MEM;
    }
    ESP_RETURN_ON_ERROR(esp_netif_set_hostname(s_sta_netif, "glock"),
                        TAG, "Could not set Wi-Fi hostname");

    wifi_init_config_t wifi_config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&wifi_config), TAG, "Wi-Fi driver init failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "Wi-Fi RAM storage setup failed");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                   wifi_event_handler, NULL),
                        TAG, "Wi-Fi event handler registration failed");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                   wifi_event_handler, NULL),
                        TAG, "IP event handler registration failed");

    wifi_mode_t mode = s_setup_ap_enabled ? WIFI_MODE_APSTA : WIFI_MODE_STA;
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(mode), TAG, "Wi-Fi mode setup failed");

    if (s_setup_ap_enabled) {
        ESP_RETURN_ON_ERROR(configure_setup_ap(), TAG, "Setup access point configuration failed");
    }
    if (s_has_credentials) {
        ESP_RETURN_ON_ERROR(configure_station(ssid, password), TAG, "Station configuration failed");
        memcpy(s_status.ssid, ssid, strlen(ssid) + 1);
        s_status.state = NET_MANAGER_STATE_CONNECTING;
    }

    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "Wi-Fi start failed");

    s_started = true;
    if (!s_has_credentials) {
        ESP_LOGI(TAG, "Setup access point started; join Glock-Setup and open http://192.168.4.1");
    }
    return ESP_OK;
}

esp_err_t net_manager_scan(net_manager_scan_result_t *results, size_t capacity, size_t *count)
{
    if (!s_started || results == NULL || count == NULL || capacity == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    wifi_scan_config_t scan_config = {
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .show_hidden = false,
        .scan_time.active.min = 100,
        .scan_time.active.max = 300,
    };
    ESP_RETURN_ON_ERROR(esp_wifi_scan_start(&scan_config, true), TAG, "Wi-Fi scan failed");

    uint16_t available = 0;
    ESP_RETURN_ON_ERROR(esp_wifi_scan_get_ap_num(&available), TAG, "Wi-Fi scan result count failed");
    uint16_t returned = available < capacity ? available : capacity;
    wifi_ap_record_t *records = calloc(returned == 0 ? 1 : returned, sizeof(*records));
    if (records == NULL) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = esp_wifi_scan_get_ap_records(&returned, records);
    if (err == ESP_OK) {
        for (uint16_t i = 0; i < returned; i++) {
            memcpy(results[i].ssid, records[i].ssid, sizeof(records[i].ssid));
            results[i].ssid[NET_MANAGER_SSID_MAX_LEN] = '\0';
            results[i].rssi = records[i].rssi;
            results[i].authmode = records[i].authmode;
        }
        *count = returned;
    }
    free(records);
    return err;
}

esp_err_t net_manager_set_credentials(const char *ssid, const char *password)
{
    if (!s_started || ssid == NULL || password == NULL ||
        !credentials_are_valid(ssid, password)) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = save_credentials(ssid, password);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not save Wi-Fi settings: %s", esp_err_to_name(err));
        return err;
    }

    xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    s_has_credentials = true;
    s_status.state = NET_MANAGER_STATE_CONNECTING;
    s_status.ssid[0] = '\0';
    memcpy(s_status.ssid, ssid, strlen(ssid) + 1);
    s_status.ip[0] = '\0';
    xSemaphoreGive(s_status_mutex);

    return ESP_OK;
}

esp_err_t net_manager_connect(void)
{
    if (!s_started || !has_saved_credentials()) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    s_connection_deferred = true;
    s_status.state = NET_MANAGER_STATE_CONNECTING;
    s_status.ip[0] = '\0';
    xSemaphoreGive(s_status_mutex);

    if (s_setup_ap_enabled) {
        esp_err_t err = esp_wifi_set_mode(WIFI_MODE_APSTA);
        if (err != ESP_OK) {
            xSemaphoreTake(s_status_mutex, portMAX_DELAY);
            s_connection_deferred = false;
            xSemaphoreGive(s_status_mutex);
            set_state(NET_MANAGER_STATE_FAILED);
            ESP_LOGE(TAG, "Could not retain setup access point: %s", esp_err_to_name(err));
            return err;
        }
    }

    char ssid[NET_MANAGER_SSID_MAX_LEN + 1] = {0};
    char password[NET_MANAGER_PASSWORD_MAX_LEN + 1] = {0};
    bool found = false;
    esp_err_t err = read_saved_credentials(ssid, sizeof(ssid), password,
                                           sizeof(password), &found);
    if (err == ESP_OK && !found) {
        err = ESP_ERR_INVALID_STATE;
    }
    if (err == ESP_OK) {
        err = configure_station(ssid, password);
    }
    if (err != ESP_OK) {
        xSemaphoreTake(s_status_mutex, portMAX_DELAY);
        s_connection_deferred = false;
        xSemaphoreGive(s_status_mutex);
        set_state(NET_MANAGER_STATE_FAILED);
        return err;
    }

    esp_err_t disconnect_err = esp_wifi_disconnect();
    if (disconnect_err != ESP_OK && disconnect_err != ESP_ERR_WIFI_NOT_CONNECT) {
        xSemaphoreTake(s_status_mutex, portMAX_DELAY);
        s_connection_deferred = false;
        xSemaphoreGive(s_status_mutex);
        set_state(NET_MANAGER_STATE_FAILED);
        ESP_LOGE(TAG, "Could not restart Wi-Fi connection: %s", esp_err_to_name(disconnect_err));
        return disconnect_err;
    }

    BaseType_t task_created = xTaskCreatePinnedToCore(delayed_connect_task, "wifi_connect",
                                                       3072, NULL, 5, NULL, 0);
    if (task_created != pdPASS) {
        xSemaphoreTake(s_status_mutex, portMAX_DELAY);
        s_connection_deferred = false;
        xSemaphoreGive(s_status_mutex);
        set_state(NET_MANAGER_STATE_FAILED);
        ESP_LOGE(TAG, "Could not schedule Wi-Fi connection task");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t net_manager_forget_credentials(void)
{
    if (!s_started) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_setup_ap_enabled) {
        return ESP_ERR_INVALID_STATE;
    }

    nvs_handle_t nvs;
    esp_err_t err = nvs_open(WIFI_NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    } else if (err == ESP_OK) {
        esp_err_t ssid_err = nvs_erase_key(nvs, WIFI_NVS_SSID_KEY);
        esp_err_t password_err = nvs_erase_key(nvs, WIFI_NVS_PASSWORD_KEY);
        if (ssid_err != ESP_OK && ssid_err != ESP_ERR_NVS_NOT_FOUND) {
            err = ssid_err;
        } else if (password_err != ESP_OK && password_err != ESP_ERR_NVS_NOT_FOUND) {
            err = password_err;
        } else {
            err = nvs_commit(nvs);
        }
        nvs_close(nvs);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not forget Wi-Fi settings: %s", esp_err_to_name(err));
        return err;
    }

    xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    s_has_credentials = false;
    xSemaphoreGive(s_status_mutex);
    err = esp_wifi_disconnect();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_CONNECT) {
        ESP_LOGE(TAG, "Could not disconnect from Wi-Fi: %s", esp_err_to_name(err));
        return err;
    }
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_AP), TAG, "Could not start setup access point");
    set_state(NET_MANAGER_STATE_SETUP);
    xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    s_status.ssid[0] = '\0';
    s_status.ip[0] = '\0';
    s_status.rssi = 0;
    xSemaphoreGive(s_status_mutex);
    return ESP_OK;
}

esp_err_t net_manager_get_status(net_manager_status_t *status)
{
    if (!s_started || status == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    *status = s_status;
    xSemaphoreGive(s_status_mutex);

    if (status->state == NET_MANAGER_STATE_CONNECTED) {
        wifi_ap_record_t ap_info;
        if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
            status->rssi = ap_info.rssi;
        }
    }
    return ESP_OK;
}
