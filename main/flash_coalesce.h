/*
 * Collects the small sector writes of FatFs and of the USB host into whole 4096-byte flash pages.
 * With 512-byte wear-levelling sectors in safe mode every write smaller than a page costs four
 * flash erases; a whole aligned page costs one and touches no neighbouring data.
 *
 * Free of ESP-IDF includes so that it can be tested on a PC. Not thread-safe: flash_wrap.c locks.
 *
 * The rules that keep the volume safe when power is cut:
 *  - Only one run of consecutive sectors within one page is ever held back. A write that doesn't
 *    continue that run flushes it first, so the flash always holds a prefix of the writes as issued.
 *  - Nothing is ever read, modified and written back here. A partial page goes to the layer below
 *    as a partial erase and write, which protects the rest of the page itself.
 *  - No call to the layer below crosses a page boundary: ESP-IDF's wl_read and wl_write translate
 *    only the start address of each request, and wear levelling can separate neighbouring pages.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define FC_PAGE 4096

/* The layer below. Every function returns 0 or an error code, which is passed through. */
typedef struct {
    int (*read)(void *ctx, size_t addr, void *dest, size_t len);
    int (*erase)(void *ctx, size_t addr, size_t len);
    int (*write)(void *ctx, size_t addr, const void *src, size_t len);
} fc_ops_t;

typedef struct {
    fc_ops_t ops;
    void *ctx;
    size_t sector;
    size_t page;       /* address of the buffered page */
    size_t start, end; /* dirty bytes of it; end == 0: nothing buffered */
    size_t erase_addr, erase_len; /* an erase whose write may still follow; len 0: none */
    int error;         /* first failure not yet reported by fc_flush() */
    uint8_t buf[FC_PAGE];
    uint8_t cmp[512];
} fc_t;

void fc_init(fc_t *fc, const fc_ops_t *ops, void *ctx, size_t sector);
int fc_read(fc_t *fc, size_t addr, void *dest, size_t len);
/* The erase is taken as part of the write of the same range that normally follows. */
int fc_erase(fc_t *fc, size_t addr, size_t len);
int fc_write(fc_t *fc, size_t addr, const void *src, size_t len);
/* Puts everything into flash. Returns, and forgets, the first failure since the last call. */
int fc_flush(fc_t *fc);
