/*
 * The previews live in the "thumbs" partition, one 12 KB slot per design: the image, then the
 * metadata. The metadata's magic word is written last, so a power cut leaves a free slot.
 * A picture for the screen takes the place of the last PICTURE_SLOTS slots while there is one.
 */
#include "catalog.h"

#include "board.h"

#if BOARD_HAS_LCD

#include <dirent.h>
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"

#include "storage.h"

static const char *TAG = "catalog";

// Follows the picture's pixels, and is written after them.
typedef struct {
    uint32_t magic;
    uint32_t crc;
} picture_mark_t;

#define SLOT_SIZE     (12 * 1024)
#define IMAGE_BYTES   (PREVIEW_SIZE * PREVIEW_SIZE * 2)
#define META_OFFSET   IMAGE_BYTES
#define META_MAGIC    0x54434345u // "ECCT"
#define META_VERSION  2
#define PICTURE_MAGIC 0x50434345u // "ECCP"
#define PICTURE_SLOTS ((int)((CATALOG_PICTURE_BYTES + sizeof(picture_mark_t) + SLOT_SIZE - 1) / SLOT_SIZE))
#define PATH_MAX_LEN  95
#define WALK_PATH_BUF 160
#define MAX_DEPTH     3
// design_preview's canvas is as large as the output image; keep room for Wi-Fi on top of both.
#define RENDER_MARGIN (8 * 1024)

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t seq;
    uint32_t size;
    uint32_t mtime;
    design_info_t info;
    uint32_t has_image;
    char path[PATH_MAX_LEN + 1];
    uint32_t crc;
} meta_t;

_Static_assert(META_OFFSET + sizeof(meta_t) <= SLOT_SIZE, "metadata must fit behind the image");

typedef enum {
    RENDER_STORED,
    RENDER_SKIPPED, // the drive or the flash failed; try again another time
    RENDER_NO_MEMORY,
} render_result_t;

typedef struct {
    uint32_t found;
    uint32_t missing;
    uint32_t rendered;
    uint8_t seen[CATALOG_MAX / 8];
    int64_t deadline_us;
    bool out_of_resources;
    bool broken;
} refresh_t;

static const esp_partition_t *s_part;
static const uint8_t *s_map;
static int s_slots;     // for previews
static int s_all_slots; // and with those a picture takes
static bool s_picture;

// s_work serialises refresh and clear (the only writers of flash); s_lock guards what readers see
// and is never held across file or flash access.
static SemaphoreHandle_t s_work;
static SemaphoreHandle_t s_lock;
static uint32_t s_seq[CATALOG_MAX]; // 0 = free slot
static uint8_t s_order[CATALOG_MAX]; // used slots, newest first
static int s_listed;
static uint32_t s_next_seq = 1;
static uint32_t s_count;
static uint32_t s_generation;
static bool s_pending;
static bool s_space_known;
static uint64_t s_total, s_free;

// Static rather than on the stack: refresh runs on the httpd task.
static char s_path[WALK_PATH_BUF];
static struct stat s_stat;
static int s_next_slot;

static const meta_t *slot_meta(int slot)
{
    return (const meta_t *)(s_map + slot * SLOT_SIZE + META_OFFSET);
}

static uint32_t meta_crc(const meta_t *m)
{
    const size_t start = offsetof(meta_t, version);
    return esp_rom_crc32_le(0, (const uint8_t *)m + start, offsetof(meta_t, crc) - start);
}

static bool meta_valid(const meta_t *m)
{
    return m->magic == META_MAGIC && m->version == META_VERSION && m->seq != 0 && m->crc == meta_crc(m) &&
           memchr(m->path, 0, sizeof(m->path)) != NULL;
}

static void set_seq(int slot, uint32_t seq)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_seq[slot] = seq;
    int n = 0;
    for (int i = 0; i < s_slots; i++) {
        if (s_seq[i] == 0) {
            continue;
        }
        int at = n++;
        for (; at > 0 && s_seq[s_order[at - 1]] < s_seq[i]; at--) {
            s_order[at] = s_order[at - 1];
        }
        s_order[at] = i;
    }
    s_listed = n;
    s_generation++;
    xSemaphoreGive(s_lock);
}

static void invalidate(int slot)
{
    set_seq(slot, 0);
    // Flash bits can be cleared without an erase.
    const uint32_t zero = 0;
    esp_err_t err = esp_partition_write(s_part, slot * SLOT_SIZE + META_OFFSET, &zero, sizeof(zero));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "slot %d: %s", slot, esp_err_to_name(err));
    }
}

