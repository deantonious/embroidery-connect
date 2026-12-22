#include "sd_card.h"

#if BOARD_HAS_SDMMC

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/sdmmc_host.h"
#include "diskio_impl.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "ff.h"
#include "sd_protocol_defs.h"

static const char *TAG = "sd_card";

#define SECTOR        512
#define GIVE_UP_US    (9 * 1000 * 1000)
#define SEEN_MAGIC    0x5D5EE4u
#define TABLE_SECTORS 34 /* MBR, GPT header and entries; the backup GPT is as long, at the end */

/*
 * Survives a restart, not a power cut: a card that answered before a reset and is silent after it is
 * stuck (the reset does not power it off), which is not the same as an empty slot.
 */
static RTC_NOINIT_ATTR uint32_t s_seen;
static bool s_answered;

/* Any response at all, however unwelcome, means there is a card in the slot. */
static esp_err_t transaction(int slot, sdmmc_command_t *cmd)
{
    esp_err_t err = sdmmc_host_do_transaction(slot, cmd);
    if (err == ESP_OK && (cmd->flags & SCF_RSP_PRESENT) && cmd->error != ESP_ERR_TIMEOUT) {
        s_answered = true;
    }
    return err;
}

static esp_err_t init_once(sdmmc_card_t *card, int width, int freq_khz)
{
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = freq_khz;
    host.do_transaction = transaction;
    if (width == 1) {
        host.flags &= ~(SDMMC_HOST_FLAG_4BIT | SDMMC_HOST_FLAG_8BIT);
    }
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = width;
    slot.clk = BOARD_SD_CLK;
    slot.cmd = BOARD_SD_CMD;
    slot.d0 = BOARD_SD_D0;
    slot.d1 = BOARD_SD_D1;
    slot.d2 = BOARD_SD_D2;
    slot.d3 = BOARD_SD_D3;
    slot.cd = SDMMC_SLOT_NO_CD;
    slot.wp = SDMMC_SLOT_NO_WP;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    esp_err_t err = sdmmc_host_init();
    if (err != ESP_OK) {
        return err;
    }
    err = sdmmc_host_init_slot(host.slot, &slot);
    if (err == ESP_OK) {
        err = sdmmc_card_init(&host, card);
    }
    if (err == ESP_OK && card->csd.sector_size != SECTOR) {
        err = ESP_ERR_NOT_SUPPORTED;
    }
    if (err != ESP_OK) {
        sdmmc_host_deinit();
    }
    return err;
}

/* Changes the bus of a running card: a restart of the card is what some of them do not survive. */
static esp_err_t set_bus(sdmmc_card_t *card, int width, int freq_khz)
{
    int slot = card->host.slot;
    /* A read that failed may have left the card sending. */
    sdmmc_command_t halt = {.opcode = MMC_STOP_TRANSMISSION, .flags = SCF_CMD_AC | SCF_RSP_R1B, .timeout_ms = 200};
    card->host.do_transaction(slot, &halt);

    sdmmc_command_t app = {.opcode = MMC_APP_CMD, .arg = MMC_ARG_RCA(card->rca), .flags = SCF_CMD_AC | SCF_RSP_R1, .timeout_ms = 200};
    sdmmc_command_t bus = {.opcode = SD_APP_SET_BUS_WIDTH, .arg = width == 4 ? SD_ARG_BUS_WIDTH_4 : SD_ARG_BUS_WIDTH_1,
                           .flags = SCF_CMD_AC | SCF_RSP_R1, .timeout_ms = 200};
    esp_err_t err = card->host.do_transaction(slot, &app);
    err = err != ESP_OK ? err : app.error;
    if (err == ESP_OK) {
        err = card->host.do_transaction(slot, &bus);
        err = err != ESP_OK ? err : bus.error;
    }
    if (err == ESP_OK) {
        err = card->host.set_bus_width(slot, width);
    }
    if (err == ESP_OK) {
        err = card->host.set_card_clk(slot, freq_khz);
    }
    if (err == ESP_OK) {
        card->log_bus_width = width == 4 ? 2 : 0;
        card->max_freq_khz = freq_khz;
        card->host.get_real_freq(slot, &card->real_freq_khz);
    }
    return err;
}

