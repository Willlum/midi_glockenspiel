#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_log.h"

#include "device_status.h"
#include "midi_io.h"
#include "net_manager.h"
#include "playback_controller.h"

#define HTTP_MAX_WIFI_REQUEST 256
#define HTTP_MAX_CONTROL_REQUEST 320

static const char *TAG = "setup_http";
static httpd_handle_t s_server;

static const char setup_page[] =
    "<!doctype html><html lang=\"en\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<meta charset=\"utf-8\"><title>Glockenspiel control</title>"
    "<style>body{font:16px system-ui;max-width:42rem;margin:2rem auto;padding:0 1rem;background:#f7f7f7;color:#222}"
    "section{background:white;border:1px solid #ddd;border-radius:.5rem;padding:1rem;margin:1rem 0}"
    "label,input,select,button{display:block;width:100%;margin:.6rem 0;padding:.65rem;box-sizing:border-box}"
    "button{cursor:pointer}ul{padding-left:1.2rem}li{margin:.5rem 0}#message{min-height:1.5em}</style>"
    "<h1>Glockenspiel control</h1>"
    "<section><h2>Network</h2><p id=\"network\">Loading...</p></section>"
    "<section><h2>Hardware</h2><p id=\"hardware\">Loading...</p><ul id=\"drivers\"></ul></section>"
    "<section><h2>SD card library</h2><button id=\"refresh-songs\" type=\"button\">Refresh files</button>"
    "<ul id=\"songs\"></ul></section>"
    "<section><h2>Global volume</h2><label for=\"volume\">Volume: "
    "<output id=\"volume-value\">--</output></label>"
    "<input id=\"volume\" type=\"range\" min=\"0\" max=\"100\" step=\"1\" "
    "aria-label=\"Global volume\">"
    "<p>Output PWM: <span id=\"pwm-value\">--</span>% (mapped to 30–100%).</p>"
    "<p id=\"volume-save-status\"></p></section>"
    "<section><h2>Playback</h2><p id=\"playback\">Not ready</p>"
    "<button id=\"pause\" type=\"button\">Pause</button><button id=\"resume\" type=\"button\">Resume</button>"
    "<button id=\"next\" type=\"button\">Skip to next file</button>"
    "<button id=\"stop\" type=\"button\">Stop</button></section>"
    "<section><h2>Wi-Fi setup</h2><p>Choose your 2.4 GHz home network.</p>"
    "<label for=\"ssid\">Network</label><select id=\"ssid\"></select>"
    "<button id=\"scan\" type=\"button\">Refresh networks</button>"
    "<label for=\"password\">Wi-Fi password</label><input id=\"password\" type=\"password\" "
    "autocomplete=\"current-password\" required>"
    "<button id=\"save\" type=\"button\">Save and connect</button></section>"
    "<p id=\"message\" role=\"status\"></p>"
    "<script>"
    "const ssid=document.querySelector('#ssid'),msg=document.querySelector('#message');"
    "const volume=document.querySelector('#volume');"
    "async function scan(){msg.textContent='Scanning...';try{const r=await fetch('/api/wifi/scan');"
    "if(!r.ok)throw Error('Network scan failed');const a=await r.json();ssid.replaceChildren();"
    "for(const n of a.networks){const o=document.createElement('option');o.value=n.ssid;"
    "o.textContent=n.ssid+' ('+n.rssi+' dBm)';ssid.append(o)}msg.textContent=a.networks.length?'':'No networks found';"
    "}catch(e){msg.textContent=e.message}}"
    "async function save(){msg.textContent='Connecting...';try{const r=await fetch('/api/wifi',{method:'POST',"
    "headers:{'Content-Type':'application/json'},body:JSON.stringify({ssid:ssid.value,"
    "password:document.querySelector('#password').value})});const d=await r.json();"
    "if(!r.ok)throw Error(d.error||'Could not save Wi-Fi settings');"
    "msg.textContent='Settings saved. Rejoin your home Wi-Fi after the instrument connects.';"
    "}catch(e){msg.textContent=e.message}}scan();"
    "function addButton(label,onClick){const b=document.createElement('button');b.type='button';"
    "b.textContent=label;b.onclick=onClick;return b}"
    "async function command(path,body){try{const options={method:'POST'};"
    "if(body){options.headers={'Content-Type':'application/json'};options.body=JSON.stringify(body)}"
    "const r=await fetch(path,options),d=await r.json();if(!r.ok)throw Error(d.error||'Command failed');"
    "msg.textContent=d.message||'Command accepted';await refreshStatus()}catch(e){msg.textContent=e.message}}"
    "async function play(name){await command('/api/play',{file:name})}"
    "async function loadSongs(){try{const r=await fetch('/api/songs'),d=await r.json();"
    "if(!r.ok)throw Error(d.error||'Could not load SD card files');const list=document.querySelector('#songs');"
    "list.replaceChildren();for(const song of d.songs){const li=document.createElement('li');"
    "li.append(document.createTextNode(song.name+' ('+song.size+' bytes) '));"
    "li.append(addButton('Play',()=>play(song.name)));list.append(li)}"
    "if(!d.songs.length){const li=document.createElement('li');li.textContent='No MIDI files found';list.append(li)}"
    "}catch(e){msg.textContent=e.message}}"
    "async function refreshStatus(){try{const r=await fetch('/api/status'),s=await r.json();"
    "if(!r.ok)throw Error(s.error||'Status unavailable');"
    "document.querySelector('#network').textContent=s.state==='connected'?"
    "'Connected to '+s.ssid+' at '+s.ip+' ('+s.rssi+' dBm)':s.state;"
    "const h=s.hardware;document.querySelector('#hardware').textContent='DRV chain: '+h.driverChain+"
    "'; nFAULT: '+(h.faultPin===null?'unknown':h.faultPin===1?'clear':'asserted')+'; SD card: '+h.sdCard;"
    "const drivers=document.querySelector('#drivers');drivers.replaceChildren();"
    "for(const d of h.drivers){const li=document.createElement('li');"
    "li.textContent='Driver '+(d.index+1)+': '+(d.present?'present':'not responding')+"
    "' (status 0x'+d.status.toString(16).padStart(2,'0')+', report 0x'+"
    "d.report.toString(16).padStart(2,'0')+')';drivers.append(li)}"
    "const p=s.playback;document.querySelector('#playback').textContent=p.state+"
    "(p.file?' - '+p.file:'')+(p.error?': '+p.error:'');"
    "volume.disabled=!p.volumeAvailable;"
    "if(p.volumeAvailable&&document.activeElement!==volume){volume.value=p.volumePercent;"
    "document.querySelector('#volume-value').textContent=p.volumePercent+'%';"
    "document.querySelector('#pwm-value').textContent=p.pwmPercent;}"
    "document.querySelector('#volume-save-status').textContent=!p.volumeAvailable?'Volume unavailable':"
    "p.volumeSaveError?'Volume save failed: '+p.volumeSaveError:"
    "p.volumeSavePending?'Will save when playback stops':'';"
    "document.querySelector('#pause').disabled=p.state!=='playing';"
    "document.querySelector('#resume').disabled=p.state!=='paused';"
    "document.querySelector('#next').disabled=!p.ready||h.sdCard!=='mounted';"
    "document.querySelector('#stop').disabled=p.state!=='playing'&&p.state!=='paused'&&p.state!=='stopping';"
    "if(s.state==='failed')msg.textContent='Could not join that network. Check the Wi-Fi password and try again.';"
    "}catch(e){document.querySelector('#network').textContent='Status unavailable: '+e.message}}"
    "document.querySelector('#scan').onclick=scan;document.querySelector('#save').onclick=save;"
    "document.querySelector('#refresh-songs').onclick=loadSongs;"
    "document.querySelector('#pause').onclick=()=>command('/api/pause');"
    "document.querySelector('#resume').onclick=()=>command('/api/resume');"
    "document.querySelector('#next').onclick=()=>command('/api/next');"
    "document.querySelector('#stop').onclick=()=>command('/api/stop');"
    "volume.addEventListener('input',()=>{const v=Number(volume.value);"
    "document.querySelector('#volume-value').textContent=v+'%';"
    "document.querySelector('#pwm-value').textContent=Math.round(30+v*0.70)});"
    "volume.addEventListener('change',()=>command('/api/volume',{value:Number(volume.value)}));"
    "loadSongs();refreshStatus();setInterval(refreshStatus,2000);"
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

    device_status_snapshot_t device;
    device_status_get(&device);
    cJSON *hardware = cJSON_AddObjectToObject(root, "hardware");
    const char *driver_chain = !device.driver_initialized ? "initializing" :
                               !device.driver_status_valid ? "unknown" :
                               device.driver_chain_verified ? "verified" : "fault";
    if (hardware == NULL ||
        cJSON_AddStringToObject(hardware, "driverChain", driver_chain) == NULL ||
        cJSON_AddStringToObject(hardware, "sdCard",
                                device.sd_mounted ? "mounted" : "unavailable") == NULL ||
        cJSON_AddBoolToObject(hardware, "sdMounted", device.sd_mounted) == NULL) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }
    if (device.fault_pin_valid) {
        if (cJSON_AddNumberToObject(hardware, "faultPin", device.fault_pin_level) == NULL) {
            cJSON_Delete(root);
            return ESP_ERR_NO_MEM;
        }
    } else if (cJSON_AddNullToObject(hardware, "faultPin") == NULL) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }

    cJSON *drivers = cJSON_AddArrayToObject(hardware, "drivers");
    if (drivers == NULL) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }
    for (uint8_t i = 0; i < device.driver_count; i++) {
        cJSON *driver = cJSON_CreateObject();
        if (driver == NULL ||
            cJSON_AddNumberToObject(driver, "index", i) == NULL ||
            cJSON_AddNumberToObject(driver, "status", device.driver_status[i]) == NULL ||
            cJSON_AddNumberToObject(driver, "report", device.driver_report[i]) == NULL ||
            cJSON_AddBoolToObject(driver, "present",
                                  (device.driver_status[i] & 0xC0) == 0xC0) == NULL ||
            !cJSON_AddItemToArray(drivers, driver)) {
            cJSON_Delete(driver);
            cJSON_Delete(root);
            return ESP_ERR_NO_MEM;
        }
    }

    playback_status_t playback;
    playback_controller_get_status(&playback);
    const char *playback_state = playback.state == PLAYBACK_STATE_IDLE ? "idle" :
                                 playback.state == PLAYBACK_STATE_STARTING ? "starting" :
                                 playback.state == PLAYBACK_STATE_PLAYING ? "playing" :
                                 playback.state == PLAYBACK_STATE_PAUSED ? "paused" :
                                 playback.state == PLAYBACK_STATE_STOPPING ? "stopping" :
                                 playback.state == PLAYBACK_STATE_STOPPED ? "stopped" :
                                 playback.state == PLAYBACK_STATE_ERROR ? "error" : "unavailable";
    cJSON *playback_json = cJSON_AddObjectToObject(root, "playback");
    if (playback_json == NULL ||
        cJSON_AddStringToObject(playback_json, "state", playback_state) == NULL ||
        cJSON_AddStringToObject(playback_json, "file", playback.file) == NULL ||
        cJSON_AddStringToObject(playback_json, "error",
                                playback.last_error == ESP_OK ? "" :
                                esp_err_to_name(playback.last_error)) == NULL ||
        cJSON_AddBoolToObject(playback_json, "ready", playback.ready) == NULL) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }
    if (cJSON_AddBoolToObject(playback_json, "volumeAvailable",
                              playback.volume_available) == NULL ||
        cJSON_AddBoolToObject(playback_json, "volumeSavePending",
                              playback.volume_save_pending) == NULL ||
        cJSON_AddStringToObject(playback_json, "volumeSaveError",
                                playback.volume_save_error == ESP_OK ? "" :
                                esp_err_to_name(playback.volume_save_error)) == NULL) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }
    if (playback.volume_available) {
        if (cJSON_AddNumberToObject(playback_json, "volumePercent",
                                    playback.volume_percent) == NULL ||
            cJSON_AddNumberToObject(playback_json, "pwmPercent",
                                    playback.pwm_percent) == NULL) {
            cJSON_Delete(root);
            return ESP_ERR_NO_MEM;
        }
    } else if (cJSON_AddNullToObject(playback_json, "volumePercent") == NULL ||
               cJSON_AddNullToObject(playback_json, "pwmPercent") == NULL) {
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

static esp_err_t songs_get_handler(httpd_req_t *req)
{
    midi_io_file_t *files = NULL;
    size_t count = 0;
    esp_err_t err = midi_io_list_midi_files(&files, &count);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not list SD card MIDI files: %s", esp_err_to_name(err));
        return send_json_error(req,
                               err == ESP_ERR_INVALID_STATE ? "503 Service Unavailable" :
                               "500 Internal Server Error",
                               err == ESP_ERR_INVALID_STATE ? "SD card is not mounted" :
                               "Could not list SD card files");
    }

    cJSON *root = cJSON_CreateObject();
    cJSON *songs = root == NULL ? NULL : cJSON_AddArrayToObject(root, "songs");
    if (songs == NULL) {
        cJSON_Delete(root);
        free(files);
        return ESP_ERR_NO_MEM;
    }
    for (size_t i = 0; i < count; i++) {
        cJSON *song = cJSON_CreateObject();
        if (song == NULL ||
            cJSON_AddStringToObject(song, "name", files[i].name) == NULL ||
            cJSON_AddNumberToObject(song, "size", (double)files[i].size) == NULL ||
            !cJSON_AddItemToArray(songs, song)) {
            cJSON_Delete(song);
            cJSON_Delete(root);
            free(files);
            return ESP_ERR_NO_MEM;
        }
    }
    free(files);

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

static esp_err_t send_playback_result(httpd_req_t *req, esp_err_t err)
{
    if (err == ESP_ERR_INVALID_ARG) {
        return send_json_error(req, "400 Bad Request", "Invalid playback request");
    }
    if (err == ESP_ERR_NOT_FOUND) {
        return send_json_error(req, "404 Not Found", "MIDI file was not found");
    }
    if (err == ESP_ERR_INVALID_STATE) {
        return send_json_error(req, "409 Conflict",
                               "Playback is unavailable; check hardware and SD card status");
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Playback command failed: %s", esp_err_to_name(err));
        return send_json_error(req, "500 Internal Server Error", "Playback command failed");
    }

    httpd_resp_set_status(req, "202 Accepted");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"state\":\"accepted\"}");
}

