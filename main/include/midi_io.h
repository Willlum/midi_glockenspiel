#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#define MOUNT_POINT "/sdcard"
#define MIDI_IO_FILENAME_MAX 255

typedef struct {
    char name[MIDI_IO_FILENAME_MAX + 1];
    uint64_t size;
} midi_io_file_t;

void mount_sd(void);

void unmount_sd(void);

void list_sd_contents(const char *path);
bool midi_io_is_mounted(void);
esp_err_t midi_io_list_midi_files(midi_io_file_t **files, size_t *count);

