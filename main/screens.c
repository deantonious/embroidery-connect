#include "screens.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

/* The web page's dark theme. */
#define COLOR_BG GFX_RGB(0x0f, 0x0f, 0x0e)
#define COLOR_SURFACE GFX_RGB(0x2c, 0x2a, 0x28)
#define COLOR_TEXT GFX_RGB(0xf5, 0xf5, 0xf4)
#define COLOR_MUTED GFX_RGB(0xa8, 0xa2, 0x9e)
#define COLOR_ACCENT GFX_RGB(0x2d, 0xd4, 0xbf)
#define COLOR_AMBER GFX_RGB(0xfb, 0xbf, 0x24)
#define COLOR_RED GFX_RGB(0xf8, 0x71, 0x71)
#define COLOR_PAIRING GFX_RGB(0xc0, 0x84, 0xfc)
#define COLOR_WHITE GFX_RGB(0xff, 0xff, 0xff)
#define COLOR_BLACK GFX_RGB(0, 0, 0)

#define SMALL (&gfx_font_6x12)
#define MEDIUM (&gfx_font_8x16)
#define LARGE (&gfx_font_16x32)
#define SMALL_COLS 26
#define MEDIUM_COLS 20

#define DESIGN_TEXT_X 80
#define DESIGN_TEXT_COLS 13

static void centered(gfx_t *g, int y, const gfx_font_t *f, uint16_t c, const char *text)
{
    int max_cols = (GFX_W - 4) / f->w;
    int cols = gfx_text_cols(text);
    cols = cols > max_cols ? max_cols : cols;
    gfx_text_fit(g, (GFX_W - cols * f->w) / 2, y, f, c, text, max_cols);
}

static void bar(gfx_t *g, int y, int h, unsigned percent, uint16_t c)
{
    const int x = 8, w = GFX_W - 2 * x;
    percent = percent > 100 ? 100 : percent;
    gfx_fill(g, x, y, w, h, COLOR_SURFACE);
    gfx_fill(g, x, y, w * percent / 100, h, c);
}

/* Decimal units, one decimal place below 10 and for GB. */
static void format_bytes(char *out, size_t size, uint64_t bytes)
{
    if (bytes >= 1000000000) {
        uint32_t tenths = bytes / 100000000;
        snprintf(out, size, "%" PRIu32 ".%" PRIu32 " GB", tenths / 10, tenths % 10);
    } else if (bytes >= 10000000) {
        snprintf(out, size, "%" PRIu32 " MB", (uint32_t)(bytes / 1000000));
    } else if (bytes >= 1000000) {
        uint32_t tenths = bytes / 100000;
        snprintf(out, size, "%" PRIu32 ".%" PRIu32 " MB", tenths / 10, tenths % 10);
    } else {
        snprintf(out, size, "%" PRIu32 " KB", (uint32_t)((bytes + 999) / 1000));
    }
}

static void format_code(char out[10], const char *code)
{
    snprintf(out, 10, "%.4s %.4s", code, strlen(code) > 4 ? code + 4 : "");
}

static void draw_access(const screen_model_t *m, gfx_t *g)
{
    char code[10], address[sizeof(m->hostname) + 8];
    format_code(code, m->code);
    snprintf(address, sizeof(address), "%s.local", m->hostname);
    centered(g, 2, SMALL, COLOR_MUTED, "Access code");
    centered(g, 16, LARGE, COLOR_ACCENT, code);
    centered(g, 52, SMALL, COLOR_TEXT, address);
    centered(g, 65, SMALL, COLOR_MUTED, m->ip);
}

static void draw_pairing(const screen_model_t *m, gfx_t *g)
{
    char code[10], left[16];
    format_code(code, m->code);
    snprintf(left, sizeof(left), "%u s left", (unsigned)m->seconds_left);
    gfx_fill(g, 0, 0, GFX_W, 20, COLOR_PAIRING);
    centered(g, 2, MEDIUM, COLOR_BG, "Pairing");
    centered(g, 29, LARGE, COLOR_TEXT, code);
    centered(g, 65, SMALL, COLOR_PAIRING, left);
}