static size_t picture_base(void)
{
    return (size_t)(s_all_slots - PICTURE_SLOTS) * SLOT_SIZE;
}

static bool picture_valid(void)
{
    if (s_all_slots <= PICTURE_SLOTS) {
        return false;
    }
    const uint8_t *picture = s_map + picture_base();
    const picture_mark_t *mark = (const picture_mark_t *)(picture + CATALOG_PICTURE_BYTES);
    return mark->magic == PICTURE_MAGIC && mark->crc == esp_rom_crc32_le(0, picture, CATALOG_PICTURE_BYTES);
}

esp_err_t catalog_init(void)
{
    s_work = xSemaphoreCreateMutex();
    s_lock = xSemaphoreCreateMutex();
    if (!s_work || !s_lock) {
        return ESP_ERR_NO_MEM;
    }
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "thumbs");
    if (!s_part) {
        ESP_LOGW(TAG, "no 'thumbs' partition, running without previews");
        return ESP_ERR_NOT_FOUND;
    }
    int slots = s_part->size / SLOT_SIZE;
    slots = slots > CATALOG_MAX ? CATALOG_MAX : slots;
    const void *map = NULL;
    esp_partition_mmap_handle_t handle;
    esp_err_t err = esp_partition_mmap(s_part, 0, slots * SLOT_SIZE, ESP_PARTITION_MMAP_DATA, &map, &handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mmap: %s", esp_err_to_name(err));
        return err;
    }
    s_map = map;
    s_all_slots = slots;
    s_picture = picture_valid();
    s_slots = s_picture ? slots - PICTURE_SLOTS : slots;
    for (int i = 0; i < s_slots; i++) {
        const meta_t *m = slot_meta(i);
        if (!meta_valid(m)) {
            continue;
        }
        set_seq(i, m->seq);
        if (m->seq >= s_next_seq) {
            s_next_seq = m->seq + 1;
        }
    }
    return ESP_OK;
}

static int free_slot(void)
{
    // Rotating the start spreads the erases over the partition.
    for (int n = 0; n < s_slots; n++) {
        int i = (s_next_slot + n) % s_slots;
        if (s_seq[i] == 0) {
            s_next_slot = i + 1;
            return i;
        }
    }
    return -1;
}

static int oldest_slot(void)
{
    int best = -1;
    for (int i = 0; i < s_slots; i++) {
        if (s_seq[i] != 0 && (best < 0 || s_seq[i] < s_seq[best])) {
            best = i;
        }
    }
    return best;
}

// The slot caching the file at rel with this size and time, or -1.
static int find_slot(const char *rel, const struct stat *st)
{
    for (int i = 0; i < s_slots; i++) {
        const meta_t *m = slot_meta(i);
        if (s_seq[i] != 0 && m->size == (uint32_t)st->st_size && m->mtime == (uint32_t)st->st_mtime &&
            strcasecmp(m->path, rel) == 0) {
            return i;
        }
    }
    return -1;
}

static bool write_slot(int slot, const meta_t *meta, const uint16_t *image)
{
    const size_t base = slot * SLOT_SIZE;
    const size_t after_magic = offsetof(meta_t, version);
    esp_err_t err = esp_partition_erase_range(s_part, base, SLOT_SIZE);
    if (err == ESP_OK && image) {
        err = esp_partition_write(s_part, base, image, IMAGE_BYTES);
    }
    if (err == ESP_OK) {
        err = esp_partition_write(s_part, base + META_OFFSET + after_magic, (const uint8_t *)meta + after_magic,
                                  sizeof(*meta) - after_magic);
    }
    if (err == ESP_OK) {
        err = esp_partition_write(s_part, base + META_OFFSET, &meta->magic, sizeof(meta->magic));
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "slot %d: %s", slot, esp_err_to_name(err));
        return false;
    }
    return true;
}

