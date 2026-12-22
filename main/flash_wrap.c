#include "flash_wrap.h"

#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "wear_levelling.h"

#include "flash_coalesce.h"

static const char *TAG = "flash_wrap";

/* Redirected here by the --wrap linker options in CMakeLists.txt. */
esp_err_t __real_wl_read(wl_handle_t handle, size_t src_addr, void *dest, size_t size);
esp_err_t __real_wl_write(wl_handle_t handle, size_t dest_addr, const void *src, size_t size);
esp_err_t __real_wl_erase_range(wl_handle_t handle, size_t start_addr, size_t size);
esp_err_t __wrap_wl_read(wl_handle_t handle, size_t src_addr, void *dest, size_t size);
esp_err_t __wrap_wl_write(wl_handle_t handle, size_t dest_addr, const void *src, size_t size);
esp_err_t __wrap_wl_erase_range(wl_handle_t handle, size_t start_addr, size_t size);

static SemaphoreHandle_t s_lock;
static fc_t *s_fc;
static wl_handle_t s_handle = WL_INVALID_HANDLE;

static int below_read(void *ctx, size_t addr, void *dest, size_t len)
{
    return __real_wl_read(s_handle, addr, dest, len);
}

static int below_erase(void *ctx, size_t addr, size_t len)
{
    return __real_wl_erase_range(s_handle, addr, len);
}

static int below_write(void *ctx, size_t addr, const void *src, size_t len)
{
    return __real_wl_write(s_handle, addr, src, len);
}

static const fc_ops_t OPS = {.read = below_read, .erase = below_erase, .write = below_write};

esp_err_t flash_wrap_init(void)
{
    s_fc = malloc(sizeof(*s_fc));
    s_lock = xSemaphoreCreateMutex();
    if (!s_fc || !s_lock) {
        free(s_fc);
        s_fc = NULL;
        return ESP_ERR_NO_MEM;
    }
    fc_init(s_fc, &OPS, NULL, FC_PAGE);
    return ESP_OK;
}

/* Returns with the lock held, or false when the request has to go straight through. */
static bool take(wl_handle_t handle)
{
    if (!s_fc) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (handle != s_handle) {
        size_t sector = wl_sector_size(handle);
        esp_err_t err = s_handle == WL_INVALID_HANDLE ? ESP_OK : fc_flush(s_fc);
        if (sector == 0 || err != ESP_OK) {
            ESP_LOGE(TAG, "switching volumes: %s", esp_err_to_name(err));
            xSemaphoreGive(s_lock);
            return false;
        }
        s_handle = handle;
        fc_init(s_fc, &OPS, NULL, sector);
    }
    return true;
}

static esp_err_t give(int err)
{
    xSemaphoreGive(s_lock);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "flash access failed: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t __wrap_wl_read(wl_handle_t handle, size_t src_addr, void *dest, size_t size)
{
    if (!take(handle)) {
        return __real_wl_read(handle, src_addr, dest, size);
    }
    return give(fc_read(s_fc, src_addr, dest, size));
}

esp_err_t __wrap_wl_write(wl_handle_t handle, size_t dest_addr, const void *src, size_t size)
{
    if (!take(handle)) {
        return __real_wl_write(handle, dest_addr, src, size);
    }
    return give(fc_write(s_fc, dest_addr, src, size));
}

esp_err_t __wrap_wl_erase_range(wl_handle_t handle, size_t start_addr, size_t size)
{
    if (!take(handle)) {
        return __real_wl_erase_range(handle, start_addr, size);
    }
    return give(fc_erase(s_fc, start_addr, size));
}

esp_err_t flash_wrap_flush(void)
{
    if (!s_fc || s_handle == WL_INVALID_HANDLE) {
        return ESP_OK;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    return give(fc_flush(s_fc));
}