static esp_err_t play_post_handler(httpd_req_t *req)
{
    if (req->content_len <= 0 || req->content_len > HTTP_MAX_CONTROL_REQUEST) {
        return send_json_error(req, "400 Bad Request", "Invalid request size");
    }

    char body[HTTP_MAX_CONTROL_REQUEST + 1];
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
    const cJSON *file = root == NULL ? NULL :
                        cJSON_GetObjectItemCaseSensitive(root, "file");
    if (!cJSON_IsString(file)) {
        cJSON_Delete(root);
        return send_json_error(req, "400 Bad Request", "A MIDI file name is required");
    }

    esp_err_t err = playback_controller_play(file->valuestring);
    cJSON_Delete(root);
    return send_playback_result(req, err);
}

static esp_err_t volume_post_handler(httpd_req_t *req)
{
    if (req->content_len <= 0 || req->content_len > HTTP_MAX_CONTROL_REQUEST) {
        return send_json_error(req, "400 Bad Request", "Invalid request size");
    }

    char body[HTTP_MAX_CONTROL_REQUEST + 1];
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
    const cJSON *value = root == NULL ? NULL :
                         cJSON_GetObjectItemCaseSensitive(root, "value");
    if (!cJSON_IsNumber(value) || value->valuedouble < 0 ||
        value->valuedouble > 100 || value->valuedouble != value->valueint) {
        cJSON_Delete(root);
        return send_json_error(req, "400 Bad Request",
                               "Volume must be an integer from 0 to 100");
    }

    esp_err_t err = playback_controller_set_volume((uint8_t)value->valueint);
    cJSON_Delete(root);
    if (err == ESP_ERR_INVALID_STATE) {
        return send_json_error(req, "409 Conflict", "Volume control is unavailable");
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not set volume: %s", esp_err_to_name(err));
        return send_json_error(req, "500 Internal Server Error", "Could not set volume");
    }

    httpd_resp_set_status(req, "202 Accepted");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"state\":\"accepted\"}");
}