// s_path holds the file and s_stat its stat.
static render_result_t render_into(int slot, const char *rel, uint32_t seq)
{
    if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < IMAGE_BYTES ||
        heap_caps_get_free_size(MALLOC_CAP_8BIT) < 2 * IMAGE_BYTES + RENDER_MARGIN) {
        return RENDER_NO_MEMORY;
    }
    uint16_t *image = malloc(IMAGE_BYTES);
    if (!image || heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < IMAGE_BYTES) {
        free(image);
        return RENDER_NO_MEMORY;
    }
    FILE *f = fopen(s_path, "rb");
    if (!f) {
        free(image);
        return RENDER_SKIPPED;
    }
    design_info_t info;
    bool ok = design_preview_render(f, rel, &info, image);
    bool io_error = ferror(f) != 0;
    fclose(f);
    // A host that attaches takes the drive from under us; that must not be cached as a bad file.
    struct stat now;
    if (io_error || (!ok && stat(s_path, &now) != 0)) {
        free(image);
        return RENDER_SKIPPED;
    }

    meta_t meta = {
        .magic = META_MAGIC,
        .version = META_VERSION,
        .seq = seq,
        .size = (uint32_t)s_stat.st_size,
        .mtime = (uint32_t)s_stat.st_mtime,
        .has_image = ok,
    };
    if (ok) {
        meta.info = info;
    }
    strlcpy(meta.path, rel, sizeof(meta.path));
    meta.crc = meta_crc(&meta);
    bool stored = write_slot(slot, &meta, ok ? image : NULL);
    free(image);
    if (!stored) {
        return RENDER_SKIPPED;
    }
    set_seq(slot, seq);
    return RENDER_STORED;
}

static const char *rel_path(void)
{
    return s_path + strlen(STORAGE_MOUNT) + 1;
}

// First pass: count the designs and mark the slots that still match one.
static bool visit_match(refresh_t *r)
{
    r->found++;
    const char *rel = rel_path();
    if (strlen(rel) <= PATH_MAX_LEN) {
        int slot = find_slot(rel, &s_stat);
        if (slot >= 0 && !(r->seen[slot / 8] & (1 << (slot % 8)))) {
            r->seen[slot / 8] |= 1 << (slot % 8);
        } else {
            r->missing++;
        }
    }
    return true;
}

// Second pass: render what has no slot yet. False ends the walk.
static bool visit_render(refresh_t *r)
{
    const char *rel = rel_path();
    if (strlen(rel) > PATH_MAX_LEN || find_slot(rel, &s_stat) >= 0) {
        return true;
    }
    int slot = free_slot();
    if (slot < 0) {
        return false;
    }
    if (r->rendered > 0 && esp_timer_get_time() >= r->deadline_us) {
        r->out_of_resources = true;
        return false;
    }
    render_result_t result = render_into(slot, rel, s_next_seq);
    if (result == RENDER_NO_MEMORY) {
        r->out_of_resources = true;
        return false;
    }
    if (result == RENDER_STORED) {
        s_next_seq++;
    }
    r->rendered++;
    return true;
}

// Calls visit for every supported design below s_path, with s_path and s_stat describing it.
static bool walk(refresh_t *r, int depth, bool (*visit)(refresh_t *))
{
    DIR *d = opendir(s_path);
    if (!d) {
        r->broken = true;
        return false;
    }
    size_t base = strlen(s_path);
    bool more = true;
    while (more) {
        errno = 0;
        struct dirent *e = readdir(d);
        if (!e) {
            r->broken |= errno != 0;
            break;
        }
        size_t n = strlen(e->d_name);
        if (e->d_name[0] == '.' || base + 1 + n >= sizeof(s_path)) {
            continue;
        }
        s_path[base] = '/';
        memcpy(s_path + base + 1, e->d_name, n + 1);
        if (e->d_type == DT_DIR) {
            if (depth < MAX_DEPTH && strcasecmp(e->d_name, "System Volume Information") != 0) {
                more = walk(r, depth + 1, visit);
            }
        } else if (design_preview_supported(e->d_name) && stat(s_path, &s_stat) == 0 && S_ISREG(s_stat.st_mode)) {
            more = visit(r);
        }
        s_path[base] = 0;
    }
    closedir(d);
    return more;
}

static bool walk_drive(refresh_t *r, bool (*visit)(refresh_t *))
{
    strlcpy(s_path, STORAGE_MOUNT, sizeof(s_path));
    return walk(r, 0, visit);
}

static void invalidate_path(const char *rel)
{
    for (int i = 0; i < s_slots; i++) {
        if (s_seq[i] != 0 && strcasecmp(slot_meta(i)->path, rel) == 0) {
            invalidate(i);
        }
    }
}