/* One bad sector says nothing about the bus, so another one, well away from it, gets a say. */
static esp_err_t try_reading(sdmmc_card_t *card, void *buf)
{
    esp_err_t err = sdmmc_read_sectors(card, buf, 0, 1);
    return err == ESP_OK ? ESP_OK : sdmmc_read_sectors(card, buf, card->csd.capacity / 2, 1);
}

/* A card can start and still not deliver data at full speed, or over all four lines. */
static esp_err_t settle_bus(sdmmc_card_t *card)
{
    static const struct {
        int width, freq_khz;
    } slower[] = {{4, 10000}, {4, 4000}, {1, SDMMC_FREQ_DEFAULT}, {1, 4000}, {1, SDMMC_FREQ_PROBING}};
    uint8_t *buf = heap_caps_malloc(SECTOR, MALLOC_CAP_DMA);
    if (!buf) {
        return ESP_OK;
    }
    esp_err_t err = try_reading(card, buf);
    for (size_t i = 0; err != ESP_OK && i < sizeof(slower) / sizeof(slower[0]); i++) {
        ESP_LOGW(TAG, "no data (%s), trying %d-bit, %d kHz", esp_err_to_name(err), slower[i].width, slower[i].freq_khz);
        err = set_bus(card, slower[i].width, slower[i].freq_khz);
        if (err == ESP_OK) {
            err = try_reading(card, buf);
        }
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "no data at any speed (%s)", esp_err_to_name(err));
    }
    free(buf);
    return err;
}

#if CONFIG_EC_DEV_DOWNLOAD_ROUTE
void sd_card_test(sdmmc_card_t *card, int width, int freq_khz, uint32_t lba, char *out, size_t size)
{
    uint8_t *buf = heap_caps_calloc(1, SECTOR, MALLOC_CAP_DMA);
    if (!buf) {
        return;
    }
    esp_err_t bus = width ? set_bus(card, width, freq_khz) : ESP_OK;
    sdmmc_command_t st = {.opcode = MMC_SEND_STATUS, .arg = MMC_ARG_RCA(card->rca), .flags = SCF_CMD_AC | SCF_RSP_R1, .timeout_ms = 200};
    card->host.do_transaction(card->host.slot, &st);
    uint32_t before = st.response[0];
    esp_err_t err = sdmmc_read_sectors(card, buf, lba, 1);
    sdmmc_command_t rd = {.opcode = MMC_READ_BLOCK_SINGLE, .arg = lba, .flags = SCF_CMD_ADTC | SCF_CMD_READ | SCF_RSP_R1,
                          .blklen = SECTOR, .data = buf, .datalen = SECTOR, .buflen = SECTOR, .timeout_ms = 1000};
    esp_err_t raw = card->host.do_transaction(card->host.slot, &rd);
    st.error = 0;
    card->host.do_transaction(card->host.slot, &st);
    snprintf(out, size,
             "{\"name\":\"%.7s\",\"mfg\":%d,\"oem\":%d,\"rev\":%d,\"date\":%d,\"sectors\":%d,\"width\":%d,\"khz\":%d,"
             "\"bus\":\"%s\",\"read\":\"%s\",\"cmd17\":\"%s\",\"cmd17err\":\"%s\",\"r1\":\"%08lx\","
             "\"statusBefore\":\"%08lx\",\"statusAfter\":\"%08lx\",\"data\":\"%02x%02x%02x%02x..%02x%02x\"}",
             card->cid.name, card->cid.mfg_id, card->cid.oem_id, card->cid.revision, card->cid.date, card->csd.capacity,
             1 << card->log_bus_width, card->real_freq_khz, esp_err_to_name(bus), esp_err_to_name(err), esp_err_to_name(raw),
             esp_err_to_name(rd.error), (unsigned long)rd.response[0], (unsigned long)before, (unsigned long)st.response[0],
             buf[0], buf[1], buf[2], buf[3], buf[510], buf[511]);
    free(buf);
}
#endif

