#pragma once

#include <stdint.h>

/*
 * Clears the "not closed cleanly" flag of a FAT12/16/32 volume, superfloppy or in an MBR partition,
 * but only after checking that the volume is consistent. Nothing is ever repaired.
 */

#define FAT_CHECK_BITMAP_MAX (24u * 1024u)

typedef enum {
    FAT_CHECK_NOT_DIRTY, /* nothing written */
    FAT_CHECK_CLEARED,
    FAT_CHECK_DAMAGED,   /* the flags are left alone */
    FAT_CHECK_SKIPPED,   /* could not be checked; nothing written */
    FAT_CHECK_IO_ERROR,
} fat_check_result_t;

/* Sectors are 512 bytes. The callbacks return 0 on success. */
typedef struct {
    int (*read)(void *ctx, uint32_t lba, void *buf, uint32_t count);
    int (*write)(void *ctx, uint32_t lba, const void *buf, uint32_t count);
    int (*sync)(void *ctx);        /* optional: makes the writes so far permanent */
    uint32_t (*now_ms)(void *ctx); /* optional, needed for budget_ms */
    void *ctx;
    uint32_t budget_ms;            /* for the check; 0: no limit */
    uint32_t max_bitmap;           /* bytes; 0: FAT_CHECK_BITMAP_MAX */
    const char **reason;           /* optional: set to a few words for the log, or NULL */
} fat_check_io_t;

/*
 * sectors is the size of the whole drive. The caller must be the only user of the drive for the
 * duration, with nothing of the file system cached that a later write could put back.
 */
fat_check_result_t fat_check_clear_dirty(const fat_check_io_t *io, uint32_t sectors);
