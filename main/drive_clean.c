#include "drive_clean.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "board.h"
#include "fat_check.h"
#include "flash_wrap.h"

#define SS          512
#define JOURNAL_NS  "drive_clean"
#define JOURNAL_KEY "sector"

static const char *TAG = "drive_clean";

/*
 * Rewriting a flash sector erases it first, and a power cut in between would lose the start of the
 * FAT or the boot sector. So the new contents go to NVS first, and the next start finishes the job.
 */
typedef struct {
    uint32_t lba;
    uint8_t data[SS];
} journal_t;

static wl_handle_t s_wl;
static sdmmc_card_t *s_card;

static esp_err_t journal_set(const journal_t *j)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(JOURNAL_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = j ? nvs_set_blob(h, JOURNAL_KEY, j, sizeof(*j)) : nvs_erase_key(h, JOURNAL_KEY);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static bool journal_get(journal_t *j)
{
    nvs_handle_t h;
    if (nvs_open(JOURNAL_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t size = sizeof(*j);
    esp_err_t err = nvs_get_blob(h, JOURNAL_KEY, j, &size);
    nvs_close(h);
    return err == ESP_OK && size == sizeof(*j);
}

static esp_err_t flash_write_sector(uint32_t lba, const void *data)
{
    esp_err_t err = wl_erase_range(s_wl, (size_t)lba * SS, SS);
    if (err == ESP_OK) {
        err = wl_write(s_wl, (size_t)lba * SS, data, SS);
    }
    esp_err_t flushed = flash_wrap_flush();
    return err != ESP_OK ? err : flushed;
}

/* An erased or half-programmed sector still has every 1 bit of what was being written. */
static bool cut_short(const uint8_t *now, const uint8_t *wanted)
{
    for (int i = 0; i < SS; i++) {
        if ((now[i] & wanted[i]) != wanted[i]) {
            return false;
        }
    }
    return memcmp(now, wanted, SS) != 0;
}

static void journal_replay(void)
{
    journal_t *j = malloc(sizeof(*j));
    uint8_t *now = malloc(SS);
    if (j && now && journal_get(j)) {
        esp_err_t err = wl_read(s_wl, (size_t)j->lba * SS, now, SS);
        if (err == ESP_OK && cut_short(now, j->data)) {
            ESP_LOGW(TAG, "finishing the interrupted write of sector %lu", (unsigned long)j->lba);
            err = flash_write_sector(j->lba, j->data);
        }
        if (err == ESP_OK) {
            err = journal_set(NULL);
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "journal: %s", esp_err_to_name(err));
        }
    }
    free(j);
    free(now);
}

void drive_clean_init(wl_handle_t wl, sdmmc_card_t *card)
{
    s_wl = wl;
    s_card = card;
    if (!card) {
        journal_replay();
    }
}

static int read_cb(void *ctx, uint32_t lba, void *buf, uint32_t count)
{
    (void)ctx;
#if BOARD_HAS_SDMMC
    if (s_card) {
        return sdmmc_read_sectors(s_card, buf, lba, count);
    }
#endif
    return wl_read(s_wl, (size_t)lba * SS, buf, (size_t)count * SS);
}

static int write_cb(void *ctx, uint32_t lba, const void *buf, uint32_t count)
{
    (void)ctx;
#if BOARD_HAS_SDMMC
    if (s_card) {
        return sdmmc_write_sectors(s_card, buf, lba, count);
    }
#endif
    if (count != 1) {
        return ESP_ERR_INVALID_ARG;
    }
    journal_t *j = malloc(sizeof(*j));
    if (!j) {
        return ESP_ERR_NO_MEM;
    }
    j->lba = lba;
    memcpy(j->data, buf, SS);
    esp_err_t err = journal_set(j);
    free(j);
    if (err != ESP_OK) {
        return err;
    }
    err = flash_write_sector(lba, buf);
    /* After a failed write the journal stays for the next start. */
    return err != ESP_OK ? err : journal_set(NULL);
}

static uint32_t now_ms_cb(void *ctx)
{
    (void)ctx;
    return (uint32_t)(esp_timer_get_time() / 1000);
}

void drive_clean(uint32_t sectors, uint32_t budget_ms)
{
    const char *reason = NULL;
    const fat_check_io_t io = {
        .read = read_cb,
        .write = write_cb,
        .now_ms = now_ms_cb,
        .budget_ms = budget_ms,
        .reason = &reason,
    };
    uint32_t start = now_ms_cb(NULL);
    fat_check_result_t r = fat_check_clear_dirty(&io, sectors);
    unsigned long ms = now_ms_cb(NULL) - start;
    switch (r) {
    case FAT_CHECK_NOT_DIRTY:
        break;
    case FAT_CHECK_CLEARED:
        ESP_LOGI(TAG, "drive was not closed cleanly but has no errors, mark cleared (%lu ms)", ms);
        break;
    default:
        ESP_LOGW(TAG, "drive was not closed cleanly, left as it is: %s (%lu ms)", reason ? reason : "?", ms);
        break;
    }
}
