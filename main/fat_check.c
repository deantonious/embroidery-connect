#include "fat_check.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#define SS          512u
#define CHUNK       8u /* sectors per read of the FAT and of directories */
#define MAX_DEPTH   64
#define MAX_PASSES  64u
#define MIN_BITMAP  64u
#define DIR_BYTES   (2u * 1024u * 1024u) /* the FAT limit for one directory */
#define NONE        UINT32_MAX

typedef struct {
    uint32_t first;  /* 0: the fixed root of FAT12/16 */
    uint32_t clus;
    uint32_t index;  /* entry within clus, or within the fixed root */
    uint32_t seen;   /* entries seen in this directory, up to 2 */
} level_t;

typedef struct {
    const fat_check_io_t *io;
    uint32_t sectors, start_ms;
    bool timed;
    fat_check_result_t result; /* why a step returned false */
    const char *reason;

    /* volume */
    uint32_t base, fat_lba, fat_size, nfats, root_lba, root_entries, root_clus, data_lba, spc;
    uint32_t clusters;
    int bits;

    uint32_t fat_tag, dir_tag, dir_count;
    uint8_t *fat, *buf, *map;
    uint32_t win_lo, win_len; /* clusters covered by map */
    uint32_t claimed;
    level_t level[MAX_DEPTH];
} fsck_t;

static uint32_t le16(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8; }
static uint32_t le32(const uint8_t *p) { return le16(p) | le16(p + 2) << 16; }

static bool stop(fsck_t *f, fat_check_result_t result, const char *reason)
{
    f->result = result;
    f->reason = reason;
    return false;
}

static bool damaged(fsck_t *f, const char *reason)
{
    return stop(f, FAT_CHECK_DAMAGED, reason);
}

static bool in_time(fsck_t *f)
{
    if (f->timed && f->io->now_ms(f->io->ctx) - f->start_ms > f->io->budget_ms) {
        return stop(f, FAT_CHECK_SKIPPED, "time budget used up");
    }
    return true;
}

static bool rd(fsck_t *f, uint32_t lba, void *buf, uint32_t count)
{
    if (lba >= f->sectors || count > f->sectors - lba) {
        return damaged(f, "points past the end of the drive");
    }
    if (!in_time(f)) {
        return false;
    }
    return f->io->read(f->io->ctx, lba, buf, count) == 0 ||
           stop(f, FAT_CHECK_IO_ERROR, "read failed");
}

static bool is_bpb(const uint8_t *s)
{
    return (s[0] == 0xEB || s[0] == 0xE9) && le16(s + 11) == SS && s[13] != 0 &&
           (s[13] & (s[13] - 1)) == 0 && le16(s + 14) != 0 && (s[16] == 1 || s[16] == 2);
}

