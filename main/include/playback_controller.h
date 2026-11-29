#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "drv8912.h"
#include "esp_err.h"
#include "midi_io.h"

typedef enum {
    PLAYBACK_STATE_UNAVAILABLE,
    PLAYBACK_STATE_IDLE,
    PLAYBACK_STATE_STARTING,
    PLAYBACK_STATE_PLAYING,
    PLAYBACK_STATE_PAUSED,
    PLAYBACK_STATE_STOPPING,
    PLAYBACK_STATE_STOPPED,
    PLAYBACK_STATE_ERROR,
} playback_state_t;

typedef struct {
    playback_state_t state;
    char file[MIDI_IO_FILENAME_MAX + 1];
    esp_err_t last_error;
    bool ready;
    bool volume_available;
    uint8_t volume_percent;
    uint8_t pwm_percent;
    bool volume_save_pending;
    esp_err_t volume_save_error;
} playback_status_t;

esp_err_t playback_controller_init(drv8912_handle_t driver, bool driver_ready);
esp_err_t playback_controller_play(const char *filename);
esp_err_t playback_controller_pause(void);
esp_err_t playback_controller_resume(void);
esp_err_t playback_controller_stop(void);
esp_err_t playback_controller_next(void);
esp_err_t playback_controller_set_volume(uint8_t volume_percent);
void playback_controller_get_status(playback_status_t *status);
