/**
 * @file device_info.h
 * @brief Read-only text file on the drive that shows the device's current settings.
 *
 * The file lets someone with the drive plugged into a PC find the device's web address without
 * searching the network. It holds no secrets: the access code is never written to it.
 */
#pragma once
#include <stdbool.h>

/** @brief Name of the info file, at the top of the drive. */
#define DEVICE_INFO_FILE "DEVICE-INFO.TXT"

/**
 * @brief Starts the task that keeps the info file up to date.
 *
 * Every few seconds the task builds the file's text from the current settings. It writes the
 * file only when that text differs from what was last written, so the USB host sees a reconnect
 * only when a setting really changed. Nothing is written while the device is offline.
 *
 * Call once, after wifi_prov_start().
 */
void device_info_start(void);

/**
 * @brief Puts the last written info file back on the drive, if it is missing or different.
 *
 * Uses the text saved in NVS by the last successful write. Does nothing on the first start after
 * flashing, when no text has been saved yet.
 *
 * Call after storage_init() and before storage_start_usb(), so the USB host never sees the file
 * change.
 */
void device_info_restore(void);

/**
 * @brief Tells whether a drive path is the info file.
 *
 * The HTTP API uses this to treat the file as the device's own: it is left out of the file list
 * and cannot be replaced or deleted.
 *
 * @param rel Path relative to the top of the drive, without a leading slash.
 * @return true if @p rel names the info file, compared without regard to case as FAT does.
 */
bool device_info_is_path(const char *rel);
