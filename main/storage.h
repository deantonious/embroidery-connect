#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#define STORAGE_MOUNT "/store"

// Picks the TF card when the board has one and a card is inserted, else the internal FAT
// partition, for use as a USB flash drive. A volume that cannot be mounted
// is never formatted on its own once it has been set up: storage_ok() turns false instead and
// the rest of the stick keeps running. The host sees nothing until storage_start_usb().
esp_err_t storage_init(void);
/**
 * @brief Shows the drive to the USB host.
 *
 * Kept apart from storage_init() so the firmware can fix up the drive first, before the host has
 * seen it. Does nothing when the volume is unusable or USB has already started.
 *
 * @return ESP_OK on success, or the error from installing the USB driver.
 */
esp_err_t storage_start_usb(void);
const char *storage_backend_name(void);
bool storage_ok(void);
// FAT type found by the last successful volume check. A FAT12 internal drive is flagged because some
// machines show an empty list for it.
const char *storage_fat_type(void);
bool storage_format_recommended(void);

// Takes the drive away from the USB host and mounts it at STORAGE_MOUNT, or reuses the mount left
// over from a recent change. Blocks while another task holds it. Every successful call must be
// paired with storage_end_local(). will_change only drives the status light.
esp_err_t storage_begin_local(bool will_change);
// After a change the drive stays local for a short idle window; the USB host gets it back (with
// one forced re-enumeration) once no further take arrives in that time.
void storage_end_local(bool changed);

// True while the drive is away from the USB host, including the idle window and the replug.
bool storage_is_local(void);
bool storage_usb_host_connected(void);
// Only valid between storage_begin_local() and storage_end_local().
esp_err_t storage_space(uint64_t *total_bytes, uint64_t *free_bytes);
/**
 * @brief Sets or clears the FAT read-only attribute of a file at the top of the drive.
 *
 * Only valid between storage_begin_local() and storage_end_local().
 *
 * @param name      File name, without a path.
 * @param read_only true to set the attribute, false to clear it.
 * @return ESP_OK on success, ESP_ERR_NOT_FOUND if there is no such file,
 *         ESP_ERR_INVALID_STATE if the drive is not mounted locally, or ESP_FAIL on another error.
 */
esp_err_t storage_set_read_only(const char *name, bool read_only);
// Explicit re-format of the internal volume. Not supported on a TF card.
esp_err_t storage_format(void);
