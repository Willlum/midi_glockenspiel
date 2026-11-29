#include <string.h>

#include "freertos/FreeRTOS.h"

#include "device_status.h"

static portMUX_TYPE s_status_lock = portMUX_INITIALIZER_UNLOCKED;
static device_status_snapshot_t s_status;

void device_status_set_driver(bool initialized, bool status_valid,
                              bool chain_verified, uint8_t driver_count,
                              const uint8_t *driver_status,
                              const uint8_t *driver_report)
{
    if (driver_count > DEVICE_STATUS_MAX_DRIVERS) {
        driver_count = DEVICE_STATUS_MAX_DRIVERS;
    }

    portENTER_CRITICAL(&s_status_lock);
    s_status.driver_initialized = initialized;
    s_status.driver_status_valid = status_valid;
    s_status.driver_chain_verified = chain_verified;
    s_status.driver_count = driver_count;
    memset(s_status.driver_status, 0, sizeof(s_status.driver_status));
    memset(s_status.driver_report, 0, sizeof(s_status.driver_report));
    if (driver_status != NULL) {
        memcpy(s_status.driver_status, driver_status, driver_count);
    }
    if (driver_report != NULL) {
        memcpy(s_status.driver_report, driver_report, driver_count);
    }
    portEXIT_CRITICAL(&s_status_lock);
}

void device_status_set_fault_pin(bool valid, int level)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.fault_pin_valid = valid;
    s_status.fault_pin_level = level;
    portEXIT_CRITICAL(&s_status_lock);
}

void device_status_set_sd_mounted(bool mounted)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.sd_mounted = mounted;
    portEXIT_CRITICAL(&s_status_lock);
}

void device_status_get(device_status_snapshot_t *snapshot)
{
    if (snapshot == NULL) {
        return;
    }

    portENTER_CRITICAL(&s_status_lock);
    *snapshot = s_status;
    portEXIT_CRITICAL(&s_status_lock);
}