esp_err_t sd_card_init(sdmmc_card_t *card)
{
    static const struct {
        int width, freq_khz, pause_ms;
    } tries[] = {
        {4, SDMMC_FREQ_DEFAULT, 0},
        {4, SDMMC_FREQ_DEFAULT, 200},
        {4, 10000, 500},
        {1, 10000, 500},
    };
    bool was_seen = esp_reset_reason() != ESP_RST_POWERON && s_seen == SEEN_MAGIC;
    if (!was_seen) {
        s_seen = 0;
    }
    int64_t start = esp_timer_get_time();
    s_answered = false;
    esp_err_t err = ESP_FAIL;
    for (size_t i = 0; i < sizeof(tries) / sizeof(tries[0]); i++) {
        /* A silent slot gets one more chance and no longer. */
        if ((i >= 2 && !s_answered && !was_seen) || esp_timer_get_time() - start > GIVE_UP_US) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(tries[i].pause_ms));
        err = init_once(card, tries[i].width, tries[i].freq_khz);
        if (err == ESP_OK) {
            s_seen = SEEN_MAGIC;
            err = settle_bus(card);
            if (err != ESP_OK) {
                sd_card_shutdown(card);
            }
            return err == ESP_ERR_NOT_FOUND ? ESP_FAIL : err;
        }
        ESP_LOGW(TAG, "attempt %u (%d-bit, %d kHz): %s", (unsigned)i + 1, tries[i].width, tries[i].freq_khz,
                 esp_err_to_name(err));
    }
    if (!s_answered && !was_seen) {
        return ESP_ERR_NOT_FOUND;
    }
    s_seen = SEEN_MAGIC;
    return err == ESP_ERR_NOT_FOUND ? ESP_FAIL : err;
}

static int read_sector(void *ctx, uint32_t lba, void *buf)
{
    return sdmmc_read_sectors(ctx, buf, lba, 1);
}

card_fs_t sd_card_classify(sdmmc_card_t *card)
{
    uint8_t *buf = heap_caps_malloc(SECTOR, MALLOC_CAP_DMA);
    if (!buf) {
        return CARD_FS_READ_ERROR;
    }
    card_fs_t fs = card_fs_classify(read_sector, card, card->csd.capacity, buf);
    free(buf);
    return fs;
}

/*
 * f_mkfs would start the partition at sector 63. So it formats a "drive" that begins where the
 * partition should, without a partition table, and the table is written here.
 */
static struct {
    sdmmc_card_t *card;
    uint32_t start, sectors, writes;
} s_part;

static DSTATUS part_status(BYTE pdrv)
{
    return 0;
}

static DRESULT part_read(BYTE pdrv, BYTE *buf, DWORD sector, UINT count)
{
    return sdmmc_read_sectors(s_part.card, buf, s_part.start + sector, count) == ESP_OK ? RES_OK : RES_ERROR;
}

static DRESULT part_write(BYTE pdrv, const BYTE *buf, DWORD sector, UINT count)
{
    /* The boot sector and its FAT32 backup name the partition's start. */
    if ((sector == 0 || sector == 6) && buf[0] == 0xEB && buf[510] == 0x55 && buf[511] == 0xAA) {
        uint8_t *hidden = (uint8_t *)buf + 28;
        for (int i = 0; i < 4; i++) {
            hidden[i] = (uint8_t)(s_part.start >> (8 * i));
        }
    }
    /* A big card takes minutes: let the idle tasks, which the watchdog checks, run. */
    if (++s_part.writes % 32 == 0) {
        vTaskDelay(1);
    }
    return sdmmc_write_sectors(s_part.card, buf, s_part.start + sector, count) == ESP_OK ? RES_OK : RES_ERROR;
}

static DRESULT part_ioctl(BYTE pdrv, BYTE cmd, void *buf)
{
    switch (cmd) {
    case CTRL_SYNC:
        return RES_OK;
    case GET_SECTOR_COUNT:
        *(DWORD *)buf = s_part.sectors;
        return RES_OK;
    case GET_SECTOR_SIZE:
        *(WORD *)buf = SECTOR;
        return RES_OK;
    default:
        return RES_ERROR;
    }
}

static esp_err_t zero_sectors(sdmmc_card_t *card, uint32_t lba, uint32_t count, void *work, size_t work_size)
{
    memset(work, 0, work_size);
    while (count > 0) {
        uint32_t n = count < work_size / SECTOR ? count : work_size / SECTOR;
        esp_err_t err = sdmmc_write_sectors(card, work, lba, n);
        if (err != ESP_OK) {
            return err;
        }
        lba += n;
        count -= n;
    }
    return ESP_OK;
}

