#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_log.h"

#include "device_status.h"
#include "midi_io.h"
#include "net_manager.h"
#include "playback_controller.h"

#define HTTP_MAX_WIFI_REQUEST 256
#define HTTP_MAX_CONTROL_REQUEST 320
#define HTTP_MAX_SONG_QUERY (MIDI_IO_FILENAME_MAX * 3 + 5)
#define HTTP_MAX_SONG_UPLOAD_SIZE (1024 * 1024)
#define SONG_UPLOAD_TEMP_PATH MOUNT_POINT "/WEBUPLD.TMP"

static const char *TAG = "setup_http";
static httpd_handle_t s_server;

static const char setup_page[] =
    "<!doctype html><html lang=\"en\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<meta charset=\"utf-8\"><title>Glockenspiel control</title>"
    "<style>body{font:16px system-ui;max-width:42rem;margin:2rem auto;padding:0 1rem;background:#f7f7f7;color:#222}"
    "section{background:white;border:1px solid #ddd;border-radius:.5rem;padding:1rem;margin:1rem 0}"
    "label,input,select,button{display:block;width:100%;margin:.6rem 0;padding:.65rem;box-sizing:border-box}"
    "button{cursor:pointer}ul{padding-left:1.2rem}li{margin:.5rem 0}.section-message{min-height:1.5em}"
    "summary{cursor:pointer;font-size:1.25rem;font-weight:600;margin:0 0 .75rem}"
    ".song-list{max-height:16rem;overflow-y:auto;overflow-x:hidden;border:1px solid #ddd;"
    "border-radius:.35rem;padding:.25rem .5rem;list-style:none}"
    ".song-row{display:flex;align-items:center;gap:.5rem;margin:.25rem 0}"
    ".song-play{flex:1;min-width:0;width:auto;margin:0;text-align:left;overflow-wrap:anywhere}"
    ".song-size{font-size:.8rem;color:#666;white-space:nowrap}"
    ".delete-song{width:auto;margin:0;white-space:nowrap}</style>"
    "<h1>Glockenspiel control</h1>"
    "<section><details open><summary>SD card library</summary>"
    "<button id=\"refresh-songs\" type=\"button\">Refresh files</button>"
    "<label for=\"song-files\">Upload MIDI files (.mid or .midi, up to 1 MiB each)</label>"
    "<input id=\"song-files\" type=\"file\" accept=\".mid,.midi\" multiple>"
    "<button id=\"upload-songs\" type=\"button\">Upload selected files</button>"
    "<ul id=\"songs\" class=\"song-list\"></ul>"
    "<p id=\"library-message\" class=\"section-message\" role=\"status\"></p></details></section>"
    "<section><details open><summary>Global volume</summary><label for=\"volume\">Volume: "
    "<output id=\"volume-value\">--</output></label>"
    "<input id=\"volume\" type=\"range\" min=\"0\" max=\"100\" step=\"1\" "
    "aria-label=\"Global volume\">"
    "<p>Output PWM: <span id=\"pwm-value\">--</span>% (mapped to 30–100%).</p>"
    "<p id=\"volume-save-status\"></p>"
    "<p id=\"volume-message\" class=\"section-message\" role=\"status\"></p>"
    "</details></section>"
    "<section><details open><summary>Playback controls</summary>"
    "<p id=\"playback\">Not ready</p>"
    "<button id=\"pause\" type=\"button\">Pause</button><button id=\"resume\" type=\"button\">Resume</button>"
    "<button id=\"next\" type=\"button\">Skip to next file</button>"
    "<button id=\"stop\" type=\"button\">Stop</button>"
    "<p id=\"playback-message\" class=\"section-message\" role=\"status\"></p></details></section>"
    "<section><details open><summary>Wi-Fi setup</summary><p>Choose your 2.4 GHz home network.</p>"
    "<label for=\"ssid\">Network</label><select id=\"ssid\"></select>"
    "<button id=\"scan\" type=\"button\">Refresh networks</button>"
    "<label for=\"password\">Wi-Fi password</label><input id=\"password\" type=\"password\" "
    "autocomplete=\"current-password\" required>"
    "<button id=\"save\" type=\"button\">Save and connect</button>"
    "<p id=\"wifi-message\" class=\"section-message\" role=\"status\"></p></details></section>"
    "<section><details open><summary>Network</summary><p id=\"network\">Loading...</p></details></section>"
    "<section><details open><summary>Hardware</summary>"
    "<p id=\"hardware\">Loading...</p><ul id=\"drivers\"></ul></details></section>"
    "<script>"
    "const ssid=document.querySelector('#ssid');"
    "const libraryMessage=document.querySelector('#library-message');"
    "const volumeMessage=document.querySelector('#volume-message');"
    "const playbackMessage=document.querySelector('#playback-message');"
    "const wifiMessage=document.querySelector('#wifi-message');"
    "const volume=document.querySelector('#volume');"
    "let playbackIsActive=false;"
    "async function scan(){wifiMessage.textContent='Scanning...';try{const r=await fetch('/api/wifi/scan');"
    "if(!r.ok)throw Error('Network scan failed');const a=await r.json();ssid.replaceChildren();"
    "for(const n of a.networks){const o=document.createElement('option');o.value=n.ssid;"
    "o.textContent=n.ssid+' ('+n.rssi+' dBm)';ssid.append(o)}wifiMessage.textContent=a.networks.length?'':'No networks found';"
    "}catch(e){wifiMessage.textContent=e.message}}"
    "async function save(){wifiMessage.textContent='Connecting...';try{const r=await fetch('/api/wifi',{method:'POST',"
    "headers:{'Content-Type':'application/json'},body:JSON.stringify({ssid:ssid.value,"
    "password:document.querySelector('#password').value})});const d=await r.json();"
    "if(!r.ok)throw Error(d.error||'Could not save Wi-Fi settings');"
    "wifiMessage.textContent='Settings saved. Rejoin your home Wi-Fi after the instrument connects.';"
    "}catch(e){wifiMessage.textContent=e.message}}scan();"
    "function addButton(label,onClick){const b=document.createElement('button');b.type='button';"
    "b.textContent=label;b.onclick=onClick;return b}"
    "async function command(path,body,target=playbackMessage){try{const options={method:'POST'};"
    "if(body){options.headers={'Content-Type':'application/json'};options.body=JSON.stringify(body)}"
    "const r=await fetch(path,options),d=await r.json();if(!r.ok)throw Error(d.error||'Command failed');"
    "target.textContent=d.message||'Command accepted';await refreshStatus()}catch(e){target.textContent=e.message}}"
    "async function play(name){await command('/api/play',{file:name})}"
    "async function deleteSong(name){if(!confirm('Delete '+name+'? This cannot be undone.'))return;"
    "libraryMessage.textContent='Deleting '+name+'...';try{const r=await fetch('/api/songs?name='+"
    "encodeURIComponent(name),{method:'DELETE'}),d=await r.json();"
    "if(!r.ok)throw Error(d.error||'Could not delete '+name);libraryMessage.textContent='Deleted '+name;"
    "await loadSongs()}catch(e){libraryMessage.textContent=e.message}}"
    "async function uploadSongs(){const picker=document.querySelector('#song-files');"
    "const files=Array.from(picker.files);if(!files.length){libraryMessage.textContent='Select MIDI files to upload.';return}"
    "let uploaded=0;try{for(const file of files){libraryMessage.textContent='Uploading '+file.name+' ('+"
    "(uploaded+1)+'/'+files.length+')...';const r=await fetch('/api/songs?name='+"
    "encodeURIComponent(file.name),{method:'PUT',headers:{'Content-Type':'application/octet-stream'},body:file});"
    "const d=await r.json();if(!r.ok)throw Error(file.name+': '+(d.error||'Upload failed'));uploaded++}"
    "picker.value='';libraryMessage.textContent='Uploaded '+uploaded+' file'+(uploaded===1?'':'s')+'.'}"
    "catch(e){libraryMessage.textContent=(uploaded?'Uploaded '+uploaded+' of '+files.length+'. ':'')+e.message}"
    "finally{await loadSongs()}}"
    "async function loadSongs(){try{const r=await fetch('/api/songs'),d=await r.json();"
    "if(!r.ok)throw Error(d.error||'Could not load SD card files');const list=document.querySelector('#songs');"
    "list.replaceChildren();for(const song of d.songs){const li=document.createElement('li');"
    "li.className='song-row';const playButton=addButton(song.name,()=>play(song.name));"
    "playButton.className='song-play';playButton.setAttribute('aria-label','Play '+song.name);"
    "li.append(playButton);const size=document.createElement('span');size.className='song-size';"
    "size.textContent=song.size+' bytes';li.append(size);"
    "const removeButton=addButton('Delete',()=>deleteSong(song.name));"
    "removeButton.className='delete-song';removeButton.disabled=playbackIsActive;"
    "li.append(removeButton);list.append(li)}"
    "if(!d.songs.length){const li=document.createElement('li');li.textContent='No MIDI files found';list.append(li)}"
    "}catch(e){libraryMessage.textContent=e.message}}"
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
    "playbackIsActive=p.state==='starting'||p.state==='playing'||p.state==='paused'||p.state==='stopping';"
    "for(const button of document.querySelectorAll('.delete-song'))button.disabled=playbackIsActive;"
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
    "if(s.state==='failed')wifiMessage.textContent='Could not join that network. Check the Wi-Fi password and try again.';"
    "}catch(e){document.querySelector('#network').textContent='Status unavailable: '+e.message}}"
    "document.querySelector('#scan').onclick=scan;document.querySelector('#save').onclick=save;"
    "document.querySelector('#refresh-songs').onclick=loadSongs;"
    "document.querySelector('#upload-songs').onclick=uploadSongs;"
    "document.querySelector('#pause').onclick=()=>command('/api/pause');"
    "document.querySelector('#resume').onclick=()=>command('/api/resume');"
    "document.querySelector('#next').onclick=()=>command('/api/next');"
    "document.querySelector('#stop').onclick=()=>command('/api/stop');"
    "volume.addEventListener('input',()=>{const v=Number(volume.value);"
    "document.querySelector('#volume-value').textContent=v+'%';"
    "document.querySelector('#pwm-value').textContent=Math.round(30+v*0.70)});"
    "volume.addEventListener('change',()=>command('/api/volume',{value:Number(volume.value)},volumeMessage));"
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

