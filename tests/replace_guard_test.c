/*
 * Power-cut test of main/replace_recover.c on a PC, against the IDF's own FatFs and a RAM disk. An
 * upload that replaces a file, a move over a file, and such a move being undone, are cut at every
 * sector write; recovery is then cut at every one of its own writes and run again. Run from the repository's top (Git Bash or
 * any sh; set IDF to your ESP-IDF):
 *
 *   IDF=${IDF_PATH:-C:/Espressif/esp-idf-v5.4.2}; F=$IDF/components/fatfs/src; gcc -O2 -w -Itests/stubs -Imain -I$F tests/replace_guard_test.c main/replace_recover.c $F/ff.c $F/ffunicode.c -o ${TMPDIR:-/tmp}/replace_guard_test && ${TMPDIR:-/tmp}/replace_guard_test
 *
 * Add -DWITHOUT_RECOVERY to see it fail without the recovery. One sector write is taken to be atomic,
 * and writes to reach the disk in the order issued, as main/flash_coalesce.c keeps them.
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ff.h"
#include "diskio.h"
#include "replace_recover.h"

#define SECTORS   384
#define SECTOR    512
#define OLD_LEN   1500
#define NEW_LEN   2300
#define MAX_FILES 64
#define TEMP_PATH "0:/" REPLACE_TEMP_NAME
#define OLD_PATH  "0:/" REPLACE_OLD_NAME

static BYTE g_disk[SECTORS * SECTOR];
static long g_left = -1; // sector writes until the power is cut; -1: never
static long g_writes;
static bool g_cut;
static FATFS g_fs;

PARTITION VolToPart[FF_VOLUMES] = {{0, 0}, {1, 0}};

DSTATUS ff_disk_initialize(BYTE pdrv) { return 0; }
DSTATUS ff_disk_status(BYTE pdrv) { return 0; }

DRESULT ff_disk_read(BYTE pdrv, BYTE *buf, DWORD sector, UINT count)
{
    memcpy(buf, g_disk + sector * SECTOR, (size_t)count * SECTOR);
    return RES_OK;
}

DRESULT ff_disk_write(BYTE pdrv, const BYTE *buf, DWORD sector, UINT count)
{
    for (UINT i = 0; i < count; i++) {
        if (g_left == 0) {
            g_cut = true;
            return RES_ERROR;
        }
        g_left -= g_left > 0;
        g_writes++;
        memcpy(g_disk + (sector + i) * SECTOR, buf + i * SECTOR, SECTOR);
    }
    return RES_OK;
}

DRESULT ff_disk_ioctl(BYTE pdrv, BYTE cmd, void *buf)
{
    if (cmd == GET_SECTOR_COUNT) {
        *(DWORD *)buf = SECTORS;
    } else if (cmd == GET_SECTOR_SIZE) {
        *(WORD *)buf = SECTOR;
    } else if (cmd == GET_BLOCK_SIZE) {
        *(DWORD *)buf = 1;
    }
    return RES_OK;
}

void *ff_memalloc(UINT size) { return malloc(size); }
void ff_memfree(void *p) { free(p); }
int ff_mutex_create(int vol) { return 1; }
void ff_mutex_delete(int vol) {}
int ff_mutex_take(int vol) { return 1; }
void ff_mutex_give(int vol) {}
DWORD get_fattime(void) { return (DWORD)(2026 - 1980) << 25 | 1 << 21 | 1 << 16; }

#define MUST(x) must((x), #x, __LINE__)
static void must(bool ok, const char *what, int line)
{
    if (!ok) {
        printf("setup failed at line %d: %s\n", line, what);
        exit(2);
    }
}

static void remount(void)
{
    f_mount(NULL, "0:", 0);
    g_left = -1;
    g_cut = false;
    MUST(f_mount(&g_fs, "0:", 1) == FR_OK);
}

static void fill_pattern(BYTE *buf, size_t len, unsigned seed)
{
    for (size_t i = 0; i < len; i++) {
        buf[i] = (BYTE)(seed * 37 + i * 7 + i / 251);
    }
}

static bool put(const char *path, const BYTE *data, UINT len)
{
    FIL f = {0}; // f_open frees a stale buffer pointer when it fails
    UINT n = 0;
    if (f_open(&f, path, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK) {
        return false;
    }
    bool ok = f_write(&f, data, len, &n) == FR_OK && n == len;
    return f_close(&f) == FR_OK && ok;
}

/* ---- the scenarios ---- */