/* Leaves the boot sector of the volume in s. */
static bool find_volume(fsck_t *f, uint8_t *s)
{
    if (!rd(f, 0, s, 1)) {
        return false;
    }
    uint32_t limit = f->sectors;
    if (!is_bpb(s)) {
        if (s[510] != 0x55 || s[511] != 0xAA) {
            return stop(f, FAT_CHECK_SKIPPED, "no FAT volume");
        }
        uint32_t start = 0, size = 0;
        for (int i = 0; i < 4 && !start; i++) {
            const uint8_t *e = s + 446 + 16 * i;
            uint8_t type = e[4];
            if ((e[0] == 0 || e[0] == 0x80) &&
                (type == 0x01 || type == 0x04 || type == 0x06 || type == 0x0B || type == 0x0C || type == 0x0E)) {
                start = le32(e + 8);
                size = le32(e + 12);
            }
        }
        if (!start || start >= f->sectors || size > f->sectors - start) {
            return stop(f, FAT_CHECK_SKIPPED, "no FAT partition");
        }
        f->base = start;
        limit = size;
        if (!rd(f, start, s, 1)) {
            return false;
        }
        if (!is_bpb(s)) {
            return stop(f, FAT_CHECK_SKIPPED, "no FAT boot sector");
        }
    }
    if (s[510] != 0x55 || s[511] != 0xAA || (s[21] != 0xF0 && s[21] < 0xF8)) {
        return stop(f, FAT_CHECK_SKIPPED, "bad boot sector");
    }

    f->spc = s[13];
    f->nfats = s[16];
    uint32_t reserved = le16(s + 14);
    f->root_entries = le16(s + 17);
    uint32_t total = le16(s + 19) ? le16(s + 19) : le32(s + 32);
    bool fat32 = le16(s + 22) == 0;
    f->fat_size = fat32 ? le32(s + 36) : le16(s + 22);
    if (total > limit) {
        return damaged(f, "volume larger than its partition");
    }
    if (f->fat_size == 0 || f->fat_size > total || f->root_entries % 16 != 0 ||
        (f->root_entries == 0) != fat32) {
        return stop(f, FAT_CHECK_SKIPPED, "unsupported layout");
    }
    uint64_t data = reserved + (uint64_t)f->nfats * f->fat_size + f->root_entries / 16;
    if (data >= total) {
        return stop(f, FAT_CHECK_SKIPPED, "unsupported layout");
    }
    f->clusters = (total - (uint32_t)data) / f->spc;
    f->bits = f->clusters < 4085 ? 12 : f->clusters < 65525 ? 16 : 32;
    if (f->clusters == 0 || f->clusters > 0x0FFFFFF4u || (f->bits == 32) != fat32) {
        return stop(f, FAT_CHECK_SKIPPED, "unsupported layout");
    }
    if (((uint64_t)f->clusters + 2) * f->bits > (uint64_t)f->fat_size * SS * 8) {
        return damaged(f, "FAT too small for the volume");
    }
    f->fat_lba = f->base + reserved;
    f->root_lba = f->fat_lba + f->nfats * f->fat_size;
    f->data_lba = f->base + (uint32_t)data;
    if (fat32) {
        /* mirroring switched off, or a newer version of the format */
        if ((s[40] & 0x80) || le16(s + 42) != 0) {
            return stop(f, FAT_CHECK_SKIPPED, "unsupported FAT32 options");
        }
        f->root_clus = le32(s + 44);
        if (f->root_clus < 2 || f->root_clus >= f->clusters + 2) {
            return damaged(f, "bad root cluster");
        }
    }
    return true;
}

static uint32_t clean_bit(const fsck_t *f) { return f->bits == 16 ? 0x8000u : 0x08000000u; }
static uint32_t error_bit(const fsck_t *f) { return f->bits == 16 ? 0x4000u : 0x04000000u; }
static uint32_t boot_flag_at(const fsck_t *f) { return f->bits == 32 ? 65 : 37; }

/* FAT[1] in the first sector of a FAT (not used for FAT12). */
static uint32_t entry1(const fsck_t *f, const uint8_t *s)
{
    return f->bits == 16 ? le16(s + 2) : le32(s + 4) & 0x0FFFFFFF;
}

/* Bytes of one FAT that hold entries of this volume. */
static uint32_t fat_used(const fsck_t *f)
{
    return (uint32_t)((((uint64_t)f->clusters + 2) * f->bits + 7) / 8);
}

static bool check_copies(fsck_t *f)
{
    uint32_t used = fat_used(f);
    uint32_t sectors = (used + SS - 1) / SS;
    f->fat_tag = NONE;
    for (uint32_t at = 0; at < sectors; at += CHUNK) {
        uint32_t n = sectors - at < CHUNK ? sectors - at : CHUNK;
        uint32_t bytes = used - at * SS < n * SS ? used - at * SS : n * SS;
        if (!rd(f, f->fat_lba + at, f->fat, n)) {
            return false;
        }
        if (at == 0) {
            uint32_t ones = f->bits == 12 ? 0xFFFu : f->bits == 16 ? 0xFFFFu : 0x0FFFFFFFu;
            uint32_t e0 = f->bits == 12 ? le16(f->fat) & 0xFFF
                          : f->bits == 16 ? le16(f->fat) : le32(f->fat) & 0x0FFFFFFF;
            if (e0 < (ones & ~0xFFu)) {
                return damaged(f, "bad FAT header");
            }
        }
        for (uint32_t copy = 0; copy < f->nfats; copy++) {
            uint8_t *other = f->fat;
            if (copy > 0) {
                other = f->buf;
                if (!rd(f, f->fat_lba + copy * f->fat_size + at, other, n)) {
                    return false;
                }
            }
            if (at == 0 && f->bits != 12) {
                uint32_t e = entry1(f, other);
                uint32_t flags = clean_bit(f) | error_bit(f);
                uint32_t ones = f->bits == 16 ? 0xFFFFu : 0x0FFFFFFFu;
                if (!(e & error_bit(f))) {
                    return damaged(f, "disk error flag set");
                }
                if ((e | flags) != ones) {
                    return damaged(f, "bad FAT header");
                }
            }
            if (copy > 0) {
                /* the flags in FAT[1] may differ between the copies */
                if (at == 0 && f->bits != 12) {
                    uint32_t size = f->bits / 8;
                    memcpy(other + size, f->fat + size, size);
                }
                if (memcmp(f->fat, other, bytes) != 0) {
                    return damaged(f, "FAT copies differ");
                }
            }
        }
    }
    return true;
}