static bool is_valid_song_filename(const char *filename)
{
    size_t length = strnlen(filename, MIDI_IO_FILENAME_MAX + 1);
    if (length == 0 || length > MIDI_IO_FILENAME_MAX || filename[0] == '.' ||
        filename[length - 1] == ' ' || filename[length - 1] == '.') {
        return false;
    }

    const char *extension = strrchr(filename, '.');
    if (extension == NULL ||
        (strcasecmp(extension, ".mid") != 0 && strcasecmp(extension, ".midi") != 0)) {
        return false;
    }

    for (size_t i = 0; i < length; i++) {
        unsigned char character = (unsigned char)filename[i];
        if (character < 0x20 || character > 0x7e ||
            strchr("/\\:\"*<>?|", character) != NULL) {
            return false;
        }
    }
    return true;
}

static int hex_digit_value(char digit)
{
    if (digit >= '0' && digit <= '9') {
        return digit - '0';
    }
    if (digit >= 'a' && digit <= 'f') {
        return digit - 'a' + 10;
    }
    if (digit >= 'A' && digit <= 'F') {
        return digit - 'A' + 10;
    }
    return -1;
}

static esp_err_t get_song_filename(httpd_req_t *req,
                                   char filename[MIDI_IO_FILENAME_MAX + 1])
{
    size_t query_length = httpd_req_get_url_query_len(req);
    if (query_length == 0 || query_length > HTTP_MAX_SONG_QUERY) {
        return ESP_ERR_INVALID_ARG;
    }

    char query[HTTP_MAX_SONG_QUERY + 1];
    esp_err_t err = httpd_req_get_url_query_str(req, query, sizeof(query));
    if (err != ESP_OK) {
        return ESP_ERR_INVALID_ARG;
    }

    char encoded_name[HTTP_MAX_SONG_QUERY + 1];
    err = httpd_query_key_value(query, "name", encoded_name, sizeof(encoded_name));
    if (err != ESP_OK) {
        return ESP_ERR_INVALID_ARG;
    }

    size_t output_length = 0;
    for (size_t i = 0; encoded_name[i] != '\0'; i++) {
        unsigned char character = (unsigned char)encoded_name[i];
        if (character == '%') {
            int high = hex_digit_value(encoded_name[i + 1]);
            int low = encoded_name[i + 1] == '\0'
                          ? -1
                          : hex_digit_value(encoded_name[i + 2]);
            if (high < 0 || low < 0) {
                return ESP_ERR_INVALID_ARG;
            }
            character = (unsigned char)((high << 4) | low);
            i += 2;
        } else if (character == '+') {
            character = ' ';
        }

        if (character == '\0' || output_length >= MIDI_IO_FILENAME_MAX) {
            return ESP_ERR_INVALID_ARG;
        }
        filename[output_length++] = (char)character;
    }
    filename[output_length] = '\0';
    return is_valid_song_filename(filename) ? ESP_OK : ESP_ERR_INVALID_ARG;
}

