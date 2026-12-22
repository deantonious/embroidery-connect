#include "card_fs.h"

#include <string.h>

#define PART_TABLE 446
#define PART_SIZE  16
#define GPT_MBR    0xEE

static uint32_t le32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static card_fs_t boot_sector(const uint8_t *s)
{
    if (memcmp(s + 3, "EXFAT   ", 8) == 0) {
        return CARD_FS_EXFAT;
    }
    if (memcmp(s + 3, "NTFS    ", 8) == 0) {
        return CARD_FS_NTFS;
    }
    unsigned bytes = s[11] | s[12] << 8, per_cluster = s[13], reserved = s[14] | s[15] << 8, fats = s[16];
    bool jump = s[0] == 0xEB || s[0] == 0xE9;
    bool fat = jump && s[510] == 0x55 && s[511] == 0xAA &&
               (bytes == 512 || bytes == 1024 || bytes == 2048 || bytes == 4096) && per_cluster != 0 &&
               (per_cluster & (per_cluster - 1)) == 0 && reserved != 0 && (fats == 1 || fats == 2);
    return fat ? CARD_FS_FAT : CARD_FS_NONE;
}

/* The first partition of a GPT disk; CARD_FS_GPT unless it holds something that can be named. */
static card_fs_t gpt(card_read_fn read, void *ctx, uint32_t sectors, uint8_t *buf)
{
    if (read(ctx, 1, buf) != 0) {
        return CARD_FS_READ_ERROR;
    }
    if (memcmp(buf, "EFI PART", 8) != 0 || le32(buf + 76) != 0 || le32(buf + 72) >= sectors) {
        return CARD_FS_GPT;
    }
    if (read(ctx, le32(buf + 72), buf) != 0) {
        return CARD_FS_READ_ERROR;
    }
    /* Windows puts a small reserved partition first, so look at all four entries of this sector. */
    uint32_t start[4];
    for (int i = 0; i < 4; i++) {
        const uint8_t *entry = buf + i * 128;
        start[i] = le32(entry + 36) == 0 ? le32(entry + 32) : 0;
    }
    for (int i = 0; i < 4; i++) {
        if (start[i] == 0 || start[i] >= sectors) {
            continue;
        }
        if (read(ctx, start[i], buf) != 0) {
            return CARD_FS_READ_ERROR;
        }
        card_fs_t found = boot_sector(buf);
        if (found == CARD_FS_EXFAT || found == CARD_FS_NTFS) {
            return found;
        }
    }
    return CARD_FS_GPT;
}

card_fs_t card_fs_classify(card_read_fn read, void *ctx, uint32_t sectors, uint8_t *buf)
{
    if (read(ctx, 0, buf) != 0) {
        return CARD_FS_READ_ERROR;
    }
    card_fs_t found = boot_sector(buf);
    if (found != CARD_FS_NONE || buf[510] != 0x55 || buf[511] != 0xAA) {
        return found;
    }
    uint8_t type[4];
    uint32_t start[4];
    for (int i = 0; i < 4; i++) {
        type[i] = buf[PART_TABLE + i * PART_SIZE + 4];
        start[i] = le32(buf + PART_TABLE + i * PART_SIZE + 8);
        if (type[i] == GPT_MBR) {
            return gpt(read, ctx, sectors, buf);
        }
    }
    for (int i = 0; i < 4; i++) {
        if (type[i] == 0 || start[i] == 0 || start[i] >= sectors) {
            continue;
        }
        if (read(ctx, start[i], buf) != 0) {
            return CARD_FS_READ_ERROR;
        }
        found = boot_sector(buf);
        if (found != CARD_FS_NONE) {
            return found;
        }
    }
    return CARD_FS_NONE;
}

const char *card_fs_name(card_fs_t fs)
{
    switch (fs) {
    case CARD_FS_FAT: return "damaged FAT";
    case CARD_FS_EXFAT: return "exFAT";
    case CARD_FS_NTFS: return "NTFS";
    case CARD_FS_GPT: return "GPT";
    case CARD_FS_READ_ERROR: return "read error";
    default: return "no file system";
    }
}
