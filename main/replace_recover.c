#include "replace_recover.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "ff.h"

// FIL.flag bit that is private to ff.c: it makes f_sync write the directory entry.
#define FA_MODIFIED 0x40
#define DRIVE_MAX   4
// A folder of at most 95 bytes and one long name.
#define FULL_MAX    (DRIVE_MAX + 96 + sizeof(((FILINFO *)0)->fname))

// What a directory entry says. sect and at tell one entry from another.
typedef struct {
    bool found;
    LBA_t sect;
    const BYTE *at;
    DWORD cluster;
    FSIZE_t size;
} entry_t;

typedef struct {
    FIL file;
    FILINFO info;
    FF_DIR dir;
    char path[FULL_MAX];
    char folder[FULL_MAX];
    char temp[DRIVE_MAX + sizeof(REPLACE_TEMP_NAME)];
    char old[DRIVE_MAX + sizeof(REPLACE_OLD_NAME)];
} work_t;

static bool missing(FRESULT r)
{
    return r == FR_NO_FILE || r == FR_NO_PATH;
}

static bool exists(work_t *w, const char *path, bool *there)
{
    FRESULT r = f_stat(path, &w->info);
    *there = r == FR_OK;
    return r == FR_OK || missing(r);
}

// A folder reads as not found.
static bool look(work_t *w, const char *path, entry_t *e)
{
    memset(e, 0, sizeof(*e));
    FRESULT r = f_open(&w->file, path, FA_READ);
    if (r != FR_OK) {
        return missing(r);
    }
    *e = (entry_t){true, w->file.dir_sect, w->file.dir_ptr, w->file.obj.sclust, w->file.obj.objsize};
    return f_close(&w->file) == FR_OK;
}

// Removes an entry whose clusters belong to another one. Deleting it as it is would free them, so
// it is first written out as an empty file.
static bool detach(work_t *w, const char *path)
{
    // A computer may have marked it read-only.
    if (f_chmod(path, 0, AM_RDO) != FR_OK || f_open(&w->file, path, FA_READ | FA_WRITE) != FR_OK) {
        return false;
    }
    w->file.obj.sclust = 0;
    w->file.obj.objsize = 0;
    w->file.flag |= FA_MODIFIED;
    return f_close(&w->file) == FR_OK && f_unlink(path) == FR_OK;
}

// Gets rid of the entry at path if it is a second name for keeper's data, or if it is empty and
// the caller knows it to be a leftover.
static bool settle(work_t *w, const char *path, const entry_t *keeper, bool leftover_if_empty)
{
    entry_t e;
    if (!look(w, path, &e)) {
        return false;
    }
    if (!e.found || (e.sect == keeper->sect && e.at == keeper->at)) {
        return true;
    }
    if (e.cluster != 0) {
        return e.cluster != keeper->cluster || detach(w, path);
    }
    if (e.size == 0 && leftover_if_empty) {
        FRESULT r = f_unlink(path);
        return r == FR_OK || r == FR_DENIED;
    }
    return true;
}

// The short name FatFs keeps for one of our two hidden files, which shows when a cut removed only
// the long name.
static bool is_own_short_name(const char *name)
{
    size_t n = strlen(name);
    return (strncasecmp(name, "EC-REP~", 7) == 0 || strncasecmp(name, "EC-UPL~", 7) == 0) && n > 4 &&
           strcasecmp(name + n - 4, ".TMP") == 0;
}

