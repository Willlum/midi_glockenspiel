#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "midi_parser.h"
#include "midi_playback.h"
#include "playback_controller.h"
#include "solenoid.h"

#define PLAYBACK_TASK_STACK_SIZE 8192
#define PLAYBACK_TASK_PRIORITY 10

static const char *TAG = "playback";
static drv8912_handle_t s_driver;
static SemaphoreHandle_t s_status_mutex;
static TaskHandle_t s_task;
static playback_status_t s_status = {
    .state = PLAYBACK_STATE_UNAVAILABLE,
};
static char s_pending_file[MIDI_IO_FILENAME_MAX + 1];
static bool s_pending;
static bool s_stop_requested;
static bool s_volume_save_pending;
static bool s_initialized;
static portMUX_TYPE s_init_lock = portMUX_INITIALIZER_UNLOCKED;

static bool is_initialized(void)
{
    portENTER_CRITICAL(&s_init_lock);
    bool initialized = s_initialized;
    portEXIT_CRITICAL(&s_init_lock);
    return initialized;
}

static esp_err_t verify_file_in_library(const char *filename)
{
    midi_io_file_t *files = NULL;
    size_t count = 0;
    esp_err_t err = midi_io_list_midi_files(&files, &count);
    if (err != ESP_OK) {
        return err;
    }

    bool found = false;
    for (size_t i = 0; i < count; i++) {
        if (strcmp(files[i].name, filename) == 0) {
            found = true;
            break;
        }
    }
    free(files);
    return found ? ESP_OK : ESP_ERR_NOT_FOUND;
}

static void playback_task(void *arg)
{
    (void)arg;
    char filename[MIDI_IO_FILENAME_MAX + 1];
    char path[sizeof(MOUNT_POINT) + MIDI_IO_FILENAME_MAX + 2];

    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        while (true) {
            xSemaphoreTake(s_status_mutex, portMAX_DELAY);
            if (!s_pending) {
                xSemaphoreGive(s_status_mutex);
                break;
            }

            memcpy(filename, s_pending_file, sizeof(filename));
            s_pending = false;
            s_stop_requested = false;
            midi_parser_control_reset();
            s_status.state = PLAYBACK_STATE_PLAYING;
            memcpy(s_status.file, filename, sizeof(filename));
            s_status.last_error = ESP_OK;
            xSemaphoreGive(s_status_mutex);

            int path_len = snprintf(path, sizeof(path), "%s/%s", MOUNT_POINT, filename);
            esp_err_t err = path_len < 0 || (size_t)path_len >= sizeof(path)
                                ? ESP_ERR_INVALID_SIZE
                                : midi_playback(path, s_driver, -1, -1);

            xSemaphoreTake(s_status_mutex, portMAX_DELAY);
            if (s_volume_save_pending) {
                esp_err_t save_err = solenoid_save_volume();
                s_status.volume_save_error = save_err;
                if (save_err == ESP_OK) {
                    s_volume_save_pending = false;
                } else {
                    ESP_LOGE(TAG, "Could not persist volume after playback: %s",
                             esp_err_to_name(save_err));
                }
            }
            bool has_pending = s_pending;
            if (!has_pending) {
                s_status.state = s_stop_requested || err == ESP_OK
                                     ? PLAYBACK_STATE_STOPPED
                                     : PLAYBACK_STATE_ERROR;
                s_status.last_error = s_stop_requested ? ESP_OK : err;
                s_stop_requested = false;
            }
            xSemaphoreGive(s_status_mutex);
            if (!has_pending) {
                break;
            }
        }
    }
}

