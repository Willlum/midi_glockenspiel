#pragma once

#include <stdint.h>
#include "drv8912.h"
#include "esp_err.h"

#define MAX_SOLENOIDS 8
#define SOLENOID_PULSE_MS 20
#define MIDI_BASE_NOTE 60  // C4

/**
 * @brief Initialize the timers and GPIOs for the solenoids
 * * @param targetPins Array of GPIO numbers
 * * @param enablePin Switch to enbale/disable hardware
 * @return esp_err_t 
 */
esp_err_t solenoid_init(const uint8_t* targetPins, const uint8_t enablePin);
esp_err_t solenoid_init_drv(drv8912_handle_t driver);

/**
 * @brief Set and persist logical volume (0-100), mapped to 30-100% PWM.
 * @return ESP_ERR_INVALID_STATE until solenoid_init_drv has completed.
 */
esp_err_t solenoid_set_volume_percent(uint8_t volume_percent);

/**
 * @brief Change logical volume without writing flash.
 */
esp_err_t solenoid_set_volume_percent_runtime(uint8_t volume_percent);

/**
 * @brief Persist the current logical volume.
 */
esp_err_t solenoid_save_volume(void);

/**
 * @brief Read the current logical volume (0-100).
 * @return ESP_ERR_INVALID_STATE until solenoid_init_drv has completed.
 */
esp_err_t solenoid_get_volume_percent(uint8_t *volume_percent);

/**
 * @brief Read the PWM percentage currently selected by logical volume.
 */
esp_err_t solenoid_get_pwm_percent(uint8_t *pwm_percent);

/**
 * @brief Trigger a solenoid strike based on a MIDI note
 * * @param midi_note The MIDI note number (0-127)
 * * @param velocity MIDI velocity; nonzero values use the configured system volume
 */
esp_err_t solenoid_strike(uint8_t midiNote, uint8_t velocity);

void solenoid_stop(void);

void solenoid_test(void);