static esp_err_t validate_midi_file(const char *path, size_t file_size)
{
    uint8_t header[14];
    if (file_size < sizeof(header)) {
        return ESP_ERR_INVALID_ARG;
    }

    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        ESP_LOGE(TAG, "Could not reopen temporary MIDI upload: errno %d", errno);
        return ESP_FAIL;
    }
    size_t bytes_read = fread(header, 1, sizeof(header), file);
    if (bytes_read != sizeof(header)) {
        bool read_error = ferror(file);
        fclose(file);
        if (read_error) {
            ESP_LOGE(TAG, "Could not read temporary MIDI upload: errno %d", errno);
            return ESP_FAIL;
        }
        return ESP_ERR_INVALID_ARG;
    }
    if (memcmp(header, "MThd", 4) != 0) {
        fclose(file);
        return ESP_ERR_INVALID_ARG;
    }

    uint32_t header_length = ((uint32_t)header[4] << 24) |
                             ((uint32_t)header[5] << 16) |
                             ((uint32_t)header[6] << 8) | header[7];
    uint16_t format = ((uint16_t)header[8] << 8) | header[9];
    uint16_t track_count = ((uint16_t)header[10] << 8) | header[11];
    bool valid = header_length >= 6 &&
                 (uint64_t)header_length + 8 <= file_size &&
                 format <= 2 && track_count > 0 &&
                 (format != 0 || track_count == 1);

    uint64_t position = (uint64_t)header_length + 8;
    esp_err_t err = valid ? ESP_OK : ESP_ERR_INVALID_ARG;
    for (uint16_t track = 0; err == ESP_OK && track < track_count; track++) {
        uint8_t chunk_header[8];
        if (position + sizeof(chunk_header) > file_size) {
            err = ESP_ERR_INVALID_ARG;
            break;
        }
        if (fseek(file, (long)position, SEEK_SET) != 0) {
            ESP_LOGE(TAG, "Could not seek in temporary MIDI upload: errno %d", errno);
            err = ESP_FAIL;
            break;
        }
        if (fread(chunk_header, 1, sizeof(chunk_header), file) != sizeof(chunk_header)) {
            err = ferror(file) ? ESP_FAIL : ESP_ERR_INVALID_ARG;
            if (err == ESP_FAIL) {
                ESP_LOGE(TAG, "Could not read MIDI track header: errno %d", errno);
            }
            break;
        }
        if (memcmp(chunk_header, "MTrk", 4) != 0) {
            err = ESP_ERR_INVALID_ARG;
            break;
        }

        uint32_t chunk_length = ((uint32_t)chunk_header[4] << 24) |
                                ((uint32_t)chunk_header[5] << 16) |
                                ((uint32_t)chunk_header[6] << 8) | chunk_header[7];
        position += sizeof(chunk_header) + (uint64_t)chunk_length;
        if (position > file_size) {
            err = ESP_ERR_INVALID_ARG;
        }
    }

    if (fclose(file) != 0) {
        ESP_LOGE(TAG, "Could not close temporary MIDI upload: errno %d", errno);
        return ESP_FAIL;
    }
    return err;
}

