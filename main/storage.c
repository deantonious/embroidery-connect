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
#include "flash_wrap.h"
#include "drive_clean.h"
#include "usb_msc.h"
#include "dev_routes.h"
#include "esp_system.h"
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
#include "sdmmc_cmd.h"
#include "diskio_sdmmc.h"
#include "sd_card.h"
#endif

static const char *TAG = "storage";

#define IDLE_BEFORE_REPLUG_US (800 * 1000)
#define PROBE_RETRIES         3
#define CLEAN_BOOT_MS         3000
#define CLEAN_REPLUG_MS       2000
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
static card_fs_t s_card_fs;
static bool s_card_stuck; /* a card answers but can't be started; internal flash stands in */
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
    // What is checked has to be what is in flash, not what is still waiting to be written.
    FRESULT r = flash_wrap_flush() == ESP_OK ? f_mount(fs, drv, 1) : FR_DISK_ERR;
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
    esp_err_t flushed = flash_wrap_flush();
    return err != ESP_OK ? err : flushed;
}

#if BOARD_HAS_SDMMC
static esp_err_t init_sd(void)
{
    esp_err_t err = sd_card_init(&s_card);
    if (err != ESP_OK) {
        s_card_stuck = err != ESP_ERR_NOT_FOUND;
        return err;
    }
    const tinyusb_msc_sdmmc_config_t cfg = {
        .card = &s_card,
        .mount_config.format_if_mount_failed = false,
        .mount_config.max_files = 5,
    };
    err = tinyusb_msc_storage_init_sdmmc(&cfg);
    if (err != ESP_OK) {
        sd_card_shutdown(&s_card);
        s_card_stuck = true;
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
    esp_err_t flushed = flash_wrap_flush();
    if (flushed != ESP_OK) {
        ESP_LOGE(TAG, "flush before USB: %s", esp_err_to_name(flushed));
    }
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

static void flush_logged(void)
{
    esp_err_t err = flash_wrap_flush();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "flush: %s", esp_err_to_name(err));
    }
}

static void unmount_locked(void)
{
    flush_logged();
    esp_err_t err = tinyusb_msc_storage_unmount();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "unmount: %s", esp_err_to_name(err));
    }
    flush_logged();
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
                // The host may have marked the drive as in use and had no chance to take it back.
                drive_clean(tinyusb_msc_storage_get_sector_count(), CLEAN_REPLUG_MS);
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

// A restart does not power a card off, so it has to be left idle or it may not come up again.
void storage_shutdown(void)
{
    static bool done;
    if (done || !s_lock) {
        return;
    }
    done = true;
    // Kept for good, so that nothing starts on the drive again.
    bool locked = xSemaphoreTake(s_lock, pdMS_TO_TICKS(5000)) == pdTRUE;
    if (s_usb_started) {
        tud_disconnect();
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    usb_msc_lock(); // lets a host write under way finish
    flush_logged();
#if BOARD_HAS_SDMMC
    if (s_is_sd && locked) {
        sd_card_shutdown(&s_card);
    }
#else
    (void)locked;
#endif
}

esp_err_t storage_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        return ESP_ERR_NO_MEM;
    }
    const esp_timer_create_args_t targs = {.callback = idle_timer_cb, .name = "usb_idle"};
    if (esp_timer_create(&targs, &s_idle_timer) != ESP_OK ||
        xTaskCreate(handback_task, "usb_handback", 4096, NULL, 4, &s_handback_task) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = flash_wrap_init();
    if (err != ESP_OK) {
        return err;
    }
    // Every planned restart goes through this, whoever asks for it.
    if (esp_register_shutdown_handler(storage_shutdown) != ESP_OK) {
        ESP_LOGW(TAG, "no shutdown handler");
    }

    bool ready = false;

#if BOARD_HAS_SDMMC
    err = init_sd();
    if (err == ESP_OK) {
        s_is_sd = true;
        ready = true;
    } else if (s_card_stuck) {
        ESP_LOGE(TAG, "SD card not responding (%s), using internal flash", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "no SD card, using internal flash");
    }
#endif

    if (!ready) {
        err = init_flash();
        if (err != ESP_OK) {
            return err;
        }
    }

#if BOARD_HAS_SDMMC
    usb_msc_init(s_wl, s_is_sd ? &s_card : NULL);
    drive_clean_init(s_wl, s_is_sd ? &s_card : NULL);
#else
    usb_msc_init(s_wl, NULL);
    drive_clean_init(s_wl, NULL);
#endif

    if (!volume_usable()) {
#if BOARD_HAS_SDMMC
        if (s_is_sd) {
            s_card_fs = sd_card_classify(&s_card);
            ESP_LOGE(TAG, "card: %s", card_fs_name(s_card_fs));
        }
#endif
        ESP_LOGE(TAG, "%s volume is unreadable; left untouched, USB drive disabled", storage_backend_name());
        status_led_set_storage_error(true);
        return ESP_OK;
    }
    s_ok = true;
    drive_clean(tinyusb_msc_storage_get_sector_count(), CLEAN_BOOT_MS);
    ESP_LOGI(TAG, "%s drive: %lu sectors x %lu B", storage_backend_name(),
             (unsigned long)tinyusb_msc_storage_get_sector_count(),
             (unsigned long)tinyusb_msc_storage_get_sector_size());
    return ESP_OK;
}

