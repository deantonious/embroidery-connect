#include "storage.h"
#include "board.h"

#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "diskio_impl.h"
#include "diskio_wl.h"
#include "ff.h"
#include "nvs.h"
#include "wear_levelling.h"
#include "status_led.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "tinyusb.h"
#include "tusb.h"
#include "tusb_msc_storage.h"
#if CONFIG_TINYUSB_CDC_ENABLED
#include "tusb_cdc_acm.h"
#include "tusb_console.h"
#endif
#if BOARD_HAS_SDMMC
#include "driver/sdmmc_host.h"
#include "sdmmc_cmd.h"
#include "diskio_sdmmc.h"
#endif

static const char *TAG = "storage";

#define IDLE_BEFORE_REPLUG_US (800 * 1000)
#define PROBE_RETRIES         3
#define FORMAT_FLAG_NS        "storage"
#define FORMAT_FLAG_KEY       "formatted"

static SemaphoreHandle_t s_lock;
static esp_timer_handle_t s_idle_timer;
static TaskHandle_t s_handback_task;
static volatile bool s_mounted;
static volatile bool s_replugging;
static volatile bool s_ok;
static bool s_pending;
static bool s_usb_started;
static bool s_is_sd;
static BYTE s_fs_type;
static wl_handle_t s_wl = WL_INVALID_HANDLE;
#if BOARD_HAS_SDMMC
static sdmmc_card_t s_card;
#endif

static bool flag_get(void)
{
    nvs_handle_t h;
    uint8_t v = 0;
    if (nvs_open(FORMAT_FLAG_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, FORMAT_FLAG_KEY, &v);
        nvs_close(h);
    }
    return v != 0;
}

static void flag_set(void)
{
    nvs_handle_t h;
    if (nvs_open(FORMAT_FLAG_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_u8(h, FORMAT_FLAG_KEY, 1);
    nvs_commit(h);
    nvs_close(h);
}

static esp_err_t register_diskio(BYTE pdrv)
{
#if BOARD_HAS_SDMMC
    if (s_is_sd) {
        ff_diskio_register_sdmmc(pdrv, &s_card);
        ff_sdmmc_set_disk_status_check(pdrv, false);
        return ESP_OK;
    }
#endif
    return ff_diskio_register_wl_partition(pdrv, s_wl);
}

static void release_diskio(BYTE pdrv)
{
    if (!s_is_sd) {
        ff_diskio_clear_pdrv_wl(s_wl);
    }
    ff_diskio_unregister(pdrv);
}

// esp_tinyusb's mount formats the volume whenever FatFs says "no filesystem" (it ignores
// format_if_mount_failed), so we look first and only let a mount happen on a readable volume.
static FRESULT probe_once(void)
{
    BYTE pdrv = 0xFF;
    if (ff_diskio_get_drive(&pdrv) != ESP_OK) {
        return FR_INT_ERR;
    }
    FATFS *fs = calloc(1, sizeof(FATFS));
    if (!fs || register_diskio(pdrv) != ESP_OK) {
        free(fs);
        release_diskio(pdrv);
        return FR_NOT_ENOUGH_CORE;
    }
    char drv[3] = {(char)('0' + pdrv), ':', 0};
    FRESULT r = f_mount(fs, drv, 1);
    if (r == FR_OK) {
        s_fs_type = fs->fs_type;
    }
    f_mount(NULL, drv, 0);
    release_diskio(pdrv);
    free(fs);
    return r;
}

static FRESULT probe(int tries)
{
    FRESULT r = FR_INT_ERR;
    for (int i = 0; i < tries; i++) {
        r = probe_once();
        if (r == FR_OK) {
            break;
        }
        ESP_LOGW(TAG, "volume check failed (%d)", (int)r);
        if (i + 1 < tries) {
            vTaskDelay(pdMS_TO_TICKS(150));
        }
    }
    return r;
}

static esp_err_t format_flash(void)
{
    BYTE pdrv = 0xFF;
    if (ff_diskio_get_drive(&pdrv) != ESP_OK) {
        return ESP_FAIL;
    }
    esp_err_t err = ESP_ERR_NO_MEM;
    const size_t work_size = 4096;
    void *work = malloc(work_size);
    if (work && register_diskio(pdrv) == ESP_OK) {
        char drv[3] = {(char)('0' + pdrv), ':', 0};
        // 512 B clusters keep the small volume above 4085 clusters so it is FAT16, not FAT12.
        const MKFS_PARM opt = {FM_ANY, 0, 0, 0, 512};
        FRESULT r = f_mkfs(drv, &opt, work, work_size);
        err = r == FR_OK ? ESP_OK : ESP_FAIL;
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "f_mkfs failed (%d)", (int)r);
        }
    }
    release_diskio(pdrv);
    free(work);
    return err;
}

