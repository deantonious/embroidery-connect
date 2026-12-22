/**
 * @file device_info.c
 * @brief Writes and restores the read-only info file described in device_info.h.
 */
#include "device_info.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "sdkconfig.h"

#include "board.h"
#include "storage.h"
#include "wifi_prov.h"

#define INFO_PATH  STORAGE_MOUNT "/" DEVICE_INFO_FILE  /**< Full VFS path of the info file. */
#define INFO_TEMP  STORAGE_MOUNT "/.ec-info.tmp"       /**< Temporary file a new text is written to. */
#define INFO_MAX   1024                                /**< Largest text the file can hold, in bytes. */
#define CHECK_MS   5000                                /**< Time between two checks, in milliseconds. */
#define NVS_NS     "device_info"                       /**< NVS namespace of the saved text. */
#define NVS_KEY    "text"                              /**< NVS key of the saved text. */

static const char *TAG = "device_info";

/** @brief What the drive holds now, as far as this firmware knows; empty until the first check. */
static char s_on_drive[INFO_MAX];

/**
 * @brief Reads the text saved by the last successful write.
 *
 * @param buf Receives the text, or an empty string if none was saved or it cannot be read.
 * @param cap Size of @p buf in bytes.
 */
static void load_saved(char *buf, size_t cap)
{
    buf[0] = 0;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t len = cap;
    if (nvs_get_str(h, NVS_KEY, buf, &len) != ESP_OK) {
        buf[0] = 0;
    }
    nvs_close(h);
}

/**
 * @brief Saves the text just written, so the next start can put the file back unchanged.
 *
 * Failures are ignored: the file is then simply written again once the device is online.
 *
 * @param text The text that is now on the drive.
 */
static void save(const char *text)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    if (nvs_set_str(h, NVS_KEY, text) == ESP_OK) {
        nvs_commit(h);
    }
    nvs_close(h);
}

bool device_info_is_path(const char *rel)
{
    return strcasecmp(rel, DEVICE_INFO_FILE) == 0;
}

/**
 * @brief Builds the info file's text from the device's current settings.
 *
 * @param buf Receives the text.
 * @param cap Size of @p buf in bytes.
 * @return true if the text was built; false while the device is offline, or if the text did not
 *         fit in @p buf.
 */
static bool build(char *buf, size_t cap)
{
    if (wifi_prov_state() != NET_ONLINE) {
        return false;
    }
    char ip[40] = "";
    wifi_prov_ip(ip, sizeof(ip));
    char ssid[33] = "";
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        snprintf(ssid, sizeof(ssid), "%s", (const char *)ap.ssid);
    }
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    const char *host = wifi_prov_hostname();
    // Windows line endings, so the file reads properly in Notepad on any version of Windows.
    int n = snprintf(buf, cap,
                     "Embroidery Connect\r\n"
                     "==================\r\n"
                     "\r\n"
                     "This file is written by the device and shows its current settings.\r\n"
                     "It is read-only: to change a setting, use the device's web page.\r\n"
                     "\r\n"
                     "Web page:     http://%s.local/\r\n"
                     "              http://%s/\r\n"
                     "\r\n"
                     "Device name:  %s\r\n"
                     "IP address:   %s\r\n"
                     "Wi-Fi:        %s\r\n"
                     "MAC address:  %02X:%02X:%02X:%02X:%02X:%02X\r\n"
                     "Board:        %s\r\n"
                     "Storage:      %s (%s)\r\n"
                     "Firmware:     %s\r\n"
                     "\r\n"
                     "Updated whenever these change while the device is on Wi-Fi.\r\n",
                     host, ip, host, ip, ssid, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], BOARD_NAME,
                     storage_backend_name(), storage_fat_type(), esp_app_get_description()->version);
    return n > 0 && (size_t)n < cap;
}

/**
 * @brief Compares the info file on the drive with a text.
 *
 * Only valid between storage_begin_local() and storage_end_local().
 *
 * @param text Text to compare with.
 * @param len  Length of @p text in bytes.
 * @return true if the file exists and holds exactly @p text.
 */
