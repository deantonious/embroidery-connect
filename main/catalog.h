#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#include "design_preview.h"

#define CATALOG_MAX 128

typedef struct {
    char path[96];
    uint32_t size;
    design_info_t info;
    // Points into the mapped cache; NULL when there is no image. A later refresh may reuse the
    // memory, which catalog_generation() reports.
    const uint16_t *preview;
} catalog_entry_t;

// Opens the "thumbs" partition; without it designs are only counted.
esp_err_t catalog_init(void);
// Call ONLY between storage_begin_local() and storage_end_local(). Walks the drive, renders new
// designs until budget_ms is spent (at least one). changed_path (may be NULL): its cached preview is
// stale even if size and time match; it is rendered first and becomes "newest".
void catalog_refresh(uint32_t budget_ms, const char *changed_path);
void catalog_clear(void); // after a format
// All supported designs on the drive, may exceed CATALOG_MAX.
uint32_t catalog_count(void);
// Entries available to catalog_get, <= CATALOG_MAX.
int catalog_listed(void);
// The last refresh ran out of time (or memory) with designs still to render.
bool catalog_pending(void);
uint32_t catalog_generation(void);
bool catalog_get(int index, catalog_entry_t *out); // index 0 = newest
// As of the last refresh.
bool catalog_space(uint64_t *total, uint64_t *free_bytes);