static void draw_storage(const screen_model_t *m, gfx_t *g)
{
    centered(g, 3, MEDIUM, COLOR_ACCENT, strcmp(m->backend, "SD") == 0 ? "SD card" : "Internal storage");

    char space[40] = "Space unknown";
    unsigned percent = 0;
    if (m->space_known && m->total_bytes > 0) {
        uint64_t free_bytes = m->free_bytes < m->total_bytes ? m->free_bytes : m->total_bytes;
        percent = (m->total_bytes - free_bytes) * 100 / m->total_bytes;
        char free_text[16], total_text[16];
        format_bytes(free_text, sizeof(free_text), free_bytes);
        format_bytes(total_text, sizeof(total_text), m->total_bytes);
        snprintf(space, sizeof(space), "%s free of %s", free_text, total_text);
    }
    bar(g, 23, 8, percent, COLOR_ACCENT);
    centered(g, 35, SMALL, COLOR_TEXT, space);

    char count[24];
    snprintf(count, sizeof(count), "%" PRIu32 " %s", m->design_count, m->design_count == 1 ? "design" : "designs");
    centered(g, 50, SMALL, COLOR_TEXT, count);
    centered(g, 65, SMALL, COLOR_MUTED, m->usb_host ? "Machine connected" : "No machine connected");
}

/* "12345" -> "12,345" */
static void format_count(char *out, size_t size, uint32_t n)
{
    if (n >= 1000000) {
        snprintf(out, size, "%" PRIu32 ",%03" PRIu32 ",%03" PRIu32, n / 1000000, n / 1000 % 1000, n % 1000);
    } else if (n >= 1000) {
        snprintf(out, size, "%" PRIu32 ",%03" PRIu32, n / 1000, n % 1000);
    } else {
        snprintf(out, size, "%" PRIu32, n);
    }
}

static void draw_preview_tile(const screen_model_t *m, gfx_t *g, const char *extension)
{
    if (m->has_preview && m->preview != NULL) {
        gfx_image(g, 4, 4, PREVIEW_SIZE, PREVIEW_SIZE, m->preview);
        return;
    }
    char label[5] = "";
    for (int i = 0; i < 4 && extension[i] != '\0'; i++) {
        char ch = extension[i];
        label[i] = ch >= 'a' && ch <= 'z' ? ch - 'a' + 'A' : ch;
    }
    gfx_fill(g, 4, 4, PREVIEW_SIZE, PREVIEW_SIZE, COLOR_SURFACE);
    gfx_text(g, 4 + (PREVIEW_SIZE - gfx_text_cols(label) * 8) / 2, 32, MEDIUM, COLOR_MUTED, label);
}

static void design_row(gfx_t *g, int *y, uint16_t c, const char *text)
{
    if (*y + SMALL->h <= GFX_H) {
        gfx_text_fit(g, DESIGN_TEXT_X, *y, SMALL, c, text, DESIGN_TEXT_COLS);
        *y += SMALL->h;
    }
}

static void draw_design(const screen_model_t *m, gfx_t *g)
{
    char name[sizeof(m->name)];
    snprintf(name, sizeof(name), "%s", m->name);
    const char *extension = "";
    char *dot = strrchr(name, '.');
    if (dot != NULL && dot != name && design_preview_supported(dot)) {
        *dot = '\0';
        extension = dot + 1;
    }
    draw_preview_tile(m, g, extension);

    int lines = gfx_text_wrap(g, DESIGN_TEXT_X, 3, SMALL, COLOR_TEXT, name, DESIGN_TEXT_COLS, 3);
    int y = 3 + lines * SMALL->h + 3;
    char text[32];

    const design_info_t *info = &m->info;
    if (info->width == 0 && info->height == 0 && info->stitches == 0 && info->colors == 0) {
        format_bytes(text, sizeof(text), m->file_size);
        design_row(g, &y, COLOR_MUTED, text);
    } else {
        unsigned w = (info->width + 5) / 10, h = (info->height + 5) / 10;
        snprintf(text, sizeof(text), "%u x %u mm", w, h);
        if (gfx_text_cols(text) > DESIGN_TEXT_COLS) {
            snprintf(text, sizeof(text), "%ux%u mm", w, h);
        }
        design_row(g, &y, COLOR_MUTED, text);
        char count[16];
        format_count(count, sizeof(count), info->stitches);
        snprintf(text, sizeof(text), "%s st", count);
        design_row(g, &y, COLOR_MUTED, text);
        snprintf(text, sizeof(text), "%u %s", (unsigned)info->colors, info->colors == 1 ? "color" : "colors");
        design_row(g, &y, COLOR_MUTED, text);
    }
    if (m->position_total > 0) {
        snprintf(text, sizeof(text), "%u/%u", (unsigned)m->position, (unsigned)m->position_total);
        design_row(g, &y, COLOR_ACCENT, text);
    }
}

