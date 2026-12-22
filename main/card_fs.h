/*
 * Names what is on a card whose volume FatFs could not mount, by reading its first sectors.
 * Free of ESP-IDF includes so that it can be tested on a PC.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef enum {
    CARD_FS_NONE, /* nothing recognisable */
    CARD_FS_FAT,  /* looks like FAT, so it is damaged */
    CARD_FS_EXFAT,
    CARD_FS_NTFS,
    CARD_FS_GPT, /* a GPT partition table, which the firmware's FatFs cannot follow */
    CARD_FS_READ_ERROR,
} card_fs_t;

/* Reads one 512-byte sector into buf; returns 0 on success. */
typedef int (*card_read_fn)(void *ctx, uint32_t lba, void *buf);

/* buf is a 512-byte work area. Only reads. */
card_fs_t card_fs_classify(card_read_fn read, void *ctx, uint32_t sectors, uint8_t *buf);
/* The name /api/status and the web page use. */
const char *card_fs_name(card_fs_t fs);