static void render_changed(refresh_t *r, const char *rel)
{
    const char *name = strrchr(rel, '/');
    if (strlen(rel) > PATH_MAX_LEN || !design_preview_supported(name ? name + 1 : rel)) {
        return;
    }
    snprintf(s_path, sizeof(s_path), "%s/%s", STORAGE_MOUNT, rel);
    if (stat(s_path, &s_stat) != 0 || !S_ISREG(s_stat.st_mode)) {
        return;
    }
    int slot = free_slot();
    if (slot < 0) {
        slot = oldest_slot();
        if (slot < 0) {
            return;
        }
        invalidate(slot);
    }
    // Ahead of everything this refresh renders after it, so it stays the newest.
    uint32_t seq = s_next_seq + CATALOG_MAX;
    render_result_t result = render_into(slot, rel, seq);
    if (result == RENDER_NO_MEMORY) {
        r->out_of_resources = true;
    }
    r->rendered++;
}

void catalog_refresh(uint32_t budget_ms, const char *changed_path)
{
    if (!s_work) {
        return;
    }
    xSemaphoreTake(s_work, portMAX_DELAY);
    refresh_t r = {.deadline_us = esp_timer_get_time() + (int64_t)budget_ms * 1000};
    if (changed_path) {
        invalidate_path(changed_path);
    }

    walk_drive(&r, visit_match);
    // A host attaching mid-walk can end a listing early without an error.
    DIR *root = opendir(STORAGE_MOUNT);
    if (root) {
        closedir(root);
    } else {
        r.broken = true;
    }

    if (!r.broken) {
        for (int i = 0; i < s_slots; i++) {
            if (s_seq[i] != 0 && !(r.seen[i / 8] & (1 << (i % 8)))) {
                invalidate(i);
            }
        }
        if (changed_path) {
            render_changed(&r, changed_path);
        }
        if (r.missing > 0 && !r.out_of_resources) {
            walk_drive(&r, visit_render);
        }
        for (int i = 0; i < s_slots; i++) {
            if (s_seq[i] >= s_next_seq) {
                s_next_seq = s_seq[i] + 1;
            }
        }
    }

    uint64_t total = 0, free_bytes = 0;
    bool space = storage_space(&total, &free_bytes) == ESP_OK;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!r.broken) {
        s_count = r.found;
        s_pending = r.out_of_resources && s_slots > 0;
    }
    if (space) {
        s_total = total;
        s_free = free_bytes;
        s_space_known = true;
    }
    s_generation++;
    xSemaphoreGive(s_lock);
    if (r.broken) {
        ESP_LOGW(TAG, "drive went away while reading");
    }
    xSemaphoreGive(s_work);
}

void catalog_clear(void)
{
    if (!s_work) {
        return;
    }
    xSemaphoreTake(s_work, portMAX_DELAY);
    for (int i = 0; i < s_slots; i++) {
        if (s_seq[i] != 0) {
            invalidate(i);
        }
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_count = 0;
    s_pending = false;
    s_free = s_total;
    s_generation++;
    xSemaphoreGive(s_lock);
    xSemaphoreGive(s_work);
}

uint32_t catalog_count(void)
{
    return s_count;
}

int catalog_listed(void)
{
    return s_listed;
}

bool catalog_pending(void)
{
    return s_pending;
}

uint32_t catalog_generation(void)
{
    return s_generation;
}

bool catalog_get(int index, catalog_entry_t *out)
{
    if (!s_lock || index < 0) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool found = index < s_listed;
    if (found) {
        int slot = s_order[index];
        const meta_t *m = slot_meta(slot);
        strlcpy(out->path, m->path, sizeof(out->path));
        out->size = m->size;
        out->info = m->info;
        out->preview = m->has_image ? (const uint16_t *)(s_map + slot * SLOT_SIZE) : NULL;
    }
    xSemaphoreGive(s_lock);
    return found;
}

bool catalog_space(uint64_t *total, uint64_t *free_bytes)
{
    if (!s_lock) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool known = s_space_known;
    *total = s_total;
    *free_bytes = s_free;
    xSemaphoreGive(s_lock);
    return known;
}

const uint16_t *catalog_picture(bool upright)
{
    if (!s_picture) {
        return NULL;
    }
    return (const uint16_t *)(s_map + picture_base() + (upright ? CATALOG_PICTURE_BYTES / 2 : 0));
}

// How many slots there are for previews; those past the end are free by then.
static void set_slots(int slots)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_slots = slots;
    s_generation++;
    xSemaphoreGive(s_lock);
}