// _BACK: the flush failed after the move, which then puts both files back.
typedef enum { UPLOAD, MOVE_SAME, MOVE_CROSS, MOVE_SAME_BACK, MOVE_CROSS_BACK, KINDS } kind_t;

static const struct {
    const char *folder, *other, *name, *moved;
} NAMES[] = {
    // Long names, whose entries can straddle a sector.
    {"Designs for the machine/", "Incoming from the phone/", "A rather long design name number one.pes",
     "Another long design name, the newer one.pes"},
    // Mixed case: a long name whose short form is the same name.
    {"", "New/", "Heart.pes", "Star.pes"},
    // Short names only.
    {"SUB/", "", "HEART.PES", "STAR.PES"},
};

typedef struct {
    kind_t kind;
    char target[128], source[128];
} scenario_t;

static BYTE g_old[OLD_LEN], g_new[NEW_LEN], g_stale[700];

// The drive before the operation. pad shifts where the directory entries fall.
static void set_up(scenario_t *s, kind_t kind, int names, int pad)
{
    static BYTE work[4096];
    g_left = -1;
    f_mount(NULL, "0:", 0);
    const MKFS_PARM opt = {FM_ANY | FM_SFD, 1, 0, 0, SECTOR};
    MUST(f_mkfs("0:", &opt, work, sizeof(work)) == FR_OK);
    remount();

    const char *folder = NAMES[names].folder;
    const char *other = kind == MOVE_CROSS || kind == MOVE_CROSS_BACK ? NAMES[names].other : folder;
    s->kind = kind;
    snprintf(s->target, sizeof(s->target), "0:/%s%s", folder, NAMES[names].name);
    snprintf(s->source, sizeof(s->source), "0:/%s%s", other, NAMES[names].moved);

    const char *dirs[] = {folder, other};
    for (int i = 0; i < 2; i++) {
        if (dirs[i][0]) {
            char dir[128];
            snprintf(dir, sizeof(dir), "0:/%.*s", (int)strlen(dirs[i]) - 1, dirs[i]);
            FRESULT r = f_mkdir(dir);
            MUST(r == FR_OK || r == FR_EXIST);
        }
    }
    for (int i = 0; i < pad; i++) {
        char path[128];
        snprintf(path, sizeof(path), "0:/PAD%d.DAT", i);
        MUST(put(path, (const BYTE *)"p", 1));
        if (folder[0]) {
            snprintf(path, sizeof(path), "0:/%sPAD%d.DAT", folder, i);
            MUST(put(path, (const BYTE *)"p", 1));
        }
        if (strcmp(folder, other) != 0 && other[0]) {
            snprintf(path, sizeof(path), "0:/%sPAD%d.DAT", other, i);
            MUST(put(path, (const BYTE *)"p", 1));
        }
    }
    // Left behind by an earlier replace, so that removing it is cut too.
    if (pad % 2) {
        MUST(put(OLD_PATH, g_stale, sizeof(g_stale)));
    }
    MUST(put(s->target, g_old, OLD_LEN));
    if (kind != UPLOAD) {
        MUST(put(s->source, g_new, NEW_LEN));
    }
    remount();
}