// Looks through one folder for other names of keeper's data. FatFs renames by writing the new
// entry before removing the old one, and removes a long name before the short one, so a cut can
// leave the old file under a short name that no path here would guess.
static bool sweep(work_t *w, const char *folder, const entry_t *keeper, bool top)
{
    FRESULT r = f_opendir(&w->dir, folder);
    if (r != FR_OK) {
        return missing(r);
    }
    const char *slash = folder[strlen(folder) - 1] == '/' ? "" : "/";
    bool ok = true;
    while (ok) {
        ok = f_readdir(&w->dir, &w->info) == FR_OK;
        if (!ok || !w->info.fname[0]) {
            break;
        }
        const char *name = w->info.fname;
        bool empty_alias = w->info.fsize == 0 && strchr(name, '~') != NULL;
        bool own = top && is_own_short_name(name);
        if ((w->info.fattrib & AM_DIR) || (w->info.fsize != keeper->size && !empty_alias && !own)) {
            continue;
        }
        ok = snprintf(w->path, sizeof(w->path), "%s%s%s", folder, slash, name) < (int)sizeof(w->path) &&
             settle(w, w->path, keeper, empty_alias);
        entry_t e;
        // Still there and not shared: an old copy of which only the short name is left.
        if (ok && own && look(w, w->path, &e) && e.found && e.cluster != keeper->cluster) {
            ok = f_unlink(w->path) == FR_OK;
        }
    }
    return f_closedir(&w->dir) == FR_OK && ok;
}

// The folder of a drive-qualified path, "0:/" for one at the top.
static void folder_of(const char *path, char *out, size_t cap)
{
    const char *slash = strrchr(path, '/');
    const char *top = strchr(path, '/');
    int n = (int)(slash - path) + (slash == top);
    snprintf(out, cap, "%.*s", n, path);
}

// Removes every other name for the data of the file at path.
static bool keep_only(work_t *w, const char *path, const char *target, const char *source)
{
    entry_t keeper;
    if (!look(w, path, &keeper)) {
        return false;
    }
    if (!keeper.found) {
        return true;
    }
    bool ok = settle(w, w->old, &keeper, true) && settle(w, w->temp, &keeper, true);
    if (ok && source) {
        // Emptied by detach() and then cut off before it was deleted.
        ok = settle(w, source, &keeper, keeper.size > 0);
    }
    if (ok && source) {
        folder_of(source, w->folder, sizeof(w->folder));
        ok = sweep(w, w->folder, &keeper, false);
    }
    if (ok) {
        folder_of(target, w->folder, sizeof(w->folder));
        ok = sweep(w, w->folder, &keeper, false);
    }
    if (ok) {
        snprintf(w->folder, sizeof(w->folder), "%.*s/", (int)(strchr(target, '/') - target), target);
        ok = sweep(w, w->folder, &keeper, true);
    }
    return ok;
}

// A computer may have removed the folder since.
static void make_parents(work_t *w, const char *path)
{
    snprintf(w->path, sizeof(w->path), "%s", path);
    char *first = strchr(w->path, '/');
    for (char *c = first ? strchr(first + 1, '/') : NULL; c; c = strchr(c + 1, '/')) {
        *c = 0;
        f_mkdir(w->path);
        *c = '/';
    }
}

static bool restore(work_t *w, const char *target, bool upload)
{
    bool there, have_old, have_temp;
    if (!exists(w, target, &there) || !exists(w, w->old, &have_old) || !exists(w, w->temp, &have_temp)) {
        return false;
    }
    if (there) {
        return true;
    }
    // The new upload was complete in flash before the old file was touched.
    const char *from = have_old ? w->old : upload && have_temp ? w->temp : NULL;
    if (!from) {
        return true;
    }
    make_parents(w, target);
    return f_rename(from, target) == FR_OK;
}

bool replace_recover(const char *target, const char *source, int (*flush)(void *ctx), void *ctx)
{
    const char *top = strchr(target, '/');
    if (!top || top - target >= DRIVE_MAX) {
        return false;
    }
    // Zeroed, as an f_open that fails frees whatever the FIL's buffer pointer holds.
    work_t *w = calloc(1, sizeof(*w));
    if (!w) {
        return false;
    }
    int drive = (int)(top - target);
    snprintf(w->temp, sizeof(w->temp), "%.*s/%s", drive, target, REPLACE_TEMP_NAME);
    snprintf(w->old, sizeof(w->old), "%.*s/%s", drive, target, REPLACE_OLD_NAME);

    bool ok = restore(w, target, source == NULL) && keep_only(w, target, target, source);
    // A move that was rolled back halfway may have left two names on the source instead.
    ok = ok && (!source || keep_only(w, source, target, source));
    free(w);
    return flush(ctx) == 0 && ok;
}