// Moves the previews out of the slots the picture needs. They keep their place in the order, which
// making them again would not. Without a free slot the oldest preview goes.
static void clear_picture_slots(void)
{
    const int keep = s_all_slots - PICTURE_SLOTS;
    for (int from = keep; from < s_all_slots; from++) {
        if (s_seq[from] == 0) {
            continue;
        }
        int to = -1;
        for (int i = 0; i < keep; i++) {
            if (s_seq[i] == 0) {
                to = i;
                break;
            }
            if (to < 0 || s_seq[i] < s_seq[to]) {
                to = i;
            }
        }
        const uint32_t seq = s_seq[from];
        if (s_seq[to] < seq) {
            if (s_seq[to] != 0) {
                invalidate(to);
            }
            // A copy, as flash can't be read while it is written.
            const meta_t meta = *slot_meta(from);
            uint16_t *image = meta.has_image ? malloc(IMAGE_BYTES) : NULL;
            if (image) {
                memcpy(image, s_map + from * SLOT_SIZE, IMAGE_BYTES);
            }
            if ((image || !meta.has_image) && write_slot(to, &meta, image)) {
                set_seq(to, seq);
            }
            free(image);
        }
        invalidate(from);
    }
}

esp_err_t catalog_picture_begin(void)
{
    if (!s_work || s_all_slots <= PICTURE_SLOTS) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    xSemaphoreTake(s_work, portMAX_DELAY);
    if (s_picture) {
        s_picture = false;
    } else if (s_slots == s_all_slots) {
        clear_picture_slots();
    }
    set_slots(s_all_slots - PICTURE_SLOTS);
    xSemaphoreGive(s_work);
    return ESP_OK;
}

// The first chunk's erase also takes the old picture's first pixels, so its checksum no longer fits.
esp_err_t catalog_picture_write(size_t offset, const void *data, size_t length)
{
    if (offset % CATALOG_PICTURE_CHUNK != 0 || length > CATALOG_PICTURE_CHUNK ||
        offset + length > CATALOG_PICTURE_BYTES) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = esp_partition_erase_range(s_part, picture_base() + offset, CATALOG_PICTURE_CHUNK);
    return err == ESP_OK ? esp_partition_write(s_part, picture_base() + offset, data, length) : err;
}

esp_err_t catalog_picture_end(bool ok)
{
    esp_err_t err = ESP_OK;
    if (ok) {
        const picture_mark_t mark = {
            .magic = PICTURE_MAGIC,
            .crc = esp_rom_crc32_le(0, s_map + picture_base(), CATALOG_PICTURE_BYTES),
        };
        err = esp_partition_write(s_part, picture_base() + CATALOG_PICTURE_BYTES, &mark, sizeof(mark));
        if (err == ESP_OK && !picture_valid()) {
            err = ESP_ERR_INVALID_CRC;
        }
    }
    xSemaphoreTake(s_work, portMAX_DELAY);
    s_picture = ok && err == ESP_OK;
    set_slots(s_picture ? s_all_slots - PICTURE_SLOTS : s_all_slots);
    xSemaphoreGive(s_work);
    return err;
}

esp_err_t catalog_picture_remove(void)
{
    if (!s_picture) {
        return ESP_OK;
    }
    // Flash bits can be cleared without an erase.
    const uint32_t zero = 0;
    esp_err_t err = esp_partition_write(s_part, picture_base() + CATALOG_PICTURE_BYTES, &zero, sizeof(zero));
    if (err == ESP_OK) {
        catalog_picture_end(false);
    }
    return err;
}

#else

esp_err_t catalog_init(void) { return ESP_OK; }
void catalog_refresh(uint32_t budget_ms, const char *changed_path) { (void)budget_ms; (void)changed_path; }
void catalog_clear(void) {}
uint32_t catalog_count(void) { return 0; }
int catalog_listed(void) { return 0; }
bool catalog_pending(void) { return false; }
uint32_t catalog_generation(void) { return 0; }
bool catalog_get(int index, catalog_entry_t *out) { (void)index; (void)out; return false; }
bool catalog_space(uint64_t *total, uint64_t *free_bytes) { (void)total; (void)free_bytes; return false; }
const uint16_t *catalog_picture(bool upright) { (void)upright; return NULL; }
esp_err_t catalog_picture_begin(void) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t catalog_picture_write(size_t offset, const void *data, size_t length) { (void)offset; (void)data; (void)length; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t catalog_picture_end(bool ok) { (void)ok; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t catalog_picture_remove(void) { return ESP_ERR_NOT_SUPPORTED; }

#endif
