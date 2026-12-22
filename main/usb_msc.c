#include "usb_msc.h"

#include <stdbool.h>
#include <string.h>
#include <sys/param.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "tusb.h"
#include "device/usbd_pvt.h"
#include "class/msc/msc_device.h"
#include "tusb_msc_storage.h"

#include "flash_wrap.h"

static const char *TAG = "usb_msc";

#define SCSI_SYNC_CACHE_10 0x35
#define SCSI_SYNC_CACHE_16 0x91
#define CSW_LEN            13
#define CSW_STATUS         12
#define QUIET_US           (700 * 1000)
#define QUIET_WAIT_US      (10 * 1000 * 1000)

typedef struct {
    uint8_t key, asc;
} sense_t;

static const sense_t SENSE_NOT_PRESENT = {SCSI_SENSE_NOT_READY, 0x3A};
static const sense_t SENSE_BAD_REQUEST = {SCSI_SENSE_ILLEGAL_REQUEST, 0x21};
static const sense_t SENSE_WRITE_FAULT = {SCSI_SENSE_MEDIUM_ERROR, 0x0C};
static const sense_t SENSE_READ_ERROR = {SCSI_SENSE_MEDIUM_ERROR, 0x11};

/* Redirected here by the --wrap linker options in CMakeLists.txt. */
int32_t __real_tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset, void *buffer, uint32_t bufsize);
int32_t __real_tud_msc_scsi_cb(uint8_t lun, uint8_t const scsi_cmd[16], void *buffer, uint16_t bufsize);
bool __real_usbd_edpt_xfer(uint8_t rhport, uint8_t ep_addr, uint8_t *buffer, uint16_t total_bytes, bool is_isr);
int32_t __wrap_tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset, void *buffer, uint32_t bufsize);
int32_t __wrap_tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t offset, uint8_t *buffer, uint32_t bufsize);
int32_t __wrap_tud_msc_scsi_cb(uint8_t lun, uint8_t const scsi_cmd[16], void *buffer, uint16_t bufsize);
bool __wrap_usbd_edpt_xfer(uint8_t rhport, uint8_t ep_addr, uint8_t *buffer, uint16_t total_bytes, bool is_isr);

static SemaphoreHandle_t s_lock;
static wl_handle_t s_wl = WL_INVALID_HANDLE;
static sdmmc_card_t *s_card;
/* Only touched by the TinyUSB task. */
static sense_t s_sense;
static bool s_unflushed;
static volatile bool s_lost;
/* esp_timer time in ms, 32 bits so that it is read in one piece; 0 = nothing written yet. */
static volatile uint32_t s_last_write_ms;

void usb_msc_init(wl_handle_t wl, sdmmc_card_t *card)
{
    s_wl = wl;
    s_card = card;
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
        assert(s_lock);
    }
}

void usb_msc_lock(void)
{
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
}

void usb_msc_unlock(void)
{
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
}

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

bool usb_msc_wait_quiet(void)
{
    int64_t give_up = esp_timer_get_time() + QUIET_WAIT_US;
    while (s_last_write_ms != 0 && tud_mounted() && now_ms() - s_last_write_ms < QUIET_US / 1000) {
        if (esp_timer_get_time() > give_up) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return true;
}

void usb_msc_report_lost_write(void)
{
    s_lost = true;
}

static int32_t fail(uint8_t lun, sense_t sense)
{
    s_sense = sense;
    tud_msc_set_sense(lun, sense.key, sense.asc, 0);
    return -1;
}

static esp_err_t write_sectors(uint32_t lba, const uint8_t *data, uint32_t len, uint32_t sector)
{
    if (s_card) {
        return sdmmc_write_sectors(s_card, data, lba, len / sector);
    }
    size_t addr = (size_t)lba * sector;
    esp_err_t err = wl_erase_range(s_wl, addr, len);
    return err != ESP_OK ? err : wl_write(s_wl, addr, data, len);
}

int32_t __wrap_tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t offset, uint8_t *buffer, uint32_t bufsize)
{
    uint32_t sector = tinyusb_msc_storage_get_sector_size();
    /*
     * A partial return value would make this TinyUSB version repeat the rest at the wrong address,
     * so anything but whole sectors is refused.
     */
    if (offset != 0 || bufsize == 0 || bufsize % sector != 0 ||
        (uint64_t)lba + bufsize / sector > tinyusb_msc_storage_get_sector_count()) {
        return fail(lun, SENSE_BAD_REQUEST);
    }
    usb_msc_lock();
    esp_err_t err = ESP_ERR_INVALID_STATE;
    bool ours = tinyusb_msc_storage_in_use_by_usb_host();
    if (ours) {
        if (!s_unflushed) {
            s_lost = false; /* left over from a command that ended long ago */
        }
        s_unflushed = true;
        err = write_sectors(lba, buffer, bufsize, sector);
        s_last_write_ms = MAX(now_ms(), 1);
    }
    usb_msc_unlock();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "write of %lu B at sector %lu: %s", (unsigned long)bufsize, (unsigned long)lba,
                 esp_err_to_name(err));
        return fail(lun, ours ? SENSE_WRITE_FAULT : SENSE_NOT_PRESENT);
    }
    return (int32_t)bufsize;
}