static void discard_temporary_upload(void)
{
    if (remove(SONG_UPLOAD_TEMP_PATH) != 0 && errno != ENOENT) {
        ESP_LOGW(TAG, "Could not remove incomplete upload: errno %d", errno);
    }
}

static esp_err_t upload_song_handler(httpd_req_t *req)
{
    if (!midi_io_is_mounted()) {
        return send_json_error(req, "503 Service Unavailable", "SD card is not mounted");
    }

    char filename[MIDI_IO_FILENAME_MAX + 1];
    if (get_song_filename(req, filename) != ESP_OK) {
        return send_json_error(req, "400 Bad Request", "Invalid MIDI filename");
    }
    if (req->content_len == 0) {
        return send_json_error(req, "400 Bad Request", "Upload is empty");
    }
    if (req->content_len > HTTP_MAX_SONG_UPLOAD_SIZE) {
        return send_json_error(req, "413 Content Too Large", "MIDI files must be 1 MiB or smaller");
    }

    char destination[sizeof(MOUNT_POINT) + MIDI_IO_FILENAME_MAX + 2];
    int path_length = snprintf(destination, sizeof(destination), "%s/%s",
                               MOUNT_POINT, filename);
    if (path_length < 0 || (size_t)path_length >= sizeof(destination)) {
        return send_json_error(req, "400 Bad Request", "Invalid MIDI filename");
    }

    struct stat destination_stat;
    if (stat(destination, &destination_stat) == 0) {
        return send_json_error(req, "409 Conflict", "A file with that name already exists");
    }
    if (errno != ENOENT) {
        ESP_LOGE(TAG, "Could not check upload destination: errno %d", errno);
        return send_json_error(req, "500 Internal Server Error", "Could not check SD card file");
    }

    FILE *file = fopen(SONG_UPLOAD_TEMP_PATH, "wb");
    if (file == NULL) {
        ESP_LOGE(TAG, "Could not create temporary upload file: errno %d", errno);
        return send_json_error(req, "500 Internal Server Error", "Could not write to SD card");
    }

    uint8_t buffer[1024];
    size_t received = 0;
    bool write_failed = false;
    while (received < req->content_len) {
        size_t remaining = req->content_len - received;
        size_t chunk_size = remaining < sizeof(buffer) ? remaining : sizeof(buffer);
        int result = httpd_req_recv(req, (char *)buffer, chunk_size);
        if (result == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (result <= 0) {
            if (fclose(file) != 0) {
                ESP_LOGW(TAG, "Could not close interrupted upload: errno %d", errno);
            }
            discard_temporary_upload();
            return ESP_FAIL;
        }
        if (!write_failed &&
            fwrite(buffer, 1, (size_t)result, file) != (size_t)result) {
            write_failed = true;
        }
        received += (size_t)result;
    }

    if (fclose(file) != 0) {
        write_failed = true;
    }
    if (write_failed) {
        ESP_LOGE(TAG, "Could not write uploaded MIDI file: errno %d", errno);
        discard_temporary_upload();
        return send_json_error(req, "500 Internal Server Error", "Could not write to SD card");
    }
    esp_err_t validation_err = validate_midi_file(SONG_UPLOAD_TEMP_PATH, received);
    if (validation_err == ESP_ERR_INVALID_ARG) {
        discard_temporary_upload();
        return send_json_error(req, "400 Bad Request", "File is not a valid Standard MIDI file");
    }
    if (validation_err != ESP_OK) {
        discard_temporary_upload();
        return send_json_error(req, "500 Internal Server Error", "Could not validate uploaded MIDI file");
    }
    if (rename(SONG_UPLOAD_TEMP_PATH, destination) != 0) {
        int rename_error = errno;
        ESP_LOGE(TAG, "Could not move uploaded file into library: errno %d", errno);
        discard_temporary_upload();
        if (rename_error == EEXIST) {
            return send_json_error(req, "409 Conflict", "A file with that name already exists");
        }
        return send_json_error(req, "500 Internal Server Error", "Could not add file to library");
    }

    httpd_resp_set_status(req, "201 Created");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"state\":\"uploaded\"}");
}