static bool fat_byte(fsck_t *f, uint32_t offset, uint32_t *value)
{
    uint32_t tag = offset / (CHUNK * SS);
    if (tag != f->fat_tag) {
        uint32_t at = tag * CHUNK;
        uint32_t n = f->fat_size - at < CHUNK ? f->fat_size - at : CHUNK;
        f->fat_tag = NONE;
        if (!rd(f, f->fat_lba + at, f->fat, n)) {
            return false;
        }
        f->fat_tag = tag;
    }
    *value = f->fat[offset % (CHUNK * SS)];
    return true;
}

/* The FAT entry of a cluster in range. End of chain reads as NONE, a bad cluster as NONE - 1. */
static bool fat_get(fsck_t *f, uint32_t cluster, uint32_t *next)
{
    uint32_t offset = f->bits == 12 ? cluster + cluster / 2 : cluster * (f->bits / 8);
    uint32_t v = 0, b;
    for (int i = 0; i < (f->bits == 32 ? 4 : 2); i++) {
        if (!fat_byte(f, offset + i, &b)) {
            return false;
        }
        v |= b << (8 * i);
    }
    uint32_t bad;
    if (f->bits == 12) {
        v = cluster & 1 ? v >> 4 : v & 0xFFF;
        bad = 0xFF7;
    } else if (f->bits == 16) {
        bad = 0xFFF7;
    } else {
        v &= 0x0FFFFFFF;
        bad = 0x0FFFFFF7;
    }
    *next = v > bad ? NONE : v == bad ? NONE - 1 : v;
    return true;
}

/* Follows a whole chain of at most max clusters and marks those inside the window. */
static bool claim_chain(fsck_t *f, uint32_t cluster, uint32_t max, uint32_t *length)
{
    uint32_t n = 0;
    for (;;) {
        if (cluster < 2 || cluster - 2 >= f->clusters) {
            return damaged(f, "cluster out of range");
        }
        uint32_t i = cluster - 2 - f->win_lo;
        if (i < f->win_len) {
            if (f->map[i / 8] & (1u << (i % 8))) {
                return damaged(f, "cross-linked or looping chain");
            }
            f->map[i / 8] |= 1u << (i % 8);
        }
        if (++f->claimed > f->clusters) {
            return damaged(f, "cross-linked or looping chain");
        }
        if (++n > max) {
            return damaged(f, "chain longer than its size");
        }
        if ((n & 4095) == 0 && !in_time(f)) {
            return false;
        }
        uint32_t next;
        if (!fat_get(f, cluster, &next)) {
            return false;
        }
        if (next == NONE) {
            break;
        }
        if (next == 0) {
            return damaged(f, "chain runs into a free cluster");
        }
        if (next == NONE - 1) {
            return damaged(f, "chain runs into a bad cluster");
        }
        cluster = next;
    }
    *length = n;
    return true;
}

static bool dir_sector(fsck_t *f, uint32_t lba, uint32_t left, const uint8_t **data)
{
    if (f->dir_tag == NONE || lba < f->dir_tag || lba - f->dir_tag >= f->dir_count) {
        uint32_t n = left < CHUNK ? left : CHUNK;
        f->dir_tag = NONE;
        if (!rd(f, lba, f->buf, n)) {
            return false;
        }
        f->dir_tag = lba;
        f->dir_count = n;
    }
    *data = f->buf + (lba - f->dir_tag) * SS;
    return true;
}