/* esp_tinyusb reports a failed read as 0, which TinyUSB takes as "ask again" for ever. */
int32_t __wrap_tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset, void *buffer, uint32_t bufsize)
{
    bool ours = tinyusb_msc_storage_in_use_by_usb_host();
    int32_t n = __real_tud_msc_read10_cb(lun, lba, offset, buffer, bufsize);
    if (n != 0 || bufsize == 0) {
        return n;
    }
    /* It also fails while the drive is mounted here, which the host must not take for a bad disk. */
    ours = ours && tinyusb_msc_storage_in_use_by_usb_host();
    return fail(lun, ours ? SENSE_READ_ERROR : SENSE_NOT_PRESENT);
}

static bool flush(void)
{
    if (!s_unflushed) {
        return true;
    }
    s_unflushed = false;
    bool lost = s_lost;
    s_lost = false;
    return flash_wrap_flush() == ESP_OK && !lost;
}

int32_t __wrap_tud_msc_scsi_cb(uint8_t lun, uint8_t const scsi_cmd[16], void *buffer, uint16_t bufsize)
{
    if (scsi_cmd[0] == SCSI_SYNC_CACHE_10 || scsi_cmd[0] == SCSI_SYNC_CACHE_16) {
        return flush() ? 0 : fail(lun, SENSE_WRITE_FAULT);
    }
    return __real_tud_msc_scsi_cb(lun, scsi_cmd, buffer, bufsize);
}

/*
 * TinyUSB has no callback between the end of a command's data and its status, so the status packet
 * is recognised on its way out: what the command (or an eject) left buffered goes to flash first,
 * and the host is told if that fails. It also restores the reason for a failure, which TinyUSB
 * overwrites with "medium not present". If a TinyUSB update stops matching, the flush still
 * happens in tud_msc_write10_complete_cb().
 */
bool __wrap_usbd_edpt_xfer(uint8_t rhport, uint8_t ep_addr, uint8_t *buffer, uint16_t total_bytes, bool is_isr)
{
    if (!is_isr && (ep_addr & 0x80) && total_bytes == CSW_LEN && buffer && memcmp(buffer, "USBS", 4) == 0) {
        if (!flush()) {
            buffer[CSW_STATUS] = MSC_CSW_STATUS_FAILED;
            s_sense = SENSE_WRITE_FAULT;
        }
        if (buffer[CSW_STATUS] != MSC_CSW_STATUS_PASSED && s_sense.key) {
            tud_msc_set_sense(0, s_sense.key, s_sense.asc, 0);
        }
        s_sense = (sense_t){0};
    }
    return __real_usbd_edpt_xfer(rhport, ep_addr, buffer, total_bytes, is_isr);
}

void tud_msc_write10_complete_cb(uint8_t lun)
{
    (void)lun;
    flush();
}

/* The host stops talking: nothing should wait in RAM for it to come back. */
void tud_suspend_cb(bool remote_wakeup_en)
{
    (void)remote_wakeup_en;
    flush();
}