#if BOARD_HAS_SDMMC
static esp_err_t init_sd(void)
{
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 4;
    slot.clk = BOARD_SD_CLK;
    slot.cmd = BOARD_SD_CMD;
    slot.d0 = BOARD_SD_D0;
    slot.d1 = BOARD_SD_D1;
    slot.d2 = BOARD_SD_D2;
    slot.d3 = BOARD_SD_D3;
    slot.cd = SDMMC_SLOT_NO_CD;
    slot.wp = SDMMC_SLOT_NO_WP;

    esp_err_t err = sdmmc_host_init();
    if (err != ESP_OK) {
        return err;
    }
    err = sdmmc_host_init_slot(host.slot, &slot);
    if (err != ESP_OK) {
        sdmmc_host_deinit();
        return err;
    }

    err = sdmmc_card_init(&host, &s_card);
    if (err != ESP_OK) {
        sdmmc_host_deinit();
        return err;
    }

    const tinyusb_msc_sdmmc_config_t cfg = {
        .card = &s_card,
        .mount_config.format_if_mount_failed = false,
        .mount_config.max_files = 5,
    };
    err = tinyusb_msc_storage_init_sdmmc(&cfg);
    if (err != ESP_OK) {
        sdmmc_host_deinit();
    }
    return err;
}
#endif

static esp_err_t init_flash(void)
{
    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_FAT, "storage");
    if (!part) {
        ESP_LOGE(TAG, "no 'storage' partition");
        return ESP_ERR_NOT_FOUND;
    }

    esp_err_t err = wl_mount(part, &s_wl);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wl_mount: %s", esp_err_to_name(err));
        return err;
    }

    const tinyusb_msc_spiflash_config_t cfg = {
        .wl_handle = s_wl,
        .mount_config.format_if_mount_failed = false,
        .mount_config.max_files = 5,
    };
    err = tinyusb_msc_storage_init_spiflash(&cfg);
    if (err != ESP_OK) {
        wl_unmount(s_wl);
    }
    return err;
}

static esp_err_t usb_start(void)
{
    const tinyusb_config_t tusb_cfg = {0};
    esp_err_t err = tinyusb_driver_install(&tusb_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "tinyusb_driver_install: %s", esp_err_to_name(err));
        return err;
    }
#if CONFIG_TINYUSB_CDC_ENABLED
    // Debug builds only: boards like the S3-Zero have no other way to show logs once the
    // native USB port becomes the drive. Some machines reject composite devices.
    const tinyusb_config_cdcacm_t acm = {
        .usb_dev = TINYUSB_USBDEV_0,
        .cdc_port = TINYUSB_CDC_ACM_0,
    };
    if (tusb_cdc_acm_init(&acm) == ESP_OK) {
        esp_tusb_init_console(TINYUSB_CDC_ACM_0);
    }
#endif
    s_usb_started = true;
    return ESP_OK;
}

static bool volume_usable(void)
{
    bool formatted = !s_is_sd && flag_get();
    FRESULT r = probe(formatted || s_is_sd ? PROBE_RETRIES : 1);
    if (r == FR_OK) {
        if (!s_is_sd && !formatted) {
            flag_set();
        }
        return true;
    }
    // Only a stick that was never set up may be formatted without being asked.
    if (!s_is_sd && !formatted && (r == FR_NO_FILESYSTEM || r == FR_INT_ERR)) {
        ESP_LOGW(TAG, "blank volume, formatting for first use");
        if (format_flash() == ESP_OK && probe(1) == FR_OK) {
            flag_set();
            return true;
        }
    }
    return false;
}

static void unmount_locked(void)
{
    esp_err_t err = tinyusb_msc_storage_unmount();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "unmount: %s", esp_err_to_name(err));
    }
    s_mounted = false;
}

// Runs in its own task: the replug sleeps, which must not stall the shared esp_timer task.
static void handback_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        // A take that slipped in after the timer fired has re-armed it, or is still using the mount.
        if (s_mounted && s_pending && !esp_timer_is_active(s_idle_timer)) {
            bool host = s_usb_started && tud_mounted();
            s_replugging = true;
            if (host) {
                status_led_set_activity(LED_ACT_HANDBACK);
            }
            unmount_locked();
            s_pending = false;
            if (host) {
                // Hosts only poll for media changes now and then, and some ignore "media not
                // present" altogether; a full re-enumeration is what makes them rescan.
                vTaskDelay(pdMS_TO_TICKS(300));
                tud_disconnect();
                vTaskDelay(pdMS_TO_TICKS(1000));
                tud_connect();
                vTaskDelay(pdMS_TO_TICKS(600));
            }
            s_replugging = false;
            status_led_set_activity(LED_ACT_NONE);
        }
        xSemaphoreGive(s_lock);
    }
}

static void idle_timer_cb(void *arg)
{
    (void)arg;
    xTaskNotifyGive(s_handback_task);
}

