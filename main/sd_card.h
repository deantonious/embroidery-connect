/*
 * The TF card below the file system: bringing it up reliably, naming an unreadable one, formatting
 * it on request and leaving it in a clean state before a restart. Only on boards with a slot.
 */
#pragma once
#include "board.h"

#if BOARD_HAS_SDMMC
#include "esp_err.h"
#include "sdmmc_cmd.h"
#include "card_fs.h"

/*
 * Brings up the host and the card, retrying a card that answers but won't start, and slows the bus
 * down when no data comes through.
 * ESP_OK; ESP_ERR_NOT_FOUND when no card answers (quick); any other error when there is a card
 * that can't be used (gives up after about 10 s). The host is off again after a failure.
 */
esp_err_t sd_card_init(sdmmc_card_t *card);
/* Only reads. */
card_fs_t sd_card_classify(sdmmc_card_t *card);
/*
 * Erases the card: an MBR with one FAT32 partition (FAT16 on tiny cards). Nothing else may use the
 * card meanwhile, and the caller decides whether erasing it is allowed.
 */
esp_err_t sd_card_format(sdmmc_card_t *card);
/* Waits for the card to finish, resets it and switches the host off. */
void sd_card_shutdown(sdmmc_card_t *card);
/* Development: reads one sector over the given bus (width 0: as it is) and reports every error as JSON. */
void sd_card_test(sdmmc_card_t *card, int width, int freq_khz, uint32_t lba, char *out, size_t size);
#endif