// The sequences of store_upload() and move_over_file() in main/http_api.c. Returns whether the
// journal is still there, as it would be after a power cut.
static bool replace(const scenario_t *s)
{
    if (s->kind == UPLOAD && !put(TEMP_PATH, g_new, NEW_LEN)) {
        return false; // cut before anything was noted
    }
    f_unlink(OLD_PATH);
    if (f_rename(s->target, OLD_PATH) == FR_OK &&
        f_rename(s->kind == UPLOAD ? TEMP_PATH : s->source, s->target) == FR_OK) {
        if (s->kind < MOVE_SAME_BACK) {
            f_unlink(OLD_PATH);
        } else if (f_rename(s->target, s->source) == FR_OK) {
            f_rename(OLD_PATH, s->target);
        }
    }
    return g_cut;
}

static int no_flush(void *ctx)
{
    return g_cut ? -1 : 0;
}

static bool recover(const scenario_t *s)
{
#ifdef WITHOUT_RECOVERY
    return true;
#else
    return replace_recover(s->target, s->kind == UPLOAD ? NULL : s->source, no_flush, NULL);
#endif
}

/* ---- the checks ---- */

typedef struct {
    char path[400];
    DWORD cluster;
    UINT size;
    BYTE data[NEW_LEN + 1];
} file_t;

static file_t g_files[MAX_FILES];
static int g_count;

static const char *read_file(const char *path, file_t *out)
{
    FIL f = {0};
    if (f_open(&f, path, FA_READ) != FR_OK) {
        return "a file does not open";
    }
    snprintf(out->path, sizeof(out->path), "%s", path);
    out->cluster = f.obj.sclust;
    out->size = f.obj.objsize;
    UINT n = 0;
    bool ok = out->size <= NEW_LEN && f_read(&f, out->data, out->size, &n) == FR_OK && n == out->size;
    f_close(&f);
    return ok ? NULL : "a file does not read back";
}

static const char *walk(const char *dir)
{
    FF_DIR d;
    FILINFO info;
    if (f_opendir(&d, dir) != FR_OK) {
        return "a folder does not open";
    }
    const char *why = NULL;
    while (!why && f_readdir(&d, &info) == FR_OK && info.fname[0]) {
        char path[400];
        snprintf(path, sizeof(path), "%s%s%s", dir, dir[strlen(dir) - 1] == '/' ? "" : "/", info.fname);
        if (info.fattrib & AM_DIR) {
            why = walk(path);
        } else if (g_count == MAX_FILES) {
            why = "too many files";
        } else {
            why = read_file(path, &g_files[g_count++]);
        }
    }
    f_closedir(&d);
    return why;
}

static const file_t *find(const char *path)
{
    for (int i = 0; i < g_count; i++) {
        if (strcasecmp(g_files[i].path, path) == 0) {
            return &g_files[i];
        }
    }
    return NULL;
}

static bool holds(const file_t *f, const BYTE *data, UINT len)
{
    return f && f->size == len && memcmp(f->data, data, len) == 0;
}

// Takes up every free cluster, so that a cluster wrongly marked free gets overwritten.
static const char *fill_and_reread(void)
{
    static BYTE junk[SECTOR], back[NEW_LEN + 1];
    memset(junk, 0xA5, sizeof(junk));
    FIL f = {0};
    UINT n;
    if (f_open(&f, "0:/FILL.BIN", FA_WRITE | FA_CREATE_ALWAYS) != FR_OK) {
        return "cannot create the filler";
    }
    do {
        if (f_write(&f, junk, sizeof(junk), &n) != FR_OK) {
            return "filling failed";
        }
    } while (n == sizeof(junk));
    f_close(&f);
    remount();
    for (int i = 0; i < g_count; i++) {
        if (f_open(&f, g_files[i].path, FA_READ) != FR_OK ||
            f_read(&f, back, g_files[i].size, &n) != FR_OK || n != g_files[i].size ||
            memcmp(back, g_files[i].data, n) != 0) {
            return "a file changed when the free space was written";
        }
        f_close(&f);
    }
    return NULL;
}