esp_err_t storage_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        return ESP_ERR_NO_MEM;
    }
    const esp_timer_create_args_t targs = {.callback = idle_timer_cb, .name = "usb_idle"};
    if (esp_timer_create(&targs, &s_idle_timer) != ESP_OK ||
        xTaskCreate(handback_task, "usb_handback", 3072, NULL, 4, &s_handback_task) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = ESP_FAIL;
    bool ready = false;

#if BOARD_HAS_SDMMC
    err = init_sd();
    if (err == ESP_OK) {
        s_is_sd = true;
        ready = true;
    } else {
        ESP_LOGW(TAG, "no usable SD card (%s), using internal flash", esp_err_to_name(err));
    }
#endif

    if (!ready) {
        err = init_flash();
        if (err != ESP_OK) {
            return err;
        }
    }

    if (!volume_usable()) {
        ESP_LOGE(TAG, "%s volume is unreadable; left untouched, USB drive disabled", storage_backend_name());
        status_led_set_storage_error(true);
        return ESP_OK;
    }
    s_ok = true;
    ESP_LOGI(TAG, "%s drive: %lu sectors x %lu B", storage_backend_name(),
             (unsigned long)tinyusb_msc_storage_get_sector_count(),
             (unsigned long)tinyusb_msc_storage_get_sector_size());
    return ESP_OK;
}

esp_err_t storage_start_usb(void)
{
    if (!s_ok || s_usb_started) {
        return ESP_OK;
    }
    return usb_start();
}

const char *storage_backend_name(void)
{
    return s_is_sd ? "SD" : "Flash";
}

bool storage_ok(void)
{
    return s_ok;
}

esp_err_t storage_begin_local(bool will_change)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_timer_stop(s_idle_timer);
    if (!s_ok) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_mounted) {
        // The host may be mid-access: a failed check here is "busy", never grounds for a format.
        if (probe(PROBE_RETRIES) != FR_OK) {
            ESP_LOGW(TAG, "volume check failed, not mounting this time");
            xSemaphoreGive(s_lock);
            return ESP_ERR_TIMEOUT;
        }
        esp_err_t err = tinyusb_msc_storage_mount(STORAGE_MOUNT);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "mount: %s", esp_err_to_name(err));
            xSemaphoreGive(s_lock);
            return err;
        }
        s_mounted = true;
    }
    if (will_change) {
        status_led_set_activity(LED_ACT_WRITING);
    }
    return ESP_OK;
}

void storage_end_local(bool changed)
{
    if (changed) {
        s_pending = true;
    }
    if (s_pending) {
        esp_timer_stop(s_idle_timer);
        esp_timer_start_once(s_idle_timer, IDLE_BEFORE_REPLUG_US);
    } else {
        unmount_locked();
        status_led_set_activity(LED_ACT_NONE);
    }
    xSemaphoreGive(s_lock);
}

bool storage_is_local(void)
{
    return s_mounted || s_replugging;
}

esp_err_t storage_format(void)
{
    if (s_is_sd) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_timer_stop(s_idle_timer);
    if (s_mounted) {
        unmount_locked();
        s_pending = false;
    }
    esp_err_t err = format_flash();
    if (err == ESP_OK && probe(1) != FR_OK) {
        err = ESP_FAIL;
    }
    if (err == ESP_OK) {
        flag_set();
        s_ok = true;
        status_led_set_storage_error(false);
        if (!s_usb_started) {
            err = usb_start();
        } else if (tud_mounted()) {
            tud_disconnect();
            vTaskDelay(pdMS_TO_TICKS(1000));
            tud_connect();
        }
    }
    status_led_set_activity(LED_ACT_NONE);
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t storage_set_read_only(const char *name, bool read_only)
{
    // The VFS has no chmod, so this goes to FatFs directly, on the drive number the mount uses.
#if BOARD_HAS_SDMMC
    BYTE pdrv = s_is_sd ? ff_diskio_get_pdrv_card(&s_card) : ff_diskio_get_pdrv_wl(s_wl);
#else
    BYTE pdrv = ff_diskio_get_pdrv_wl(s_wl);
#endif
    if (pdrv == 0xFF || !s_mounted) {
        return ESP_ERR_INVALID_STATE;
    }
    char path[96];
    snprintf(path, sizeof(path), "%u:/%s", (unsigned)pdrv, name);
    FRESULT fr = f_chmod(path, read_only ? AM_RDO : 0, AM_RDO);
    return fr == FR_OK ? ESP_OK : fr == FR_NO_FILE ? ESP_ERR_NOT_FOUND : ESP_FAIL;
}

const char *storage_fat_type(void)
{
    switch (s_fs_type) {
    case FS_FAT12: return "FAT12";
    case FS_FAT16: return "FAT16";
    case FS_FAT32: return "FAT32";
    case FS_EXFAT: return "exFAT";
    default: return "unknown";
    }
}

bool storage_format_recommended(void)
{
    return !s_is_sd && s_fs_type == FS_FAT12;
}

bool storage_usb_host_connected(void)
{
    return s_usb_started && tud_mounted();
}

esp_err_t storage_space(uint64_t *total_bytes, uint64_t *free_bytes)
{
    if (!s_mounted) {
        return ESP_ERR_INVALID_STATE;
    }
    uint64_t total = 0, free_b = 0;
    esp_err_t err = esp_vfs_fat_info(STORAGE_MOUNT, &total, &free_b);
    if (err != ESP_OK) {
        return err;
    }
    if (total_bytes) {
        *total_bytes = total;
    }
    if (free_bytes) {
        *free_bytes = free_b;
    }
    return ESP_OK;
}