static bool drive_matches(const char *text, size_t len)
{
    FILE *f = fopen(INFO_PATH, "rb");
    if (!f) {
        return false;
    }
    char old[INFO_MAX];
    size_t got = fread(old, 1, sizeof(old), f);
    fclose(f);
    return got == len && memcmp(old, text, len) == 0;
}

/**
 * @brief Replaces the info file with a text and marks it read-only.
 *
 * The text goes to a temporary file first and is then renamed into place, so a power cut leaves
 * either the old file or the new one. Only valid between storage_begin_local() and
 * storage_end_local().
 *
 * @param text Text to write.
 * @param len  Length of @p text in bytes.
 * @return true if the file now holds @p text.
 */
static bool write_file(const char *text, size_t len)
{
    FILE *f = fopen(INFO_TEMP, "wb");
    if (!f) {
        return false;
    }
    bool ok = fwrite(text, 1, len, f) == len;
    ok = fclose(f) == 0 && ok;
    // The new text has to be in flash before the old file goes.
    ok = ok && storage_flush() == ESP_OK;
    if (ok) {
        // FAT refuses to delete a read-only file, so the attribute comes off first.
        storage_set_read_only(DEVICE_INFO_FILE, false);
        unlink(INFO_PATH);
        ok = rename(INFO_TEMP, INFO_PATH) == 0;
    }
    if (!ok) {
        unlink(INFO_TEMP);
    }
    // Back on in every case, also on an old file whose replacement failed.
    storage_set_read_only(DEVICE_INFO_FILE, true);
    return storage_flush() == ESP_OK && ok;
}

/**
 * @brief Runs one check: rewrites the info file if the settings changed since the last write.
 *
 * Only takes the drive from the USB host when the text differs from what was last written, so
 * the host sees a reconnect only when a setting really changed. When the drive is busy, the next
 * check tries again.
 */
static void update_once(void)
{
    static char text[INFO_MAX];
    if (!build(text, sizeof(text)) || strcmp(text, s_on_drive) == 0 || !storage_ok()) {
        return;
    }
    if (storage_begin_local(false) != ESP_OK) {
        return;  // busy; try again on the next check
    }
    size_t len = strlen(text);
    bool changed = false;
    bool ok = drive_matches(text, len);
    if (!ok) {
        ok = changed = write_file(text, len);
        if (ok) {
            ESP_LOGI(TAG, "wrote %s", DEVICE_INFO_FILE);
        } else {
            ESP_LOGW(TAG, "could not write %s", DEVICE_INFO_FILE);
        }
    }
    storage_end_local(changed);
    if (ok) {
        snprintf(s_on_drive, sizeof(s_on_drive), "%s", text);
        save(text);
    }
}

void device_info_restore(void)
{
    load_saved(s_on_drive, sizeof(s_on_drive));
    if (!s_on_drive[0] || !storage_ok() || storage_begin_local(false) != ESP_OK) {
        return;
    }
    size_t len = strlen(s_on_drive);
    if (!drive_matches(s_on_drive, len)) {
        if (write_file(s_on_drive, len)) {
            ESP_LOGI(TAG, "restored %s", DEVICE_INFO_FILE);
        } else {
            s_on_drive[0] = 0;  // unknown now; the first check once online writes it again
        }
    }
    // No USB host has the drive yet, so there is no one to tell about the change.
    storage_end_local(false);
}

/**
 * @brief Task body: runs a check every CHECK_MS milliseconds, forever.
 *
 * @param arg Unused.
 */
static void device_info_task(void *arg)
{
    (void)arg;
    for (;;) {
        update_once();
        vTaskDelay(pdMS_TO_TICKS(CHECK_MS));
    }
}

void device_info_start(void)
{
    xTaskCreate(device_info_task, "device_info", 4096, NULL, 3, NULL);
}