static const char *check(const scenario_t *s, bool finished)
{
    remount();
    g_count = 0;
    const char *why = walk("0:/");
    if (why) {
        return why;
    }
    for (int i = 0; i < g_count; i++) {
        for (int k = i + 1; k < g_count; k++) {
            if (g_files[i].cluster && g_files[i].cluster == g_files[k].cluster) {
                return "two entries share a cluster chain";
            }
        }
    }
    const file_t *target = find(s->target);
    bool is_old = holds(target, g_old, OLD_LEN), is_new = holds(target, g_new, NEW_LEN);
    if (!is_old && !is_new) {
        return "the target is missing or incomplete";
    }
    if (finished && !(s->kind < MOVE_SAME_BACK ? is_new : is_old)) {
        return "a finished replace did not stick";
    }
    if (s->kind != UPLOAD) {
        const file_t *source = find(s->source);
        if (is_old && !holds(source, g_new, NEW_LEN)) {
            return "the source was lost";
        }
        if (is_new && source) {
            return "the source is left after a finished move";
        }
    }
    for (int i = 0; i < g_count; i++) {
        const char *path = g_files[i].path;
        const char *name = strrchr(path, '/') + 1;
        if (strcasecmp(path, s->target) != 0 && (s->kind == UPLOAD || strcasecmp(path, s->source) != 0) &&
            strcasecmp(path, TEMP_PATH) != 0 && strcasecmp(path, OLD_PATH) != 0 && strncmp(name, "PAD", 3) != 0) {
            return "a stray entry is left";
        }
    }
    return fill_and_reread();
}

int main(void)
{
    static BYTE before[sizeof(g_disk)], after[sizeof(g_disk)];
    static const char *KIND[] = {"upload", "move (same folder)", "move (other folder)",
                                 "move undone (same folder)", "move undone (other folder)"};
    static const int PADS[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    fill_pattern(g_old, sizeof(g_old), 1);
    fill_pattern(g_new, sizeof(g_new), 2);
    fill_pattern(g_stale, sizeof(g_stale), 3);
    long cases = 0, failures = 0;

    for (int kind = 0; kind < KINDS; kind++) {
        for (int names = 0; names < (int)(sizeof(NAMES) / sizeof(NAMES[0])); names++) {
            for (size_t p = 0; p < sizeof(PADS) / sizeof(PADS[0]); p++) {
                scenario_t s;
                set_up(&s, kind, names, PADS[p]);
                memcpy(before, g_disk, sizeof(g_disk));
                g_writes = 0;
                replace(&s);
                long total = g_writes;
                for (long n = 0; n <= total; n++) {
                    memcpy(g_disk, before, sizeof(g_disk));
                    remount();
                    g_left = n;
                    bool noted = replace(&s);
                    // With nothing cut, also take the note as not yet dropped.
                    noted = noted || n == total;
                    memcpy(after, g_disk, sizeof(g_disk));
                    for (long m = 0;; m++) {
                        memcpy(g_disk, after, sizeof(g_disk));
                        remount();
                        bool cut = false;
                        const char *why = NULL;
                        if (noted) {
                            g_left = m;
                            bool done = recover(&s);
                            cut = g_cut;
                            if (cut || !done) {
                                remount();
                                if (!recover(&s)) {
                                    why = "recovery gave up";
                                }
                            }
                        }
                        why = why ? why : check(&s, n == total);
                        cases++;
                        if (why && failures++ < 12) {
                            printf("FAIL %s, names %d, pad %d, cut at write %ld/%ld, recovery cut at %ld: %s\n",
                                   KIND[kind], names, PADS[p], n, total, cut ? m : -1, why);
                        }
                        if (!cut) {
                            break;
                        }
                    }
                }
            }
        }
    }
    printf("%ld power-cut cases, %ld failures\n", cases, failures);
    return failures != 0;
}
