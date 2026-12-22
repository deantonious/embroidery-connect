#include "flash_coalesce.h"

#include <stdbool.h>
#include <string.h>

void fc_init(fc_t *fc, const fc_ops_t *ops, void *ctx, size_t sector)
{
    memset(fc, 0, sizeof(*fc));
    fc->ops = *ops;
    fc->ctx = ctx;
    fc->sector = sector;
}

/* Bytes from addr to the end of its page, at most len. */
static size_t in_page(size_t addr, size_t len)
{
    size_t room = FC_PAGE - addr % FC_PAGE;
    return len < room ? len : room;
}

static int record(fc_t *fc, int err)
{
    if (err != 0 && fc->error == 0) {
        fc->error = err;
    }
    return err;
}

static int below_read(fc_t *fc, size_t addr, void *dest, size_t len)
{
    uint8_t *out = dest;
    while (len > 0) {
        size_t n = in_page(addr, len);
        int err = fc->ops.read(fc->ctx, addr, out, n);
        if (err != 0) {
            return err;
        }
        addr += n;
        out += n;
        len -= n;
    }
    return 0;
}

static int below_erase(fc_t *fc, size_t addr, size_t len)
{
    do {
        size_t n = in_page(addr, len);
        int err = fc->ops.erase(fc->ctx, addr, n);
        if (err != 0) {
            return record(fc, err);
        }
        addr += n;
        len -= n;
    } while (len > 0);
    return 0;
}

static int below_write(fc_t *fc, size_t addr, const void *src, size_t len)
{
    const uint8_t *in = src;
    while (len > 0) {
        size_t n = in_page(addr, len);
        int err = fc->ops.write(fc->ctx, addr, in, n);
        if (err != 0) {
            return record(fc, err);
        }
        addr += n;
        in += n;
        len -= n;
    }
    return 0;
}

static bool unchanged(fc_t *fc, size_t off)
{
    return fc->ops.read(fc->ctx, fc->page + off, fc->cmp, fc->sector) == 0 &&
           memcmp(fc->cmp, fc->buf + off, fc->sector) == 0;
}

/* The buffer is given up even on failure: reads must show what is really in flash. */
static int flush_buffer(fc_t *fc)
{
    if (fc->end == 0) {
        return 0;
    }
    size_t lo = fc->start, hi = fc->end;
    fc->start = fc->end = 0;
    /*
     * Sectors that already hold these bytes are left alone. That saves erases, and keeps metadata
     * that is merely rewritten out of an unprotected whole-page erase.
     */
    while (lo < hi && unchanged(fc, lo)) {
        lo += fc->sector;
    }
    while (hi > lo && unchanged(fc, hi - fc->sector)) {
        hi -= fc->sector;
    }
    if (lo == hi) {
        return 0;
    }
    int err = below_erase(fc, fc->page + lo, hi - lo);
    return err != 0 ? err : below_write(fc, fc->page + lo, fc->buf + lo, hi - lo);
}

/* Carries out everything that is pending, in the order it was asked for. */
static int settle(fc_t *fc)
{
    int err = flush_buffer(fc);
    size_t len = fc->erase_len;
    fc->erase_len = 0;
    if (err == 0 && len > 0) {
        err = below_erase(fc, fc->erase_addr, len);
    }
    return err;
}

static bool whole_sectors(const fc_t *fc, size_t addr, size_t len)
{
    return fc->sector < FC_PAGE && len > 0 && addr % fc->sector == 0 && len % fc->sector == 0;
}

int fc_read(fc_t *fc, size_t addr, void *dest, size_t len)
{
    if (fc->erase_len > 0 && addr < fc->erase_addr + fc->erase_len && fc->erase_addr < addr + len) {
        int err = settle(fc);
        if (err != 0) {
            return err;
        }
    }
    int err = below_read(fc, addr, dest, len);
    if (err != 0 || fc->end == 0) {
        return err;
    }
    size_t lo = fc->page + fc->start, hi = fc->page + fc->end;
    lo = lo > addr ? lo : addr;
    hi = hi < addr + len ? hi : addr + len;
    if (lo < hi) {
        memcpy((uint8_t *)dest + (lo - addr), fc->buf + (lo - fc->page), hi - lo);
    }
    return 0;
}

int fc_erase(fc_t *fc, size_t addr, size_t len)
{
    if (fc->erase_len > 0) {
        int err = settle(fc);
        if (err != 0) {
            return err;
        }
    }
    if (!whole_sectors(fc, addr, len)) {
        int err = settle(fc);
        return err != 0 ? err : below_erase(fc, addr, len);
    }
    fc->erase_addr = addr;
    fc->erase_len = len;
    return 0;
}

int fc_write(fc_t *fc, size_t addr, const void *src, size_t len)
{
    if (fc->erase_len > 0 && fc->erase_addr == addr && fc->erase_len == len && whole_sectors(fc, addr, len)) {
        fc->erase_len = 0;
    } else if (fc->erase_len > 0) {
        int err = settle(fc);
        if (err != 0) {
            return err;
        }
    }
    if (!whole_sectors(fc, addr, len)) {
        int err = flush_buffer(fc);
        return err != 0 ? err : below_write(fc, addr, src, len);
    }
    const uint8_t *in = src;
    while (len > 0) {
        size_t off = addr % FC_PAGE, page = addr - off, n = in_page(addr, len);
        if (fc->end > 0 && (page != fc->page || off < fc->start || off > fc->end)) {
            int err = flush_buffer(fc);
            if (err != 0) {
                return err;
            }
        }
        if (fc->end == 0) {
            fc->page = page;
            fc->start = fc->end = off;
        }
        memcpy(fc->buf + off, in, n);
        if (off + n > fc->end) {
            fc->end = off + n;
        }
        if (fc->start == 0 && fc->end == FC_PAGE) {
            int err = flush_buffer(fc);
            if (err != 0) {
                return err;
            }
        }
        addr += n;
        in += n;
        len -= n;
    }
    return 0;
}

int fc_flush(fc_t *fc)
{
    int err = settle(fc);
    if (err == 0) {
        err = fc->error;
    }
    fc->error = 0;
    return err;
}
