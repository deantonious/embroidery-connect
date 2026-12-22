#include "screens.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "icons.h"

/* The web page's dark theme. */
#define COLOR_BG GFX_RGB(0x08, 0x08, 0x08) /* stays neutral in RGB565 */
#define COLOR_SURFACE GFX_RGB(0x24, 0x22, 0x21)
#define COLOR_BORDER GFX_RGB(0x3a, 0x37, 0x34)
#define COLOR_TEXT GFX_RGB(0xf5, 0xf5, 0xf4)
#define COLOR_MUTED GFX_RGB(0xa8, 0xa2, 0x9e)
#define COLOR_ACCENT GFX_RGB(0x2d, 0xd4, 0xbf)
#define COLOR_AMBER GFX_RGB(0xfb, 0xbf, 0x24)
#define COLOR_RED GFX_RGB(0xf8, 0x71, 0x71)
#define COLOR_PAIRING GFX_RGB(0xc0, 0x84, 0xfc)
#define COLOR_WHITE GFX_RGB(0xff, 0xff, 0xff)
#define COLOR_BLACK GFX_RGB(0, 0, 0)
#define COLOR_PAPER GFX_RGB(0xf4, 0xef, 0xe6) /* design_preview's background */

#define SMALL (&gfx_font_small)
#define MEDIUM (&gfx_font_medium)

#define MARGIN 4
#define LINE 13 /* pitch of small text */

static void centered_at(gfx_t *g, int cx, int y, const gfx_font_t *f, uint16_t c, const char *text, int max_w)
{
    int w = gfx_text_width(f, text);
    gfx_text_fit(g, cx - (w > max_w ? max_w : w) / 2, y, f, c, text, max_w);
}

static void centered(gfx_t *g, int y, const gfx_font_t *f, uint16_t c, const char *text)
{
    centered_at(g, GFX_W / 2, y, f, c, text, GFX_W - 2 * MARGIN);
}

/* The medium font where the text fits it, else the small one. */
static const gfx_font_t *fitting(const char *text, int max_w)
{
    return gfx_text_width(MEDIUM, text) <= max_w ? MEDIUM : SMALL;
}

static void header(gfx_t *g, const gfx_icon_t *icon, uint16_t c, const char *title)
{
    gfx_icon(g, MARGIN + 2, 3, icon, c);
    gfx_text_fit(g, MARGIN + 2 + icon->w + 5, 5, SMALL, c, title, GFX_W - 2 * MARGIN - icon->w - 7);
}