esp_err_t playback_controller_init(drv8912_handle_t driver, bool driver_ready)
{
    if (is_initialized() || driver == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    s_status_mutex = xSemaphoreCreateMutex();
    if (s_status_mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = midi_parser_control_init();
    if (err != ESP_OK) {
        vSemaphoreDelete(s_status_mutex);
        s_status_mutex = NULL;
        return err;
    }

    s_driver = driver;
    s_status.ready = driver_ready;
    s_status.state = driver_ready ? PLAYBACK_STATE_IDLE : PLAYBACK_STATE_UNAVAILABLE;
    BaseType_t task_created = xTaskCreatePinnedToCore(playback_task, "midi_player",
                                                       PLAYBACK_TASK_STACK_SIZE, NULL,
                                                       PLAYBACK_TASK_PRIORITY, &s_task, 1);
    if (task_created != pdPASS) {
        s_task = NULL;
        s_driver = NULL;
        s_status.state = PLAYBACK_STATE_UNAVAILABLE;
        s_status.ready = false;
        vSemaphoreDelete(s_status_mutex);
        s_status_mutex = NULL;
        return ESP_ERR_NO_MEM;
    }

    portENTER_CRITICAL(&s_init_lock);
    s_initialized = true;
    portEXIT_CRITICAL(&s_init_lock);
    return ESP_OK;
}

esp_err_t playback_controller_play(const char *filename)
{
    size_t filename_len = filename == NULL
                              ? 0
                              : strnlen(filename, MIDI_IO_FILENAME_MAX + 1);
    if (filename_len == 0 || filename_len > MIDI_IO_FILENAME_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!is_initialized() || !midi_io_is_mounted()) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = verify_file_in_library(filename);
    if (err != ESP_OK) {
        return err;
    }

    xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    if (!s_status.ready) {
        xSemaphoreGive(s_status_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    memcpy(s_pending_file, filename, strlen(filename) + 1);
    s_pending = true;
    bool interrupt_playback = s_status.state == PLAYBACK_STATE_PLAYING ||
                              s_status.state == PLAYBACK_STATE_PAUSED ||
                              s_status.state == PLAYBACK_STATE_STOPPING;
    s_status.state = interrupt_playback ? PLAYBACK_STATE_STOPPING : PLAYBACK_STATE_STARTING;
    s_stop_requested = false;
    if (interrupt_playback) {
        esp_err_t err = midi_parser_stop();
        if (err != ESP_OK) {
            s_pending = false;
            xSemaphoreGive(s_status_mutex);
            return err;
        }
    }
    xTaskNotifyGive(s_task);
    xSemaphoreGive(s_status_mutex);
    return ESP_OK;
}

esp_err_t playback_controller_pause(void)
{
    if (!is_initialized()) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    if (s_status.state != PLAYBACK_STATE_PLAYING) {
        xSemaphoreGive(s_status_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = midi_parser_pause();
    if (err == ESP_OK) {
        s_status.state = PLAYBACK_STATE_PAUSED;
    }
    xSemaphoreGive(s_status_mutex);
    return err;
}

esp_err_t playback_controller_resume(void)
{
    if (!is_initialized()) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    if (s_status.state != PLAYBACK_STATE_PAUSED) {
        xSemaphoreGive(s_status_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = midi_parser_resume();
    if (err == ESP_OK) {
        s_status.state = PLAYBACK_STATE_PLAYING;
    }
    xSemaphoreGive(s_status_mutex);
    return err;
}

esp_err_t playback_controller_stop(void)
{
    if (!is_initialized()) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    s_pending = false;
    if (s_status.state == PLAYBACK_STATE_PLAYING ||
        s_status.state == PLAYBACK_STATE_PAUSED ||
        s_status.state == PLAYBACK_STATE_STOPPING) {
        s_status.state = PLAYBACK_STATE_STOPPING;
        s_stop_requested = true;
        esp_err_t err = midi_parser_stop();
        if (err != ESP_OK) {
            xSemaphoreGive(s_status_mutex);
            return err;
        }
    } else {
        s_status.state = PLAYBACK_STATE_STOPPED;
        s_stop_requested = false;
    }
    xTaskNotifyGive(s_task);
    xSemaphoreGive(s_status_mutex);
    return ESP_OK;
}

esp_err_t playback_controller_next(void)
{
    if (!is_initialized() || !midi_io_is_mounted()) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    bool ready = s_status.ready;
    xSemaphoreGive(s_status_mutex);
    if (!ready) {
        return ESP_ERR_INVALID_STATE;
    }

    midi_io_file_t *files = NULL;
    size_t count = 0;
    esp_err_t err = midi_io_list_midi_files(&files, &count);
    if (err != ESP_OK) {
        return err;
    }
    if (count == 0) {
        free(files);
        return ESP_ERR_NOT_FOUND;
    }

    char current_file[MIDI_IO_FILENAME_MAX + 1];
    xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    memcpy(current_file, s_status.file, sizeof(current_file));
    xSemaphoreGive(s_status_mutex);

    size_t next_index = 0;
    for (size_t i = 0; i < count; i++) {
        if (strcmp(files[i].name, current_file) == 0) {
            next_index = (i + 1) % count;
            break;
        }
    }
    char next_file[MIDI_IO_FILENAME_MAX + 1];
    memcpy(next_file, files[next_index].name,
           strlen(files[next_index].name) + 1);
    free(files);
    return playback_controller_play(next_file);
}

esp_err_t playback_controller_set_volume(uint8_t volume_percent)
{
    if (volume_percent > 100) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!is_initialized()) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    if (!s_status.ready) {
        xSemaphoreGive(s_status_mutex);
        return ESP_ERR_INVALID_STATE;
    }

    bool playback_active = s_status.state == PLAYBACK_STATE_STARTING ||
                           s_status.state == PLAYBACK_STATE_PLAYING ||
                           s_status.state == PLAYBACK_STATE_PAUSED ||
                           s_status.state == PLAYBACK_STATE_STOPPING;
    esp_err_t err = playback_active
                        ? solenoid_set_volume_percent_runtime(volume_percent)
                        : solenoid_set_volume_percent(volume_percent);
    if (err == ESP_OK) {
        s_volume_save_pending = playback_active;
        s_status.volume_save_error = ESP_OK;
    } else if (!playback_active) {
        s_status.volume_save_error = err;
    }
    xSemaphoreGive(s_status_mutex);
    return err;
}

void playback_controller_get_status(playback_status_t *status)
{
    if (status == NULL) {
        return;
    }
    if (!is_initialized()) {
        *status = (playback_status_t) {
            .state = PLAYBACK_STATE_UNAVAILABLE,
            .ready = false,
        };
        return;
    }

    xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    *status = s_status;
    status->volume_save_pending = s_volume_save_pending;
    status->volume_available =
        solenoid_get_volume_percent(&status->volume_percent) == ESP_OK;
    if (status->volume_available) {
        status->volume_available =
            solenoid_get_pwm_percent(&status->pwm_percent) == ESP_OK;
    }
    xSemaphoreGive(s_status_mutex);
}