static void draw_setup(const screen_model_t *m, gfx_t *g)
{
    char code[10];
    format_code(code, m->code);
    int size = m->qr_size > SCREEN_QR_MAX ? SCREEN_QR_MAX : m->qr_size;

    if (size == 0) {
        centered(g, 3, SMALL, COLOR_ACCENT, "Join Wi-Fi");
        if (gfx_text_cols(m->ssid) <= MEDIUM_COLS) {
            centered(g, 20, MEDIUM, COLOR_TEXT, m->ssid);
        } else if (gfx_text_cols(m->ssid) <= SMALL_COLS) {
            centered(g, 22, SMALL, COLOR_TEXT, m->ssid);
        } else {
            gfx_text_wrap(g, 2, 17, SMALL, COLOR_TEXT, m->ssid, SMALL_COLS, 2);
        }
        centered(g, 44, SMALL, COLOR_MUTED, "Code");
        centered(g, 58, MEDIUM, COLOR_TEXT, code);
        return;
    }

    /* 2 px per module on a white tile with a 3 module quiet zone, so phones can read it. */
    const int quiet = 3, module = 2;
    int tile = (size + 2 * quiet) * module;
    int left = 1, top = (GFX_H - tile) / 2;
    gfx_fill(g, left, top, tile, tile, COLOR_WHITE);
    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            if (m->qr[y][x / 8] & (0x80 >> (x % 8))) {
                gfx_fill(g, left + (quiet + x) * module, top + (quiet + y) * module, module, module, COLOR_BLACK);
            }
        }
    }

    int text_x = left + tile + 4;
    int cols = (GFX_W - text_x) / SMALL->w;
    gfx_text_fit(g, text_x, 2, SMALL, COLOR_ACCENT, "Join Wi-Fi", cols);
    gfx_text_wrap(g, text_x, 15, SMALL, COLOR_TEXT, m->ssid, cols, 3);
    gfx_text(g, text_x, 52, SMALL, COLOR_MUTED, "Code");
    gfx_text(g, text_x, 64, MEDIUM, COLOR_TEXT, code);
}

static void draw_receiving(const screen_model_t *m, gfx_t *g)
{
    char percent[8];
    snprintf(percent, sizeof(percent), "%u%%", (unsigned)(m->progress > 100 ? 100 : m->progress));
    centered(g, 6, SMALL, COLOR_MUTED, "Receiving");
    centered(g, 22, MEDIUM, COLOR_TEXT, m->name);
    bar(g, 46, 8, m->progress, COLOR_ACCENT);
    centered(g, 60, MEDIUM, COLOR_ACCENT, percent);
}

static void draw_result(const screen_model_t *m, gfx_t *g, const char *title, uint16_t c)
{
    gfx_fill(g, 0, 0, GFX_W, 4, c);
    centered(g, 16, LARGE, c, title);
    centered(g, 56, SMALL, COLOR_TEXT, m->name);
}

void screens_draw(const screen_model_t *m, gfx_t *g)
{
    gfx_fill(g, 0, 0, GFX_W, GFX_H, COLOR_BG);

    switch (m->id) {
    case SCREEN_BOOT:
        centered(g, 22, MEDIUM, COLOR_ACCENT, "Embroidery Connect");
        centered(g, 48, SMALL, COLOR_MUTED, "Starting...");
        break;
    case SCREEN_STORAGE_ERROR:
        centered(g, 22, MEDIUM, COLOR_RED, "Storage error");
        centered(g, 48, SMALL, COLOR_TEXT, "Open the web page");
        break;
    case SCREEN_HOLD:
        centered(g, 23, MEDIUM, COLOR_TEXT, "Keep holding to");
        centered(g, 41, MEDIUM, COLOR_TEXT, "forget Wi-Fi");
        break;
    case SCREEN_FORGETTING:
        centered(g, 32, MEDIUM, COLOR_TEXT, "Forgetting Wi-Fi");
        break;
    case SCREEN_RECEIVING:
        draw_receiving(m, g);
        break;
    case SCREEN_SAVING:
        centered(g, 20, MEDIUM, COLOR_AMBER, "Saving...");
        centered(g, 48, SMALL, COLOR_TEXT, m->name);
        break;
    case SCREEN_SAVED:
        draw_result(m, g, "Saved", COLOR_ACCENT);
        break;
    case SCREEN_FAILED:
        draw_result(m, g, "Failed", COLOR_RED);
        break;
    case SCREEN_PAIRING:
        draw_pairing(m, g);
        break;
    case SCREEN_SETUP:
        draw_setup(m, g);
        break;
    case SCREEN_CONNECTING:
        centered(g, 32, MEDIUM, COLOR_TEXT, "Joining Wi-Fi");
        break;
    case SCREEN_WIFI_FAILED:
        centered(g, 4, MEDIUM, COLOR_RED, "Wi-Fi failed");
        gfx_text_wrap(g, 2, 26, SMALL, COLOR_TEXT, m->message, SMALL_COLS, 4);
        break;
    case SCREEN_ACCESS:
        draw_access(m, g);
        break;
    case SCREEN_STORAGE:
        draw_storage(m, g);
        break;
    case SCREEN_DESIGN:
        draw_design(m, g);
        break;
    }
}
