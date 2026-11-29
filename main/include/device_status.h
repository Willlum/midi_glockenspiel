#pragma once

#include <stdbool.h>
#include <stdint.h>

#define DEVICE_STATUS_MAX_DRIVERS 3

typedef struct {
    bool driver_initialized;
    bool driver_status_valid;
    bool driver_chain_verified;
    bool fault_pin_valid;
    int fault_pin_level;
    uint8_t driver_count;
    uint8_t driver_status[DEVICE_STATUS_MAX_DRIVERS];
    uint8_t driver_report[DEVICE_STATUS_MAX_DRIVERS];
    bool sd_mounted;
} device_status_snapshot_t;

void device_status_set_driver(bool initialized, bool status_valid,
                              bool chain_verified, uint8_t driver_count,
                              const uint8_t *driver_status,
                              const uint8_t *driver_report);
void device_status_set_fault_pin(bool valid, int level);
void device_status_set_sd_mounted(bool mounted);
void device_status_get(device_status_snapshot_t *snapshot);