static void bar(gfx_t *g, int y, int h, unsigned part, unsigned whole, uint16_t c)
{
    const int x = 2 * MARGIN, w = GFX_W - 2 * x;
    part = part > whole ? whole : part;
    gfx_round_rect(g, x, y, w, h, h / 2, COLOR_SURFACE);
    int filled = w * part / whole;
    if (filled > 0) {
        /* Never narrower than it is high, which keeps the ends round. */
        gfx_round_rect(g, x, y, filled < h ? h : filled, h, h / 2, c);
    }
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

static void format_code(char out[10], const char *code)
{
    snprintf(out, 10, "%.4s %.4s", code, strlen(code) > 4 ? code + 4 : "");
}

/* Each digit on its own tile, in two groups of four. */
static void code_tiles(gfx_t *g, int y, const char *code, uint16_t tile, uint16_t ink)
{
    const int w = 16, h = 27, gap = 2, group_gap = 8;
    int x = (GFX_W - (8 * w + 6 * gap + group_gap)) / 2;
    size_t length = strlen(code);
    for (int i = 0; i < 8; i++) {
        gfx_round_rect(g, x, y, w, h, 4, tile);
        if ((size_t)i < length) {
            char digit[2] = {code[i], '\0'};
            centered_at(g, x + w / 2, y + (h - gfx_font_digits.cap_height) / 2, &gfx_font_digits, ink, digit, w);
        }
        x += w + (i == 3 ? group_gap : gap);
    }
}

/* A filled circle with an icon, a title and a line or two below. */
static void notice(gfx_t *g, const gfx_icon_t *icon, uint16_t c, const char *title, const char *detail)
{
    const int d = 34;
    gfx_round_rect(g, (GFX_W - d) / 2, 5, d, d, d / 2, c);
    gfx_icon(g, (GFX_W - icon->w) / 2, 5 + (d - icon->h) / 2, icon, COLOR_BG);
    centered(g, 47, fitting(title, GFX_W - 2 * MARGIN), COLOR_TEXT, title);
    centered(g, 65, SMALL, COLOR_MUTED, detail);
}

static void draw_boot(gfx_t *g)
{
    gfx_icon(g, (GFX_W - icon_logo.w) / 2, 2, &icon_logo, COLOR_TEXT);
    centered(g, 49, MEDIUM, COLOR_TEXT, "Embroidery Connect");
    centered(g, 67, SMALL, COLOR_ACCENT, "Starting\xe2\x80\xa6");
}

static void draw_access(const screen_model_t *m, gfx_t *g)
{
    header(g, &icon_lock, COLOR_ACCENT, "Access code");
    code_tiles(g, 19, m->code, COLOR_SURFACE, COLOR_TEXT);

    /* A name too long for the line is cut before ".local", not through it. */
    const char *suffix = ".local";
    int room = GFX_W - 2 * MARGIN;
    int suffix_w = gfx_text_width(SMALL, suffix);
    int name_w = gfx_text_width(SMALL, m->hostname);
    name_w = name_w > room - suffix_w ? room - suffix_w : name_w;
    int x = (GFX_W - name_w - suffix_w) / 2;
    x += gfx_text_fit(g, x, 53, SMALL, COLOR_TEXT, m->hostname, name_w);
    gfx_text_fit(g, x, 53, SMALL, COLOR_TEXT, suffix, suffix_w);
    centered(g, 67, SMALL, COLOR_MUTED, m->ip);
}

static void draw_pairing(const screen_model_t *m, gfx_t *g)
{
    header(g, &icon_lock, COLOR_PAIRING, "Pairing");
    code_tiles(g, 19, m->code, gfx_mix(COLOR_BG, COLOR_PAIRING, 72), COLOR_TEXT);
    bar(g, 52, 6, m->seconds_left, SCREEN_PAIRING_SECONDS, COLOR_PAIRING);
    char left[40];
    snprintf(left, sizeof(left), "Open the web page \xc2\xb7 %u s", (unsigned)m->seconds_left);
    centered(g, 66, SMALL, COLOR_MUTED, left);
}

static void draw_storage(const screen_model_t *m, gfx_t *g)
{
    const bool sd = strcmp(m->backend, "SD") == 0;
    const int column = 67, width = GFX_W - column - 1;

    unsigned percent = 0;
    char free_line[24] = "Space", total_line[24] = "unknown";
    char used[8] = "?";
    if (m->space_known && m->total_bytes > 0) {
        uint64_t free_bytes = m->free_bytes < m->total_bytes ? m->free_bytes : m->total_bytes;
        percent = (m->total_bytes - free_bytes) * 100 / m->total_bytes;
        char bytes[16];
        format_bytes(bytes, sizeof(bytes), free_bytes);
        snprintf(free_line, sizeof(free_line), "%s free", bytes);
        format_bytes(bytes, sizeof(bytes), m->total_bytes);
        snprintf(total_line, sizeof(total_line), "of %s", bytes);
        snprintf(used, sizeof(used), "%u%%", percent);
    }

    uint16_t level = percent >= 98 ? COLOR_RED : percent >= 90 ? COLOR_AMBER : COLOR_ACCENT;
    const int ring_x = MARGIN, ring_y = 10, d = 60;
    gfx_ring(g, ring_x, ring_y, d, 7, percent, level, COLOR_SURFACE);
    centered_at(g, ring_x + d / 2, ring_y + 20, MEDIUM, COLOR_TEXT, used, d - 16);
    centered_at(g, ring_x + d / 2, ring_y + 34, SMALL, COLOR_MUTED, "used", d - 16);

    gfx_icon(g, column, 3, sd ? &icon_sd : &icon_chip, COLOR_ACCENT);
    gfx_text_fit(g, column + 15, 5, SMALL, COLOR_ACCENT, sd ? "SD card" : "Internal", width - 15);
    const gfx_font_t *f = fitting(free_line, width);
    gfx_text_fit(g, column, f == MEDIUM ? 21 : 22, f, COLOR_TEXT, free_line, width);
    gfx_text_fit(g, column, 37, SMALL, COLOR_MUTED, total_line, width);

    char count[24];
    snprintf(count, sizeof(count), "%" PRIu32 " %s", m->design_count, m->design_count == 1 ? "design" : "designs");
    gfx_text_fit(g, column, 51, SMALL, COLOR_TEXT, count, width);

    uint16_t c = m->usb_host ? COLOR_ACCENT : COLOR_MUTED;
    gfx_icon(g, column, 64, &icon_usb, c);
    gfx_text_fit(g, column + 15, 66, SMALL, c, m->usb_host ? "Connected" : "No machine", width - 15);
}

static void draw_swatches(gfx_t *g, int x, int y, const design_info_t *info)
{
    const int d = 7, pitch = 9;
    int total = info->swatch_count;
    int shown = total > DESIGN_SWATCHES ? 5 : total;
    for (int i = 0; i < shown; i++) {
        /* A rim, so that black thread shows on the dark background. */
        gfx_round_rect(g, x + i * pitch, y, d + 1, d + 1, (d + 1) / 2, COLOR_MUTED);
        gfx_round_rect(g, x + i * pitch + 1, y + 1, d - 1, d - 1, (d - 1) / 2, info->swatches[i]);
    }
    if (total > shown) {
        char more[8];
        snprintf(more, sizeof(more), "+%d", total - shown);
        gfx_text_fit(g, x + shown * pitch + 2, y, SMALL, COLOR_MUTED, more, GFX_W - (x + shown * pitch + 2));
    }
}

static void draw_position(const screen_model_t *m, gfx_t *g, int x, int y)
{
    if (m->position_total == 0) {
        return;
    }
    char text[16];
    snprintf(text, sizeof(text), "%u/%u", (unsigned)m->position, (unsigned)m->position_total);
    int w = gfx_text_width(SMALL, text) + 12;
    gfx_round_rect(g, x, y, w, 13, 6, COLOR_SURFACE);
    gfx_text_fit(g, x + 6, y + 2, SMALL, COLOR_ACCENT, text, w);
}

static void draw_design(const screen_model_t *m, gfx_t *g)
{
    const int card = 74, column = card + 9, width = GFX_W - column - 2;
    const bool preview = m->has_preview && m->preview != NULL;

    char name[sizeof(m->name)];
    snprintf(name, sizeof(name), "%s", m->name);
    const char *extension = "";
    char *dot = strrchr(name, '.');
    if (dot != NULL && dot != name && design_preview_supported(dot)) {
        *dot = '\0';
        extension = dot + 1;
    }

    if (preview) {
        gfx_round_rect(g, 3, 3, card, card, 9, COLOR_PAPER);
        gfx_image(g, 4, 4, PREVIEW_SIZE, PREVIEW_SIZE, 8, m->preview);
    } else {
        gfx_round_rect(g, 3, 3, card, card, 9, COLOR_BORDER);
        gfx_round_rect(g, 4, 4, card - 2, card - 2, 8, COLOR_SURFACE);
        gfx_icon(g, 3 + (card - icon_file.w) / 2, 17, &icon_file, COLOR_MUTED);
        char label[5] = "";
        for (int i = 0; i < 4 && extension[i] != '\0'; i++) {
            char ch = extension[i];
            label[i] = ch >= 'a' && ch <= 'z' ? ch - 'a' + 'A' : ch;
        }
        centered_at(g, 3 + card / 2, 55, MEDIUM, COLOR_TEXT, label, card - 8);
    }

    int lines = gfx_text_wrap(g, column, 5, SMALL, COLOR_TEXT, name, width, 2, LINE, GFX_LEFT);
    /* A one-line name leaves air above the details rather than a hole below them. */
    int y = lines > 1 ? 32 : 27;
    char text[32];

    const design_info_t *info = &m->info;
    bool known = info->width != 0 || info->height != 0 || info->stitches != 0 || info->colors != 0;
    if (known) {
        unsigned w = (info->width + 5) / 10, h = (info->height + 5) / 10;
        snprintf(text, sizeof(text), "%u \xc3\x97 %u mm", w, h);
        if (gfx_text_width(SMALL, text) > width) {
            snprintf(text, sizeof(text), "%u\xc3\x97%u mm", w, h);
        }
        if (gfx_text_width(SMALL, text) > width) {
            snprintf(text, sizeof(text), "%u\xc3\x97%u", w, h);
        }
        gfx_text_fit(g, column, y, SMALL, COLOR_MUTED, text, width);
        char count[16];
        format_count(count, sizeof(count), info->stitches);
        snprintf(text, sizeof(text), "%s st", count);
        gfx_text_fit(g, column, y + 12, SMALL, COLOR_MUTED, text, width);
        draw_swatches(g, column, y + 24, info);
    } else {
        format_bytes(text, sizeof(text), m->file_size);
        if (!preview) {
            y += 12 * gfx_text_wrap(g, column, y, SMALL, COLOR_AMBER, "Can't preview", width, 2, 12, GFX_LEFT);
        }
        gfx_text_fit(g, column, y, SMALL, COLOR_MUTED, text, width);
    }
    draw_position(m, g, column, 66);
}

static void draw_setup(const screen_model_t *m, gfx_t *g)
{
    char code[10];
    format_code(code, m->code);
    int size = m->qr_size > SCREEN_QR_MAX ? SCREEN_QR_MAX : m->qr_size;

    if (size == 0) {
        header(g, &icon_wifi, COLOR_ACCENT, "Join Wi-Fi");
        int room = GFX_W - 2 * MARGIN;
        int lines = gfx_text_wrap(NULL, 0, 0, SMALL, 0, m->ssid, room, 2, LINE, GFX_CENTER);
        gfx_text_wrap(g, MARGIN, lines > 1 ? 21 : 27, SMALL, COLOR_TEXT, m->ssid, room, 2, LINE, GFX_CENTER);
        centered(g, 48, SMALL, COLOR_MUTED, "Access code");
        gfx_round_rect(g, 34, 59, GFX_W - 68, 19, 5, COLOR_SURFACE);
        centered(g, 63, MEDIUM, COLOR_TEXT, code);
        return;
    }

    /* 2 px per module on a white tile with a 3 module quiet zone, so phones can read it. */
    const int quiet = 3, module = 2;
    int tile = (size + 2 * quiet) * module;
    int left = 2, top = (GFX_H - tile) / 2;
    gfx_round_rect(g, left, top, tile, tile, 5, COLOR_WHITE);
    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            if (m->qr[y][x / 8] & (0x80 >> (x % 8))) {
                gfx_fill(g, left + (quiet + x) * module, top + (quiet + y) * module, module, module, COLOR_BLACK);
            }
        }
    }

    int column = left + tile + 6;
    int width = GFX_W - column - 1;
    gfx_icon(g, column, 4, &icon_wifi, COLOR_ACCENT);
    gfx_text_fit(g, column + 15, 6, SMALL, COLOR_ACCENT, "Join Wi-Fi", width - 15);
    gfx_text_wrap(g, column, 22, SMALL, COLOR_TEXT, m->ssid, width, 3, LINE, GFX_LEFT);
    const gfx_font_t *f = fitting(code, width);
    gfx_fill(g, column, 60, width, 1, COLOR_BORDER);
    gfx_text_fit(g, column, f == MEDIUM ? 65 : 66, f, COLOR_TEXT, code, width);
}