static esp_err_t write_mbr(sdmmc_card_t *card, uint8_t type, uint8_t *sector)
{
    memset(sector, 0, SECTOR);
    uint8_t *entry = sector + 446;
    /* The CHS fields hold the "use the LBA values" filler. */
    memcpy(entry + 1, "\xfe\xff\xff", 3);
    entry[4] = type;
    memcpy(entry + 5, "\xfe\xff\xff", 3);
    for (int i = 0; i < 4; i++) {
        entry[8 + i] = (uint8_t)(s_part.start >> (8 * i));
        entry[12 + i] = (uint8_t)(s_part.sectors >> (8 * i));
    }
    sector[510] = 0x55;
    sector[511] = 0xAA;
    return sdmmc_write_sectors(card, sector, 0, 1);
}

esp_err_t sd_card_format(sdmmc_card_t *card)
{
    uint32_t total = card->csd.capacity;
    uint64_t bytes = (uint64_t)total * SECTOR;
    /* 4 MB, the usual alignment of SD cards; 1 MB where that would be a noticeable share. */
    uint32_t start = total >= (1u << 20) ? 8192 : 2048;
    if (total < start * 4) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    BYTE format = bytes < 512ull << 20 ? FM_FAT : FM_FAT32;
    DWORD cluster = format == FM_FAT ? 0 : bytes < 7ull << 30 ? 4096 : 32768;

    size_t work_size = 32 * 1024;
    uint8_t *work = NULL;
    while (!work && work_size >= 4096) {
        work = heap_caps_malloc(work_size, MALLOC_CAP_DMA);
        work_size = work ? work_size : work_size / 2;
    }
    BYTE pdrv = 0xFF;
    if (!work || ff_diskio_get_drive(&pdrv) != ESP_OK) {
        free(work);
        return ESP_ERR_NO_MEM;
    }
    s_part.card = card;
    s_part.start = start;
    s_part.sectors = total - start;
    s_part.writes = 0;
    static const ff_diskio_impl_t impl = {
        .init = part_status,
        .status = part_status,
        .read = part_read,
        .write = part_write,
        .ioctl = part_ioctl,
    };
    ff_diskio_register(pdrv, &impl);

    /* The old tables go first, so that an interrupted format leaves a plainly blank card. */
    esp_err_t err = zero_sectors(card, 0, TABLE_SECTORS, work, work_size);
    if (err == ESP_OK) {
        err = zero_sectors(card, total - (TABLE_SECTORS - 1), TABLE_SECTORS - 1, work, work_size);
    }
    if (err == ESP_OK) {
        char drv[3] = {(char)('0' + pdrv), ':', 0};
        MKFS_PARM opt = {(BYTE)(format | FM_SFD), 2, start, 0, cluster};
        FRESULT r = f_mkfs(drv, &opt, work, work_size);
        if (r == FR_MKFS_ABORTED) {
            opt.au_size = 0; /* let FatFs choose a cluster size that fits this card */
            r = f_mkfs(drv, &opt, work, work_size);
        }
        if (r != FR_OK) {
            ESP_LOGE(TAG, "f_mkfs failed (%d)", (int)r);
            err = ESP_FAIL;
        }
    }
    if (err == ESP_OK) {
        err = sdmmc_read_sectors(card, work, start, 1);
    }
    if (err == ESP_OK) {
        /* FAT32 has no 16-bit FAT length; the partition types are the LBA ones. */
        uint8_t type = work[22] == 0 && work[23] == 0 ? 0x0C : memcmp(work + 54, "FAT12", 5) == 0 ? 0x01 : 0x0E;
        err = write_mbr(card, type, work);
    }
    ff_diskio_unregister(pdrv);
    free(work);
    return err;
}

void sd_card_shutdown(sdmmc_card_t *card)
{
    /* A write the card is still programming gets up to a second to finish. */
    for (int i = 0; i < 100 && sdmmc_get_status(card) != ESP_OK; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    sdmmc_command_t idle = {
        .opcode = MMC_GO_IDLE_STATE,
        .flags = SCF_CMD_BC | SCF_RSP_R0,
        .timeout_ms = 100,
    };
    card->host.do_transaction(card->host.slot, &idle);
    sdmmc_host_deinit();
}

#endif
