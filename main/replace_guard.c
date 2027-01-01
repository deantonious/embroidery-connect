#include "replace_guard.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "nvs.h"

#include "replace_recover.h"
#include "storage.h"

#define NVS_NS   "http"
#define NVS_KEY  "replacing"
#define PATH_MAX_LEN 95
// "<target>" or "<target>\n<source>".
#define NOTE_BUF (2 * PATH_MAX_LEN + 2)

static const char *TAG = "replace_guard";

static bool load(char *note, size_t cap)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t size = cap;
    bool found = nvs_get_str(h, NVS_KEY, note, &size) == ESP_OK;
    nvs_close(h);
    return found;
}

bool replace_guard_begin(const char *target, const char *source)
{
    char note[NOTE_BUF];
    int n = snprintf(note, sizeof(note), source ? "%s\n%s" : "%s", target, source);
    nvs_handle_t h;
    esp_err_t err = n < (int)sizeof(note) ? nvs_open(NVS_NS, NVS_READWRITE, &h) : ESP_ERR_INVALID_SIZE;
    if (err == ESP_OK) {
        err = nvs_set_str(h, NVS_KEY, note);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "could not note the replacing of %s: %s", target, esp_err_to_name(err));
    }
    return err == ESP_OK;
}

void replace_guard_done(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    if (nvs_erase_key(h, NVS_KEY) != ESP_OK || nvs_commit(h) != ESP_OK) {
        ESP_LOGW(TAG, "could not drop the note");
    }
    nvs_close(h);
}

static int flush(void *ctx)
{
    return storage_flush() == ESP_OK ? 0 : -1;
}

replace_result_t replace_guard_recover(void)
{
    char note[NOTE_BUF];
    if (!load(note, sizeof(note))) {
        return REPLACE_CLEAN;
    }
    char *source = strchr(note, '\n');
    if (source) {
        *source++ = 0;
    }
    int drive = storage_fatfs_drive();
    if (drive < 0) {
        return REPLACE_FAILED;
    }
    char target_path[NOTE_BUF + 8], source_path[NOTE_BUF + 8];
    snprintf(target_path, sizeof(target_path), "%d:/%.*s", drive, PATH_MAX_LEN, note);
    if (source) {
        snprintf(source_path, sizeof(source_path), "%d:/%.*s", drive, PATH_MAX_LEN, source);
    }
    ESP_LOGW(TAG, "%s was being replaced when the device stopped, checking it", note);
    if (!replace_recover(target_path, source ? source_path : NULL, flush, NULL)) {
        ESP_LOGE(TAG, "could not put %s right; keeping every copy", note);
        return REPLACE_FAILED;
    }
    replace_guard_done();
    return REPLACE_RECOVERED;
}

void replace_guard_boot(void)
{
    char note[NOTE_BUF];
    if (!storage_ok() || !load(note, sizeof(note)) || storage_begin_local(false) != ESP_OK) {
        return;
    }
    replace_guard_recover();
    // No USB host has the drive yet, so there is no one to tell about the change.
    storage_end_local(false);
}