static esp_err_t pause_post_handler(httpd_req_t *req)
{
    return send_playback_result(req, playback_controller_pause());
}

static esp_err_t resume_post_handler(httpd_req_t *req)
{
    return send_playback_result(req, playback_controller_resume());
}

static esp_err_t stop_post_handler(httpd_req_t *req)
{
    return send_playback_result(req, playback_controller_stop());
}

static esp_err_t next_post_handler(httpd_req_t *req)
{
    return send_playback_result(req, playback_controller_next());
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

static const httpd_uri_t s_songs_uri = {
    .uri = "/api/songs",
    .method = HTTP_GET,
    .handler = songs_get_handler,
};

static const httpd_uri_t s_play_uri = {
    .uri = "/api/play",
    .method = HTTP_POST,
    .handler = play_post_handler,
};

static const httpd_uri_t s_volume_uri = {
    .uri = "/api/volume",
    .method = HTTP_POST,
    .handler = volume_post_handler,
};

static const httpd_uri_t s_pause_uri = {
    .uri = "/api/pause",
    .method = HTTP_POST,
    .handler = pause_post_handler,
};

static const httpd_uri_t s_resume_uri = {
    .uri = "/api/resume",
    .method = HTTP_POST,
    .handler = resume_post_handler,
};

static const httpd_uri_t s_stop_uri = {
    .uri = "/api/stop",
    .method = HTTP_POST,
    .handler = stop_post_handler,
};

static const httpd_uri_t s_next_uri = {
    .uri = "/api/next",
    .method = HTTP_POST,
    .handler = next_post_handler,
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
    config.max_uri_handlers = 12;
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
        &s_songs_uri,
        &s_play_uri,
        &s_volume_uri,
        &s_pause_uri,
        &s_resume_uri,
        &s_stop_uri,
        &s_next_uri,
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
