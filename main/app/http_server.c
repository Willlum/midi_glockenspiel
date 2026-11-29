#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_log.h"

#include "net_manager.h"

#define HTTP_MAX_WIFI_REQUEST 256

static const char *TAG = "setup_http";
static httpd_handle_t s_server;

static const char setup_page[] =
    "<!doctype html><html lang=\"en\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<meta charset=\"utf-8\"><title>Glockenspiel Wi-Fi setup</title>"
    "<style>body{font:16px system-ui;max-width:34rem;margin:3rem auto;padding:0 1rem}"
    "label,input,select,button{display:block;width:100%;margin:.6rem 0;padding:.65rem;box-sizing:border-box}"
    "button{cursor:pointer}#message{min-height:1.5em}</style>"
    "<h1>Glockenspiel Wi-Fi setup</h1><p>Choose your 2.4 GHz home network.</p>"
    "<label for=\"ssid\">Network</label><select id=\"ssid\"></select>"
    "<button type=\"button\" onclick=\"scan()\">Refresh networks</button>"
    "<label for=\"password\">Wi-Fi password</label><input id=\"password\" type=\"password\" "
    "autocomplete=\"current-password\" required>"
    "<button onclick=\"save()\">Save and connect</button><p id=\"message\" role=\"status\"></p>"
    "<script>"
    "const ssid=document.querySelector('#ssid'),msg=document.querySelector('#message');"
    "async function scan(){msg.textContent='Scanning…';try{const r=await fetch('/api/wifi/scan');"
    "if(!r.ok)throw Error('Network scan failed');const a=await r.json();ssid.replaceChildren();"
    "for(const n of a.networks){const o=document.createElement('option');o.value=n.ssid;"
    "o.textContent=n.ssid+' ('+n.rssi+' dBm)';ssid.append(o)}msg.textContent=a.networks.length?'':'No networks found';"
    "}catch(e){msg.textContent=e.message}}"
    "async function save(){msg.textContent='Connecting…';try{const r=await fetch('/api/wifi',{method:'POST',"
    "headers:{'Content-Type':'application/json'},body:JSON.stringify({ssid:ssid.value,"
    "password:document.querySelector('#password').value})});const d=await r.json();"
    "if(!r.ok)throw Error(d.error||'Could not save Wi-Fi settings');"
    "msg.textContent='Settings saved. Rejoin your home Wi-Fi after the instrument connects.';"
    "}catch(e){msg.textContent=e.message}}scan();"
    "async function checkStatus(){try{const r=await fetch('/api/status');const s=await r.json();"
    "if(s.state==='failed')msg.textContent='Could not join that network. Check the Wi-Fi password and try again.';"
    "else if(s.state==='connected')msg.textContent='Connected to '+s.ssid+' at '+s.ip+'. "
    "Open this address after joining your home Wi-Fi.';"
    "}catch(e){}}setInterval(checkStatus,1500);checkStatus();"
    "</script></html>";

static esp_err_t send_json_error(httpd_req_t *req, const char *status, const char *message)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (cJSON_AddStringToObject(root, "error", message) == NULL) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (body == NULL) {
        return ESP_ERR_NO_MEM;
    }
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr(req, body);
    free(body);
    return err;
}

static esp_err_t root_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, setup_page, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t not_found_handler(httpd_req_t *req, httpd_err_code_t error)
{
    (void)error;
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/");
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, "Redirecting to setup page");
}

static esp_err_t scan_get_handler(httpd_req_t *req)
{
    net_manager_scan_result_t results[NET_MANAGER_SCAN_MAX];
    size_t count = 0;
    esp_err_t err = net_manager_scan(results, NET_MANAGER_SCAN_MAX, &count);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi scan failed: %s", esp_err_to_name(err));
        return send_json_error(req, "500 Internal Server Error", "Wi-Fi scan failed");
    }

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return ESP_ERR_NO_MEM;
    }
    cJSON *networks = cJSON_AddArrayToObject(root, "networks");
    if (networks == NULL) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }

    for (size_t i = 0; i < count; i++) {
        cJSON *network = cJSON_CreateObject();
        if (network == NULL) {
            cJSON_Delete(root);
            return ESP_ERR_NO_MEM;
        }
        if (cJSON_AddStringToObject(network, "ssid", results[i].ssid) == NULL ||
            cJSON_AddNumberToObject(network, "rssi", results[i].rssi) == NULL ||
            cJSON_AddNumberToObject(network, "authmode", results[i].authmode) == NULL) {
            cJSON_Delete(network);
            cJSON_Delete(root);
            return ESP_ERR_NO_MEM;
        }
        if (!cJSON_AddItemToArray(networks, network)) {
            cJSON_Delete(network);
            cJSON_Delete(root);
            return ESP_ERR_NO_MEM;
        }
    }

    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (body == NULL) {
        return ESP_ERR_NO_MEM;
    }
    httpd_resp_set_type(req, "application/json");
    err = httpd_resp_sendstr(req, body);
    free(body);
    return err;
}

