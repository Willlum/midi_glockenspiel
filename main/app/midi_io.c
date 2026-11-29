#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/unistd.h>
#include <sys/stat.h>
#include <dirent.h>
#include <errno.h>
#include <strings.h>
#include "freertos/FreeRTOS.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "driver/sdmmc_host.h"
#include "midi_io.h"
#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_err.h"

static const char *TAG = "MIDI_IO";
static sdmmc_card_t *card;
static portMUX_TYPE s_card_lock = portMUX_INITIALIZER_UNLOCKED;
static const char mount_point[] = MOUNT_POINT;

#define EXAMPLE_MAX_CHAR_SIZE    64

void mount_sd(void)
{
    esp_err_t ret;
    esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 20,
        .allocation_unit_size = 16 * 1024
    };        

    ESP_LOGI(TAG, "Initializing SD card");  

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;

    sdmmc_slot_config_t slot_config = SDMMC_SLOT_CONFIG_DEFAULT();
    slot_config.width = 1;
    slot_config.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    sdmmc_card_t *mounted_card = NULL;
    ret = esp_vfs_fat_sdmmc_mount(mount_point, &host, &slot_config,
                                  &mount_config, &mounted_card);

    if (ret != ESP_OK) {
        if (ret == ESP_FAIL) {
            ESP_LOGE(TAG, "Failed to mount filesystem.");
        } else {
            ESP_LOGE(TAG, "Failed to initialize card (%s).", esp_err_to_name(ret));
        }
        return;
    }
    portENTER_CRITICAL(&s_card_lock);
    card = mounted_card;
    portEXIT_CRITICAL(&s_card_lock);

    ESP_LOGI(TAG, "Filesystem mounted");
    sdmmc_card_print_info(stdout, mounted_card);
}

void unmount_sd(void)
{
    portENTER_CRITICAL(&s_card_lock);
    sdmmc_card_t *mounted_card = card;
    portEXIT_CRITICAL(&s_card_lock);
    if (mounted_card == NULL) {
        return;
    }

    esp_err_t err = esp_vfs_fat_sdcard_unmount(mount_point, mounted_card);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not unmount SD card: %s", esp_err_to_name(err));
        return;
    }
    portENTER_CRITICAL(&s_card_lock);
    card = NULL;
    portEXIT_CRITICAL(&s_card_lock);
    ESP_LOGI(TAG, "Card unmounted");
}

bool midi_io_is_mounted(void)
{
    portENTER_CRITICAL(&s_card_lock);
    bool mounted = card != NULL;
    portEXIT_CRITICAL(&s_card_lock);
    return mounted;
}

static bool is_midi_filename(const char *name)
{
    const char *extension = strrchr(name, '.');
    return extension != NULL &&
           (strcasecmp(extension, ".mid") == 0 ||
            strcasecmp(extension, ".midi") == 0);
}

static int compare_midi_files(const void *left, const void *right)
{
    const midi_io_file_t *left_file = left;
    const midi_io_file_t *right_file = right;
    int result = strcasecmp(left_file->name, right_file->name);
    return result != 0 ? result : strcmp(left_file->name, right_file->name);
}

esp_err_t midi_io_list_midi_files(midi_io_file_t **files, size_t *count)
{
    if (files == NULL || count == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *files = NULL;
    *count = 0;
    if (!midi_io_is_mounted()) {
        return ESP_ERR_INVALID_STATE;
    }

    DIR *dir = opendir(mount_point);
    if (dir == NULL) {
        ESP_LOGE(TAG, "Could not open SD card directory: errno %d", errno);
        return ESP_FAIL;
    }

    midi_io_file_t *result = NULL;
    size_t result_count = 0;
    size_t capacity = 0;
    esp_err_t err = ESP_OK;

    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (entry == NULL) {
            if (errno != 0) {
                ESP_LOGE(TAG, "Could not read SD card directory: errno %d", errno);
                err = ESP_FAIL;
            }
            break;
        }
        if (entry->d_name[0] == '.' || !is_midi_filename(entry->d_name)) {
            continue;
        }

        char path[sizeof(mount_point) + MIDI_IO_FILENAME_MAX + 2];
        int path_len = snprintf(path, sizeof(path), "%s/%s", mount_point, entry->d_name);
        if (path_len < 0 || (size_t)path_len >= sizeof(path)) {
            err = ESP_ERR_INVALID_SIZE;
            break;
        }
        struct stat file_stat;
        if (stat(path, &file_stat) != 0) {
            ESP_LOGE(TAG, "Could not read MIDI file metadata for %s: errno %d",
                     entry->d_name, errno);
            err = ESP_FAIL;
            break;
        }
        if (file_stat.st_size < 0) {
            err = ESP_ERR_INVALID_SIZE;
            break;
        }
        if (!S_ISREG(file_stat.st_mode)) {
            continue;
        }

        size_t name_len = strnlen(entry->d_name, MIDI_IO_FILENAME_MAX + 1);
        if (name_len == 0 || name_len > MIDI_IO_FILENAME_MAX) {
            err = ESP_ERR_INVALID_SIZE;
            break;
        }
        if (result_count == capacity) {
            size_t new_capacity = capacity == 0 ? 8 : capacity * 2;
            if (new_capacity > SIZE_MAX / sizeof(*result)) {
                err = ESP_ERR_INVALID_SIZE;
                break;
            }
            midi_io_file_t *new_result = realloc(result, new_capacity * sizeof(*result));
            if (new_result == NULL) {
                err = ESP_ERR_NO_MEM;
                break;
            }
            result = new_result;
            capacity = new_capacity;
        }
        memcpy(result[result_count].name, entry->d_name, name_len + 1);
        result[result_count].size = (uint64_t)file_stat.st_size;
        result_count++;
    }

    closedir(dir);
    if (err != ESP_OK) {
        free(result);
        return err;
    }

    if (result_count > 1) {
        qsort(result, result_count, sizeof(*result), compare_midi_files);
    }
    *files = result;
    *count = result_count;
    return ESP_OK;
}

void list_sd_contents(const char *path) 
{
    ESP_LOGI(TAG, "Listing objects in %s:", path);

    DIR *dir = opendir(path);
    if (dir == NULL) {
        ESP_LOGE(TAG, "Failed to open directory: %s", path);
        return;
    }

    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        struct stat entry_stat;
        char full_path[512];
        
        // Construct the full path to get file stats
        snprintf(full_path, sizeof(full_path), "%s/%s", path, entry->d_name);

        if (stat(full_path, &entry_stat) == 0) {
            if (S_ISDIR(entry_stat.st_mode)) {
                printf("[DIR ] %s\n", entry->d_name);
            } else {
                printf("[FILE] %-10s  (Size: %ld bytes)\n", entry->d_name, (long)entry_stat.st_size);
            }
        } else {
            // Fallback if stat fails
            printf("[????] %s\n", entry->d_name);
        }
    }

    closedir(dir);
}