esp_err_t storage_start_usb(void)
{
#if CONFIG_EC_DEV_DOWNLOAD_ROUTE
    if (dev_skip_usb_once()) {
        ESP_LOGW(TAG, "development: USB drive left off this once");
        return ESP_OK;
    }
#endif
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = !s_ok || s_usb_started ? ESP_OK : usb_start();
    xSemaphoreGive(s_lock);
    return err;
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
        if (s_usb_started && !usb_msc_wait_quiet()) {
            ESP_LOGW(TAG, "the host keeps writing, not taking the drive");
            xSemaphoreGive(s_lock);
            return ESP_ERR_TIMEOUT;
        }
        // The host may be mid-access: a failed check here is "busy", never grounds for a format.
        if (probe(PROBE_RETRIES) != FR_OK) {
            ESP_LOGW(TAG, "volume check failed, not mounting this time");
            xSemaphoreGive(s_lock);
            return ESP_ERR_TIMEOUT;
        }
        usb_msc_lock();
        // A host write command may still be waiting for its status: it must not report success if
        // what it wrote is lost here.
        if (flash_wrap_flush() != ESP_OK) {
            ESP_LOGE(TAG, "flush before mounting failed");
            usb_msc_report_lost_write();
        }
        esp_err_t err = tinyusb_msc_storage_mount(STORAGE_MOUNT);
        usb_msc_unlock();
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

esp_err_t storage_flush(void)
{
    return flash_wrap_flush();
}

#if CONFIG_EC_DEV_DOWNLOAD_ROUTE
esp_err_t storage_read_raw(uint32_t lba, void *buf, uint32_t count)
{
#if BOARD_HAS_SDMMC
    if (s_is_sd) {
        return sdmmc_read_sectors(&s_card, buf, lba, count);
    }
#endif
    return wl_read(s_wl, (size_t)lba * 512, buf, count * 512);
}

void storage_test_card(int width, int freq_khz, uint32_t lba, char *out, size_t size)
{
    snprintf(out, size, "{\"error\":\"no card\"}");
#if BOARD_HAS_SDMMC
    if (s_is_sd) {
        sd_card_test(&s_card, width, freq_khz, lba, out, size);
    }
#endif
}
#endif

void storage_end_local(bool changed)
{
    flush_logged();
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
            flush_logged();
            tud_disconnect();
            vTaskDelay(pdMS_TO_TICKS(1000));
            tud_connect();
        }
    }
    status_led_set_activity(LED_ACT_NONE);
    xSemaphoreGive(s_lock);
    return err;
}

int storage_fatfs_drive(void)
{
#if BOARD_HAS_SDMMC
    BYTE pdrv = s_is_sd ? ff_diskio_get_pdrv_card(&s_card) : ff_diskio_get_pdrv_wl(s_wl);
#else
    BYTE pdrv = ff_diskio_get_pdrv_wl(s_wl);
#endif
    return pdrv == 0xFF || !s_mounted ? -1 : pdrv;
}

void storage_mark_changed(void)
{
    s_pending = true;
}

esp_err_t storage_set_read_only(const char *name, bool read_only)
{
    // The VFS has no chmod, so this goes to FatFs directly.
    int pdrv = storage_fatfs_drive();
    if (pdrv < 0) {
        return ESP_ERR_INVALID_STATE;
    }
    char path[96];
    snprintf(path, sizeof(path), "%d:/%s", pdrv, name);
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

bool storage_card_status(storage_card_t *out)
{
#if BOARD_HAS_SDMMC
    *out = (storage_card_t){.state = "none", .fs = NULL, .size = 0};
    if (s_is_sd) {
        out->state = s_ok ? "ready" : "unreadable";
        out->fs = s_ok ? storage_fat_type() : card_fs_name(s_card_fs);
        out->size = (uint64_t)s_card.csd.capacity * s_card.csd.sector_size;
    } else if (s_card_stuck) {
        out->state = "error";
    }
    return true;
#else
    (void)out;
    return false;
#endif
}

esp_err_t storage_format_card(void)
{
#if BOARD_HAS_SDMMC
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = ESP_ERR_INVALID_STATE;
    // Only a card that can't be read, checked again now: a readable one is never erased. Nor is one
    // that gives read errors, whose files may still be there.
    if (s_is_sd && !s_ok && !s_usb_started) {
        if (probe(PROBE_RETRIES) == FR_OK) {
            ESP_LOGW(TAG, "the card can be read after all, not formatting; restart to use it");
        } else if ((s_card_fs = sd_card_classify(&s_card)) != CARD_FS_READ_ERROR) {
            err = sd_card_format(&s_card);
            if (err == ESP_OK && probe(PROBE_RETRIES) != FR_OK) {
                err = ESP_FAIL;
            }
            if (err == ESP_OK) {
                s_ok = true;
                status_led_set_storage_error(false);
            } else {
                s_card_fs = sd_card_classify(&s_card);
            }
        } else {
            err = ESP_ERR_NOT_SUPPORTED;
        }
    }
    xSemaphoreGive(s_lock);
    return err;
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif
}