static bool short_name_ok(const uint8_t *name)
{
    if (name[0] == ' ') {
        return false;
    }
    for (int i = 0; i < 11; i++) {
        uint8_t c = name[i];
        if (i == 0 && c == 0x05) {
            continue;
        }
        if (c < 0x20 || c == 0x7F || strchr("\"*+,./:;<=>?[\\]|", c)) {
            return false;
        }
    }
    return true;
}

static bool walk_tree(fsck_t *f)
{
    uint32_t cluster_bytes = f->spc * SS;
    uint32_t dir_max = DIR_BYTES / cluster_bytes ? DIR_BYTES / cluster_bytes : 1;
    uint32_t length;
    int depth = 0;

    f->claimed = 0;
    f->dir_tag = NONE;
    f->level[0] = (level_t){.first = f->root_clus, .clus = f->root_clus};
    if (f->bits == 32 && !claim_chain(f, f->root_clus, dir_max, &length)) {
        return false;
    }
    while (depth >= 0) {
        level_t *d = &f->level[depth];
        uint32_t lba, left;
        if (d->first == 0) {
            if (d->index >= f->root_entries) {
                depth--;
                continue;
            }
            lba = f->root_lba + d->index / 16;
            left = (f->root_entries - d->index + 15) / 16;
        } else {
            if (d->index >= f->spc * 16) {
                uint32_t next;
                if (!fat_get(f, d->clus, &next)) {
                    return false;
                }
                if (next == NONE) {
                    depth--;
                    continue;
                }
                d->clus = next; /* the chain was checked when the directory was found */
                d->index = 0;
            }
            lba = f->data_lba + (d->clus - 2) * f->spc + d->index / 16;
            left = f->spc - d->index / 16;
        }
        const uint8_t *sector;
        if (!dir_sector(f, lba, left, &sector)) {
            return false;
        }
        const uint8_t *e = sector + (d->index % 16) * 32;
        d->index++;

        uint32_t first = le16(e + 26) | (f->bits == 32 ? le16(e + 20) << 16 : 0);
        uint8_t attr = e[11];
        if (depth > 0 && d->seen < 2) {
            /* "." and "..", the latter with 0 for the root */
            uint32_t parent = depth > 1 ? f->level[depth - 1].first : 0;
            bool dotdot = d->seen == 1;
            bool target = dotdot ? first == parent || (depth == 1 && first == f->root_clus)
                                 : first == d->first;
            if (memcmp(e, dotdot ? "..         " : ".          ", 11) != 0 || !(attr & 0x10) || !target) {
                return damaged(f, "bad . or .. entry");
            }
            d->seen++;
            continue;
        }
        if (e[0] == 0) {
            depth--;
            continue;
        }
        if (e[0] == 0xE5 || (attr & 0x3F) == 0x0F) {
            continue;
        }
        if (attr & 0xC0) {
            return damaged(f, "bad directory entry");
        }
        if (attr & 0x08) {
            if (depth > 0 || (attr & 0x10) || first != 0 || le32(e + 28) != 0) {
                return damaged(f, "bad volume label");
            }
            continue;
        }
        if (!short_name_ok(e)) {
            return damaged(f, "bad file name");
        }
        uint32_t size = le32(e + 28);
        if (attr & 0x10) {
            if (size != 0) {
                return damaged(f, "folder with a size");
            }
            if (!claim_chain(f, first, dir_max, &length)) {
                return false;
            }
            if (depth + 1 >= MAX_DEPTH) {
                return stop(f, FAT_CHECK_SKIPPED, "folders too deep");
            }
            f->level[++depth] = (level_t){.first = first, .clus = first};
            continue;
        }
        uint32_t need = size / cluster_bytes + (size % cluster_bytes != 0);
        if (need == 0) {
            if (first != 0) {
                return damaged(f, "empty file with clusters");
            }
            continue;
        }
        if (!claim_chain(f, first, need, &length)) {
            return false;
        }
        if (length != need) {
            return damaged(f, "chain shorter than the file");
        }
    }
    return true;
}