/* The reasons come in lower case, to follow a colon on the web page. */
static void draw_wifi_failed(const screen_model_t *m, gfx_t *g)
{
    char message[sizeof(m->message)];
    snprintf(message, sizeof(message), "%s", m->message);
    if (message[0] >= 'a' && message[0] <= 'z') {
        message[0] += 'A' - 'a';
    }
    header(g, &icon_wifi, COLOR_RED, "Wi-Fi failed");
    gfx_text_wrap(g, MARGIN + 2, 24, SMALL, COLOR_TEXT, message, GFX_W - 2 * MARGIN - 4, 4, LINE, GFX_LEFT);
}

static void draw_receiving(const screen_model_t *m, gfx_t *g)
{
    unsigned progress = m->progress > 100 ? 100 : m->progress;
    header(g, &icon_download, COLOR_ACCENT, "Receiving");
    centered(g, 24, MEDIUM, COLOR_TEXT, m->name);
    bar(g, 43, 9, progress, 100, COLOR_ACCENT);
    char percent[8];
    snprintf(percent, sizeof(percent), "%u%%", progress);
    centered(g, 61, MEDIUM, COLOR_ACCENT, percent);
}

void screens_draw(const screen_model_t *m, gfx_t *g)
{
    gfx_fill(g, 0, 0, GFX_W, GFX_H, COLOR_BG);

    switch (m->id) {
    case SCREEN_BOOT:
        draw_boot(g);
        break;
    case SCREEN_STORAGE_ERROR:
        notice(g, &icon_sd_large, COLOR_RED, "Storage error", "Open the web page");
        break;
    case SCREEN_HOLD:
        notice(g, &icon_press, COLOR_AMBER, "Keep holding", "to forget Wi-Fi");
        break;
    case SCREEN_FORGETTING:
        notice(g, &icon_wifi_off, COLOR_AMBER, "Forgetting Wi-Fi", "One moment\xe2\x80\xa6");
        break;
    case SCREEN_RECEIVING:
        draw_receiving(m, g);
        break;
    case SCREEN_SAVING:
        notice(g, &icon_save, COLOR_AMBER, "Saving\xe2\x80\xa6", m->name);
        break;
    case SCREEN_SAVED:
        notice(g, &icon_check, COLOR_ACCENT, "Saved", m->name);
        break;
    case SCREEN_FAILED:
        notice(g, &icon_cross, COLOR_RED, "Failed", m->name);
        break;
    case SCREEN_PAIRING:
        draw_pairing(m, g);
        break;
    case SCREEN_SETUP:
        draw_setup(m, g);
        break;
    case SCREEN_CONNECTING:
        notice(g, &icon_wifi_large, COLOR_ACCENT, "Joining Wi-Fi", "One moment\xe2\x80\xa6");
        break;
    case SCREEN_WIFI_FAILED:
        draw_wifi_failed(m, g);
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