static esp_err_t delete_song_handler(httpd_req_t *req)
{
    if (!midi_io_is_mounted()) {
        return send_json_error(req, "503 Service Unavailable", "SD card is not mounted");
    }

    char filename[MIDI_IO_FILENAME_MAX + 1];
    if (get_song_filename(req, filename) != ESP_OK) {
        return send_json_error(req, "400 Bad Request", "Invalid MIDI filename");
    }

    playback_status_t playback;
    playback_controller_get_status(&playback);
    if (playback.state == PLAYBACK_STATE_STARTING ||
        playback.state == PLAYBACK_STATE_PLAYING ||
        playback.state == PLAYBACK_STATE_PAUSED ||
        playback.state == PLAYBACK_STATE_STOPPING) {
        return send_json_error(req, "409 Conflict", "Stop playback before deleting a song");
    }

    char path[sizeof(MOUNT_POINT) + MIDI_IO_FILENAME_MAX + 2];
    int path_length = snprintf(path, sizeof(path), "%s/%s", MOUNT_POINT, filename);
    if (path_length < 0 || (size_t)path_length >= sizeof(path)) {
        return send_json_error(req, "400 Bad Request", "Invalid MIDI filename");
    }

    struct stat file_stat;
    if (stat(path, &file_stat) != 0) {
        if (errno == ENOENT) {
            return send_json_error(req, "404 Not Found", "MIDI file was not found");
        }
        ESP_LOGE(TAG, "Could not inspect MIDI file before deletion: errno %d", errno);
        return send_json_error(req, "500 Internal Server Error", "Could not access SD card file");
    }
    if (!S_ISREG(file_stat.st_mode)) {
        return send_json_error(req, "400 Bad Request", "Only MIDI files can be deleted");
    }
    if (remove(path) != 0) {
        ESP_LOGE(TAG, "Could not delete MIDI file: errno %d", errno);
        return send_json_error(req, "500 Internal Server Error", "Could not delete MIDI file");
    }

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"state\":\"deleted\"}");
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

static const httpd_uri_t s_songs_upload_uri = {
    .uri = "/api/songs",
    .method = HTTP_PUT,
    .handler = upload_song_handler,
};

static const httpd_uri_t s_songs_delete_uri = {
    .uri = "/api/songs",
    .method = HTTP_DELETE,
    .handler = delete_song_handler,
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
    config.max_uri_handlers = 14;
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
        &s_songs_upload_uri,
        &s_songs_delete_uri,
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