static esp_err_t wifi_post_handler(httpd_req_t *req)
{
    if (req->content_len <= 0 || req->content_len > HTTP_MAX_WIFI_REQUEST) {
        return send_json_error(req, "400 Bad Request", "Invalid request size");
    }

    char body[HTTP_MAX_WIFI_REQUEST + 1];
    size_t received = 0;
    while (received < (size_t)req->content_len) {
        int result = httpd_req_recv(req, body + received,
                                    (size_t)req->content_len - received);
        if (result == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (result <= 0) {
            return ESP_FAIL;
        }
        received += result;
    }
    body[received] = '\0';

    cJSON *root = cJSON_Parse(body);
    const cJSON *ssid = root == NULL ? NULL : cJSON_GetObjectItemCaseSensitive(root, "ssid");
    const cJSON *password = root == NULL ? NULL : cJSON_GetObjectItemCaseSensitive(root, "password");
    if (!cJSON_IsString(ssid) || !cJSON_IsString(password)) {
        cJSON_Delete(root);
        return send_json_error(req, "400 Bad Request", "SSID and password are required");
    }

    esp_err_t err = net_manager_set_credentials(ssid->valuestring, password->valuestring);
    cJSON_Delete(root);
    if (err == ESP_ERR_INVALID_ARG) {
        return send_json_error(req, "400 Bad Request", "SSID or password length is invalid");
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not apply Wi-Fi settings: %s", esp_err_to_name(err));
        return send_json_error(req, "500 Internal Server Error", "Could not apply Wi-Fi settings");
    }

    httpd_resp_set_status(req, "202 Accepted");
    httpd_resp_set_type(req, "application/json");
    esp_err_t response_err = httpd_resp_sendstr(req, "{\"state\":\"connecting\"}");
    esp_err_t connect_err = net_manager_connect();
    if (connect_err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi settings were saved but connection could not start: %s",
                 esp_err_to_name(connect_err));
    }
    return response_err;
}

static esp_err_t wifi_delete_handler(httpd_req_t *req)
{
    esp_err_t err = net_manager_forget_credentials();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not forget Wi-Fi settings: %s", esp_err_to_name(err));
        return send_json_error(req, "500 Internal Server Error", "Could not forget Wi-Fi settings");
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"state\":\"setup\"}");
}

static esp_err_t status_get_handler(httpd_req_t *req)
{
    net_manager_status_t status;
    esp_err_t err = net_manager_get_status(&status);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not read network status: %s", esp_err_to_name(err));
        return send_json_error(req, "500 Internal Server Error", "Could not read network status");
    }

    const char *state = status.state == NET_MANAGER_STATE_CONNECTED ? "connected" :
                        status.state == NET_MANAGER_STATE_CONNECTING ? "connecting" :
                        status.state == NET_MANAGER_STATE_FAILED ? "failed" : "setup";
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (cJSON_AddStringToObject(root, "state", state) == NULL ||
        cJSON_AddStringToObject(root, "ssid", status.ssid) == NULL ||
        cJSON_AddStringToObject(root, "ip", status.ip) == NULL ||
        cJSON_AddNumberToObject(root, "rssi", status.rssi) == NULL) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (body == NULL) {
        return ESP_ERR_NO_MEM;
    }
    httpd_resp_set_type(req, "application/json");
    err = httpd_resp_sendstr(req, body);
    free(body);
    return err;
}

static const httpd_uri_t s_root_uri = {
    .uri = "/",
    .method = HTTP_GET,
    .handler = root_get_handler,
};

static const httpd_uri_t s_scan_uri = {
    .uri = "/api/wifi/scan",
    .method = HTTP_GET,
    .handler = scan_get_handler,
};

static const httpd_uri_t s_wifi_post_uri = {
    .uri = "/api/wifi",
    .method = HTTP_POST,
    .handler = wifi_post_handler,
};

static const httpd_uri_t s_wifi_delete_uri = {
    .uri = "/api/wifi",
    .method = HTTP_DELETE,
    .handler = wifi_delete_handler,
};

static const httpd_uri_t s_status_uri = {
    .uri = "/api/status",
    .method = HTTP_GET,
    .handler = status_get_handler,
};

esp_err_t http_server_start(void)
{
    if (s_server != NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.core_id = 0;
    config.stack_size = 8192;
    config.server_port = 80;
    config.max_open_sockets = 7;
    config.max_uri_handlers = 5;
    config.recv_wait_timeout = 15;
    config.lru_purge_enable = true;

    esp_err_t err = httpd_start(&s_server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP server start failed: %s", esp_err_to_name(err));
        return err;
    }

    const httpd_uri_t *uris[] = {
        &s_root_uri,
        &s_scan_uri,
        &s_wifi_post_uri,
        &s_wifi_delete_uri,
        &s_status_uri,
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        err = httpd_register_uri_handler(s_server, uris[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "HTTP route registration failed: %s", esp_err_to_name(err));
            httpd_stop(s_server);
            s_server = NULL;
            return err;
        }
    }
    err = httpd_register_err_handler(s_server, HTTPD_404_NOT_FOUND, not_found_handler);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP not-found handler registration failed: %s", esp_err_to_name(err));
        httpd_stop(s_server);
        s_server = NULL;
        return err;
    }
    return ESP_OK;
}