static bool check_volume(fsck_t *f)
{
    f->fat = malloc(CHUNK * SS);
    f->buf = malloc(CHUNK * SS);
    if (!f->fat || !f->buf) {
        return stop(f, FAT_CHECK_SKIPPED, "no memory");
    }
    if (!check_copies(f)) {
        return false;
    }

    uint32_t limit = f->io->max_bitmap ? f->io->max_bitmap : FAT_CHECK_BITMAP_MAX;
    uint32_t bytes = f->clusters / 8 + 1;
    if (bytes > limit) {
        bytes = limit;
    }
    /* with little memory left, take a smaller map and more passes */
    while (!(f->map = malloc(bytes)) && bytes > MIN_BITMAP) {
        bytes /= 2;
    }
    if (!f->map) {
        return stop(f, FAT_CHECK_SKIPPED, "no memory");
    }
    uint32_t window = bytes * 8;
    if ((f->clusters - 1) / window >= MAX_PASSES) {
        return stop(f, FAT_CHECK_SKIPPED, "volume too large");
    }
    for (f->win_lo = 0; f->win_lo < f->clusters; f->win_lo += window) {
        f->win_len = window;
        memset(f->map, 0, bytes);
        if (!walk_tree(f)) {
            return false;
        }
    }
    return true;
}

static bool put(fsck_t *f, uint32_t lba, const uint8_t *s)
{
    const fat_check_io_t *io = f->io;
    if (io->write(io->ctx, lba, s, 1) != 0 || (io->sync && io->sync(io->ctx) != 0)) {
        return stop(f, FAT_CHECK_IO_ERROR, "write failed");
    }
    if (io->read(io->ctx, lba, f->buf, 1) != 0 || memcmp(f->buf, s, SS) != 0) {
        return stop(f, FAT_CHECK_IO_ERROR, "write did not stick");
    }
    return true;
}

/*
 * The order matters: the last FAT copy first, then the first FAT, then the boot sector. A volume
 * counts as dirty while the first FAT or the boot sector says so, so after an interruption anywhere
 * before the last write the next call sees it, checks again and finishes. A set flag that stays
 * behind only asks for a check of a volume that has just passed one.
 */
static bool clear_flags(fsck_t *f, uint8_t *s)
{
    f->timed = false; /* not to be given up half way */
    if (f->bits != 12) {
        for (uint32_t copy = f->nfats; copy-- > 0;) {
            uint32_t lba = f->fat_lba + copy * f->fat_size;
            if (!rd(f, lba, s, 1)) {
                return false;
            }
            if (entry1(f, s) & clean_bit(f)) {
                continue;
            }
            s[f->bits == 16 ? 3 : 7] |= f->bits == 16 ? 0x80 : 0x08;
            if (!put(f, lba, s)) {
                return false;
            }
        }
    }
    if (!rd(f, f->base, s, 1)) {
        return false;
    }
    if (s[boot_flag_at(f)] & 1) {
        s[boot_flag_at(f)] &= ~1u;
        if (!put(f, f->base, s)) {
            return false;
        }
    }
    return true;
}

static fat_check_result_t run(fsck_t *f, uint8_t *s)
{
    if (!find_volume(f, s)) {
        return f->result;
    }
    uint8_t boot_flags = s[boot_flag_at(f)];
    bool dirty = boot_flags & 1;
    if (!rd(f, f->fat_lba, s, 1)) {
        return f->result;
    }
    if (f->bits != 12 && !(entry1(f, s) & clean_bit(f))) {
        dirty = true;
    }
    if (!dirty) {
        return FAT_CHECK_NOT_DIRTY;
    }
    if (boot_flags & 2) {
        damaged(f, "disk error flag set");
        return f->result;
    }
    if (!check_volume(f) || !clear_flags(f, s)) {
        return f->result;
    }
    return FAT_CHECK_CLEARED;
}

fat_check_result_t fat_check_clear_dirty(const fat_check_io_t *io, uint32_t sectors)
{
    if (io->reason) {
        *io->reason = NULL;
    }
    fsck_t *f = calloc(1, sizeof(*f));
    uint8_t *s = malloc(SS);
    fat_check_result_t result = FAT_CHECK_SKIPPED;
    const char *reason = "no memory";
    if (f && s) {
        f->io = io;
        f->sectors = sectors;
        f->timed = io->now_ms && io->budget_ms;
        f->start_ms = f->timed ? io->now_ms(io->ctx) : 0;
        result = run(f, s);
        reason = f->reason;
    }
    if (io->reason) {
        *io->reason = reason;
    }
    if (f) {
        free(f->fat);
        free(f->buf);
        free(f->map);
    }
    free(f);
    free(s);
    return result;
}
