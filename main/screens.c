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
    centered_at(g, g->w / 2, y, f, c, text, g->w - 2 * MARGIN);
}

/* The medium font where the text fits it, else the small one. */
static const gfx_font_t *fitting(const char *text, int max_w)
{
    return gfx_text_width(MEDIUM, text) <= max_w ? MEDIUM : SMALL;
}

/* The IP address on one line, whatever its length: at worst 78 pixels wide. */
static void ip_line(gfx_t *g, int x, int y, const char *ip, int max_w, gfx_align_t align)
{
    const gfx_font_t *f = SMALL;
    if (gfx_text_width(f, ip) > max_w) {
        f = &gfx_font_tiny;
        y += SMALL->cap_height - f->cap_height; /* on the same baseline */
    }
    const int w = gfx_text_width(f, ip), last = g->w - 1 - w;
    if (align == GFX_CENTER) {
        x += (max_w - w) / 2;
    }
    x = x > last ? last : x; /* closer to a large QR code rather than cut */
    gfx_text_fit(g, x, y, f, COLOR_MUTED, ip, g->w - x);
}

static void header(gfx_t *g, const gfx_icon_t *icon, uint16_t c, const char *title)
{
    gfx_icon(g, MARGIN + 2, 3, icon, c);
    gfx_text_fit(g, MARGIN + 2 + icon->w + 5, 5, SMALL, c, title, g->w - 2 * MARGIN - icon->w - 7);
}

static void bar(gfx_t *g, int y, int h, unsigned part, unsigned whole, uint16_t c)
{
    const int x = 2 * MARGIN, w = g->w - 2 * x;
    part = part > whole ? whole : part;
    gfx_round_rect(g, x, y, w, h, h / 2, COLOR_SURFACE);
    int filled = w * part / whole;
    if (part > 0) {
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
    int x = (g->w - (8 * w + 6 * gap + group_gap)) / 2;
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
    gfx_round_rect(g, (g->w - d) / 2, 5, d, d, d / 2, c);
    gfx_icon(g, (g->w - icon->w) / 2, 5 + (d - icon->h) / 2, icon, COLOR_BG);
    centered(g, 47, fitting(title, g->w - 2 * MARGIN), COLOR_TEXT, title);
    centered(g, 65, SMALL, COLOR_MUTED, detail);
}

/* For an unreadable card the screen can say what is wrong and what helps. */
static void storage_error_text(const screen_model_t *m, char *title, size_t size, const char **detail)
{
    *detail = "Open the web page";
    if (m->card_fs[0] == '\0') {
        snprintf(title, size, "Storage error");
    } else if (strcmp(m->card_fs, "exFAT") == 0 || strcmp(m->card_fs, "NTFS") == 0) {
        snprintf(title, size, "Card is %s", m->card_fs);
        *detail = "Use FAT32";
    } else if (strcmp(m->card_fs, "GPT") == 0) {
        snprintf(title, size, "Card uses GPT");
        *detail = "Use FAT32";
    } else if (strcmp(m->card_fs, "read error") == 0) {
        snprintf(title, size, "Card read error");
    } else {
        snprintf(title, size, "Card not readable");
    }
}

static void draw_boot(gfx_t *g)
{
    gfx_icon(g, (g->w - icon_logo.w) / 2, 2, &icon_logo, COLOR_TEXT);
    centered(g, 49, MEDIUM, COLOR_TEXT, "Embroidery Connect");
    centered(g, 67, SMALL, COLOR_ACCENT, "Starting\xe2\x80\xa6");
}

/* The device's name and IP address, on the bottom two lines. */
static void draw_where(const screen_model_t *m, gfx_t *g)
{
    /* A name too long for the line is cut before ".local", not through it. */
    const char *suffix = ".local";
    int room = g->w - 2 * MARGIN;
    int suffix_w = gfx_text_width(SMALL, suffix);
    int name_w = gfx_text_width(SMALL, m->hostname);
    name_w = name_w > room - suffix_w ? room - suffix_w : name_w;
    int x = (g->w - name_w - suffix_w) / 2;
    x += gfx_text_fit(g, x, 53, SMALL, COLOR_TEXT, m->hostname, name_w);
    gfx_text_fit(g, x, 53, SMALL, COLOR_TEXT, suffix, suffix_w);
    centered(g, 67, SMALL, COLOR_MUTED, m->ip);
}

static void draw_access(const screen_model_t *m, gfx_t *g)
{
    header(g, &icon_lock, COLOR_ACCENT, "Access code");
    code_tiles(g, 19, m->code, COLOR_SURFACE, COLOR_TEXT);
    draw_where(m, g);
}

typedef struct {
    int bars; /* 0-4 */
    const char *word;
    uint16_t color;
    char dbm[12];
} signal_t;

static void describe_signal(const screen_model_t *m, signal_t *s)
{
    static const char *const words[] = {"No signal", "Weak", "Fair", "Good", "Strong"};
    const int dbm = m->signal;
    s->bars = dbm == 0 ? 0 : dbm >= -55 ? 4 : dbm >= -67 ? 3 : dbm >= -75 ? 2 : 1;
    s->word = words[s->bars];
    s->color = s->bars > 1 ? COLOR_ACCENT : COLOR_AMBER;
    s->dbm[0] = '\0';
    if (dbm != 0) {
        snprintf(s->dbm, sizeof(s->dbm), "%d dBm", dbm);
    }
}

#define SIGNAL_W 46

static void signal_bars(gfx_t *g, int x, int bottom, const signal_t *s)
{
    for (int i = 0; i < 4; i++) {
        const int h = 9 + 9 * i;
        gfx_round_rect(g, x + i * 12, bottom - h, 10, h, 3, i < s->bars ? s->color : COLOR_BORDER);
    }
}

static void draw_wifi(const screen_model_t *m, gfx_t *g)
{
    signal_t signal;
    describe_signal(m, &signal);
    signal_bars(g, MARGIN + 2, 43, &signal);

    const int column = MARGIN + 2 + SIGNAL_W + 7, width = g->w - column - 2;
    const uint16_t c = signal.bars > 1 ? COLOR_TEXT : signal.color;
    int x = column + gfx_text_fit(g, column, 7, MEDIUM, c, signal.word, width) + 5;
    /* The number is for who wants to know: left out rather than cut. */
    if (gfx_text_width(SMALL, signal.dbm) <= g->w - 1 - x) {
        gfx_text_fit(g, x, 9, SMALL, COLOR_MUTED, signal.dbm, g->w - x);
    }
    gfx_text_wrap(g, column, 24, SMALL, COLOR_TEXT, m->ssid, width, 2, 12, GFX_LEFT);
    draw_where(m, g);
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

typedef struct {
    bool known;
    unsigned percent; /* used */
    uint16_t level;   /* the ring's color */
    char used[8], free[16], total[16];
} space_t;

static void describe_space(const screen_model_t *m, space_t *s)
{
    *s = (space_t){.used = "?"};
    s->known = m->space_known && m->total_bytes > 0;
    if (s->known) {
        uint64_t free_bytes = m->free_bytes < m->total_bytes ? m->free_bytes : m->total_bytes;
        s->percent = (m->total_bytes - free_bytes) * 100 / m->total_bytes;
        format_bytes(s->free, sizeof(s->free), free_bytes);
        format_bytes(s->total, sizeof(s->total), m->total_bytes);
        snprintf(s->used, sizeof(s->used), "%u%%", s->percent);
    }
    s->level = s->percent >= 98 ? COLOR_RED : s->percent >= 90 ? COLOR_AMBER : COLOR_ACCENT;
}

static void draw_storage(const screen_model_t *m, gfx_t *g)
{
    const bool sd = strcmp(m->backend, "SD") == 0;
    const int column = 67, width = g->w - column - 1;

    space_t space;
    describe_space(m, &space);
    char free_line[24] = "Space", total_line[24] = "unknown";
    if (space.known) {
        snprintf(free_line, sizeof(free_line), "%s free", space.free);
        snprintf(total_line, sizeof(total_line), "of %s", space.total);
    }

    const int ring_x = MARGIN, ring_y = 10, d = 60;
    gfx_ring(g, ring_x, ring_y, d, 7, space.percent, space.level, COLOR_SURFACE);
    centered_at(g, ring_x + d / 2, ring_y + 20, MEDIUM, COLOR_TEXT, space.used, d - 16);
    centered_at(g, ring_x + d / 2, ring_y + 34, SMALL, COLOR_MUTED, "used", d - 16);

    const uint16_t accent = m->card_unused ? COLOR_AMBER : COLOR_ACCENT;
    gfx_icon(g, column, 3, sd || m->card_unused ? &icon_sd : &icon_chip, accent);
    gfx_text_fit(g, column + 15, 5, SMALL, accent,
                 m->card_unused ? "Card unused" : sd ? "SD card" : "Internal", width - 15);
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

#define SWATCH_D 7
#define SWATCH_PITCH 9

static int swatches_shown(const design_info_t *info)
{
    return info->swatch_count > DESIGN_SWATCHES ? 5 : info->swatch_count;
}

static void more_label(char *out, size_t size, const design_info_t *info)
{
    snprintf(out, size, "+%d", info->swatch_count - swatches_shown(info));
}

/* What draw_swatches covers, for centring. */
static int swatches_width(const design_info_t *info)
{
    int shown = swatches_shown(info);
    if (info->swatch_count > shown) {
        char more[8];
        more_label(more, sizeof(more), info);
        return shown * SWATCH_PITCH + 2 + gfx_text_width(SMALL, more);
    }
    return shown > 0 ? (shown - 1) * SWATCH_PITCH + SWATCH_D + 1 : 0;
}

static void draw_swatches(gfx_t *g, int x, int y, const design_info_t *info)
{
    const int d = SWATCH_D, pitch = SWATCH_PITCH;
    int total = info->swatch_count;
    int shown = swatches_shown(info);
    for (int i = 0; i < shown; i++) {
        /* A rim, so that black thread shows on the dark background. */
        gfx_round_rect(g, x + i * pitch, y, d + 1, d + 1, (d + 1) / 2, COLOR_MUTED);
        gfx_round_rect(g, x + i * pitch + 1, y + 1, d - 1, d - 1, (d - 1) / 2, info->swatches[i]);
    }
    if (total > shown) {
        char more[8];
        more_label(more, sizeof(more), info);
        gfx_text_fit(g, x + shown * pitch + 2, y, SMALL, COLOR_MUTED, more, g->w - (x + shown * pitch + 2));
    }
}

/* A pill starting at x, or centred on it. */
static void draw_position(const screen_model_t *m, gfx_t *g, int x, int y, bool centre)
{
    if (m->position_total == 0) {
        return;
    }
    char text[16];
    snprintf(text, sizeof(text), "%u/%u", (unsigned)m->position, (unsigned)m->position_total);
    int w = gfx_text_width(SMALL, text) + 12;
    x -= centre ? w / 2 : 0;
    gfx_round_rect(g, x, y, w, 13, 6, COLOR_SURFACE);
    gfx_text_fit(g, x + 6, y + 2, SMALL, COLOR_ACCENT, text, w);
}

/* The name without a design's extension, which is returned. */
static const char *split_name(const char *file, char *name, size_t size)
{
    snprintf(name, size, "%s", file);
    char *dot = strrchr(name, '.');
    if (dot != NULL && dot != name && design_preview_supported(dot)) {
        *dot = '\0';
        return dot + 1;
    }
    return "";
}

#define CARD 74

/* The preview, or a card naming the file type. True when there is a preview. */
static bool draw_card(const screen_model_t *m, gfx_t *g, int x, int y, const char *extension)
{
    if (m->has_preview && m->preview != NULL) {
        gfx_round_rect(g, x, y, CARD, CARD, 9, COLOR_PAPER);
        gfx_image(g, x + 1, y + 1, PREVIEW_SIZE, PREVIEW_SIZE, 8, m->preview);
        return true;
    }
    gfx_round_rect(g, x, y, CARD, CARD, 9, COLOR_BORDER);
    gfx_round_rect(g, x + 1, y + 1, CARD - 2, CARD - 2, 8, COLOR_SURFACE);
    gfx_icon(g, x + (CARD - icon_file.w) / 2, y + 14, &icon_file, COLOR_MUTED);
    char label[5] = "";
    for (int i = 0; i < 4 && extension[i] != '\0'; i++) {
        char ch = extension[i];
        label[i] = ch >= 'a' && ch <= 'z' ? ch - 'a' + 'A' : ch;
    }
    centered_at(g, x + CARD / 2, y + 52, MEDIUM, COLOR_TEXT, label, CARD - 8);
    return false;
}

static bool info_known(const design_info_t *info)
{
    return info->width != 0 || info->height != 0 || info->stitches != 0 || info->colors != 0;
}

/* In mm, losing the spaces and then the unit when max_w is short. */
static void format_size(char *out, size_t size, const design_info_t *info, int max_w)
{
    unsigned w = (info->width + 5) / 10, h = (info->height + 5) / 10;
    snprintf(out, size, "%u \xc3\x97 %u mm", w, h);
    if (gfx_text_width(SMALL, out) > max_w) {
        snprintf(out, size, "%u\xc3\x97%u mm", w, h);
    }
    if (gfx_text_width(SMALL, out) > max_w) {
        snprintf(out, size, "%u\xc3\x97%u", w, h);
    }
}

static void format_stitches(char *out, size_t size, const design_info_t *info)
{
    char count[16];
    format_count(count, sizeof(count), info->stitches);
    snprintf(out, size, "%s st", count);
}

static void draw_design(const screen_model_t *m, gfx_t *g)
{
    const int column = CARD + 9, width = g->w - column - 2;
    char name[sizeof(m->name)];
    const char *extension = split_name(m->name, name, sizeof(name));
    if (m->details == 0) {
        draw_card(m, g, (g->w - CARD) / 2, 3, extension);
        return;
    }
    const bool preview = draw_card(m, g, 3, 3, extension);

    int y = 5;
    if (m->details & SHOW_NAME) {
        int lines = gfx_text_wrap(g, column, 5, SMALL, COLOR_TEXT, name, width, 2, LINE, GFX_LEFT);
        /* A one-line name leaves air above the details rather than a hole below them. */
        y = lines > 1 ? 32 : 27;
    }
    char text[32];

    const design_info_t *info = &m->info;
    if (info_known(info)) {
        if (m->details & SHOW_SIZE) {
            format_size(text, sizeof(text), info, width);
            gfx_text_fit(g, column, y, SMALL, COLOR_MUTED, text, width);
            y += 12;
        }
        if (m->details & SHOW_STITCHES) {
            format_stitches(text, sizeof(text), info);
            gfx_text_fit(g, column, y, SMALL, COLOR_MUTED, text, width);
            y += 12;
        }
        if (m->details & SHOW_COLORS) {
            draw_swatches(g, column, y, info);
        }
    } else {
        format_bytes(text, sizeof(text), m->file_size);
        if (!preview) {
            y += 12 * gfx_text_wrap(g, column, y, SMALL, COLOR_AMBER, "Can't preview", width, 2, 12, GFX_LEFT);
        }
        gfx_text_fit(g, column, y, SMALL, COLOR_MUTED, text, width);
    }
    draw_position(m, g, column, 66, false);
}

/* 2 px per module on a white tile with a 3 module quiet zone, so phones can read it. */
#define QR_QUIET 3
#define QR_MODULE 2

static int qr_tile_size(int size)
{
    return (size + 2 * QR_QUIET) * QR_MODULE;
}

static int qr_size(const screen_model_t *m)
{
    return m->qr_size > SCREEN_QR_MAX ? SCREEN_QR_MAX : m->qr_size;
}

static void draw_qr(const screen_model_t *m, gfx_t *g, int left, int top, int size)
{
    int tile = qr_tile_size(size);
    gfx_round_rect(g, left, top, tile, tile, 5, COLOR_WHITE);
    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            if (m->qr[y][x / 8] & (0x80 >> (x % 8))) {
                gfx_fill(g, left + (QR_QUIET + x) * QR_MODULE, top + (QR_QUIET + y) * QR_MODULE, QR_MODULE,
                         QR_MODULE, COLOR_BLACK);
            }
        }
    }
}

static void draw_setup(const screen_model_t *m, gfx_t *g)
{
    char code[10];
    format_code(code, m->code);
    int size = qr_size(m);

    if (size == 0) {
        header(g, &icon_wifi, COLOR_ACCENT, "Join Wi-Fi");
        int room = g->w - 2 * MARGIN;
        int lines = gfx_text_wrap(NULL, 0, 0, SMALL, 0, m->ssid, room, 2, LINE, GFX_CENTER);
        gfx_text_wrap(g, MARGIN, lines > 1 ? 21 : 27, SMALL, COLOR_TEXT, m->ssid, room, 2, LINE, GFX_CENTER);
        centered(g, 48, SMALL, COLOR_MUTED, "Access code");
        gfx_round_rect(g, 34, 59, g->w - 68, 19, 5, COLOR_SURFACE);
        centered(g, 63, MEDIUM, COLOR_TEXT, code);
        return;
    }

    int tile = qr_tile_size(size);
    int left = 2;
    draw_qr(m, g, left, (GFX_SHORT - tile) / 2, size);

    int column = left + tile + 6;
    int width = g->w - column - 1;
    gfx_icon(g, column, 4, &icon_wifi, COLOR_ACCENT);
    gfx_text_fit(g, column + 15, 6, SMALL, COLOR_ACCENT, "Join Wi-Fi", width - 15);
    gfx_text_wrap(g, column, 22, SMALL, COLOR_TEXT, m->ssid, width, 3, LINE, GFX_LEFT);
    const gfx_font_t *f = fitting(code, width);
    gfx_fill(g, column, 60, width, 1, COLOR_BORDER);
    gfx_text_fit(g, column, f == MEDIUM ? 65 : 66, f, COLOR_TEXT, code, width);
}

/* The web page's address as a QR code, with the same in words beside it. */
static void draw_address(const screen_model_t *m, gfx_t *g)
{
    const int size = qr_size(m), tile = size > 0 ? qr_tile_size(size) : 0;
    /* A long name makes a code almost as high as the screen, which then needs the margin. */
    const int left = tile > 70 ? 1 : 6;
    if (size > 0) {
        draw_qr(m, g, left, (GFX_SHORT - tile) / 2, size);
    }
    const int column = size > 0 ? left + tile + 7 : MARGIN + 2, width = g->w - column - 2;
    gfx_icon(g, column, 8, &icon_wifi, COLOR_ACCENT);
    gfx_text_fit(g, column + 15, 10, SMALL, COLOR_ACCENT, "Web page", width - 15);

    const int lines = gfx_text_wrap(g, column, 28, SMALL, COLOR_TEXT, m->hostname, width, 2, 12, GFX_LEFT);
    gfx_text_fit(g, column, 28 + lines * 12, SMALL, COLOR_TEXT, ".local", width);
    ip_line(g, column, lines > 1 ? 67 : 63, m->ip, width, GFX_LEFT);
}

/* The user's own text on what looks like a sewn-on patch. */
static void draw_label(const screen_model_t *m, gfx_t *g)
{
    static const struct {
        uint16_t cloth, ink;
    } patches[SHOW_LABEL_COLORS] = {
        [SHOW_TEAL] = {COLOR_ACCENT, GFX_RGB(4, 47, 46)},
        [SHOW_AMBER] = {COLOR_AMBER, GFX_RGB(69, 26, 3)},
        [SHOW_PINK] = {GFX_RGB(249, 168, 212), GFX_RGB(80, 7, 36)},
        [SHOW_PURPLE] = {COLOR_PAIRING, GFX_RGB(46, 16, 101)},
        [SHOW_WHITE] = {COLOR_TEXT, GFX_RGB(28, 25, 23)},
    };
    const bool upright = g->w == GFX_SHORT;
    const int w = g->w, h = upright ? GFX_LONG : GFX_SHORT;
    const int color = m->color < SHOW_LABEL_COLORS ? m->color : SHOW_TEAL;
    const uint16_t cloth = patches[color].cloth, ink = patches[color].ink;
    gfx_round_rect(g, 2, 2, w - 4, h - 4, 10, cloth);
    const uint16_t thread = gfx_mix(cloth, ink, 170);
    for (int x = 15; x + 5 <= w - 14; x += 9) {
        gfx_fill(g, x, 6, 5, 2, thread);
        gfx_fill(g, x, h - 8, 5, 2, thread);
    }
    for (int y = 15; y + 5 <= h - 14; y += 9) {
        gfx_fill(g, 6, y, 2, 5, thread);
        gfx_fill(g, w - 8, y, 2, 5, thread);
    }

    const int room = w - (upright ? 20 : 28);
    const int medium_lines = upright ? 7 : 3, small_lines = upright ? 7 : 4;
    /* The larger font, unless that would break a word or run out of lines. */
    bool fits = gfx_text_wrap(NULL, 0, 0, MEDIUM, 0, m->text, room, medium_lines + 1, 17, GFX_CENTER) <= medium_lines;
    char word[sizeof(m->text)];
    for (const char *c = m->text; fits && *c != '\0';) {
        size_t length = strcspn(c, " ");
        memcpy(word, c, length);
        word[length] = '\0';
        fits = gfx_text_width(MEDIUM, word) <= room;
        c += length + strspn(c + length, " ");
    }
    const gfx_font_t *f = fits ? MEDIUM : SMALL;
    const int pitch = fits ? 17 : LINE, most = fits ? medium_lines : small_lines;
    int lines = gfx_text_wrap(NULL, 0, 0, f, 0, m->text, room, most, pitch, GFX_CENTER);
    int y = (h - ((lines - 1) * pitch + f->cap_height)) / 2;
    gfx_text_wrap(g, (w - room) / 2, y, f, ink, m->text, room, most, pitch, GFX_CENTER);
}

static void draw_picture(const screen_model_t *m, gfx_t *g)
{
    const int h = g->w == GFX_SHORT ? GFX_LONG : GFX_SHORT;
    if (m->picture != NULL) {
        gfx_image(g, 0, 0, g->w, h, 0, m->picture);
        return;
    }
    gfx_icon(g, (g->w - icon_file.w) / 2, h / 2 - 26, &icon_file, COLOR_MUTED);
    centered(g, h / 2 + 14, SMALL, COLOR_MUTED, "No picture");
}

/* The reasons come in lower case, to follow a colon on the web page. */
static void sentence(char *out, size_t size, const char *reason)
{
    snprintf(out, size, "%s", reason);
    if (out[0] >= 'a' && out[0] <= 'z') {
        out[0] += 'A' - 'a';
    }
}

static void draw_wifi_failed(const screen_model_t *m, gfx_t *g)
{
    char message[sizeof(m->message)];
    sentence(message, sizeof(message), m->message);
    header(g, &icon_wifi, COLOR_RED, "Wi-Fi failed");
    gfx_text_wrap(g, MARGIN + 2, 24, SMALL, COLOR_TEXT, message, g->w - 2 * MARGIN - 4, 4, LINE, GFX_LEFT);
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

/*
 * Portrait, GFX_SHORT x GFX_LONG: the same pieces stacked, with centred text.
 */

/* Text of the medium or small font, wrapped and centred. Returns the lines used. */
static int stacked(gfx_t *g, int y, const gfx_font_t *f, uint16_t c, const char *text, int max_lines, int pitch)
{
    return gfx_text_wrap(g, 2, y, f, c, text, g->w - 4, max_lines, pitch, GFX_CENTER);
}

/* An icon and a short title side by side, centred. */
static void title_row(gfx_t *g, int y, const gfx_icon_t *icon, uint16_t c, const char *title)
{
    const int gap = 2;
    int room = g->w - icon->w - gap;
    int w = gfx_text_width(SMALL, title);
    w = w > room ? room : w;
    int x = (g->w - icon->w - gap - w) / 2;
    gfx_icon(g, x, y, icon, c);
    gfx_text_fit(g, x + icon->w + gap, y + 2, SMALL, c, title, room);
}

static void code_grid(gfx_t *g, int y, const char *code, uint16_t tile, uint16_t ink)
{
    const int w = 17, h = 25, gap = 2;
    size_t length = strlen(code);
    for (int i = 0; i < 8; i++) {
        int x = (g->w - (4 * w + 3 * gap)) / 2 + (i % 4) * (w + gap);
        int top = y + (i / 4) * (h + 2);
        gfx_round_rect(g, x, top, w, h, 4, tile);
        if ((size_t)i < length) {
            char digit[2] = {code[i], '\0'};
            centered_at(g, x + w / 2, top + (h - gfx_font_digits.cap_height) / 2, &gfx_font_digits, ink, digit, w);
        }
    }
}

static void portrait_notice(gfx_t *g, const gfx_icon_t *icon, uint16_t c, const char *title, const char *detail)
{
    const int d = 40;
    gfx_round_rect(g, (g->w - d) / 2, 24, d, d, d / 2, c);
    gfx_icon(g, (g->w - icon->w) / 2, 24 + (d - icon->h) / 2, icon, COLOR_BG);
    int lines = stacked(g, 80, MEDIUM, COLOR_TEXT, title, 2, 17);
    stacked(g, 84 + lines * 17, SMALL, COLOR_MUTED, detail, 3, LINE);
}

/* Placed by hand: wrapping would break inside "Wi-Fi". */
static void portrait_hold(gfx_t *g)
{
    portrait_notice(g, &icon_press, COLOR_AMBER, "Keep holding", "to forget");
    centered(g, 118 + LINE, SMALL, COLOR_MUTED, "Wi-Fi");
}

static void portrait_boot(gfx_t *g)
{
    gfx_icon(g, (g->w - icon_logo.w) / 2, 28, &icon_logo, COLOR_TEXT);
    /* In the medium size "Embroidery" would touch both edges. */
    centered(g, 84, SMALL, COLOR_TEXT, "Embroidery");
    centered(g, 84 + LINE, SMALL, COLOR_TEXT, "Connect");
    centered(g, 122, SMALL, COLOR_ACCENT, "Starting\xe2\x80\xa6");
}

/* The name breaks at its dashes, and ".local" keeps a line of its own when they don't fit one. */
static void portrait_hostname(const screen_model_t *m, gfx_t *g, int one_line_y, int top)
{
    char address[sizeof(m->hostname) + 8];
    snprintf(address, sizeof(address), "%s.local", m->hostname);
    const int room = g->w - 4;
    if (gfx_text_width(SMALL, address) <= room) {
        centered_at(g, g->w / 2, one_line_y, SMALL, COLOR_TEXT, address, room);
        return;
    }
    int lines = gfx_text_wrap(NULL, 0, 0, SMALL, 0, m->hostname, room, 2, LINE, GFX_CENTER);
    int y = lines > 1 ? top : top + 6;
    stacked(g, y, SMALL, COLOR_TEXT, m->hostname, 2, LINE);
    centered(g, y + lines * LINE, SMALL, COLOR_TEXT, ".local");
}

static void portrait_ip(const screen_model_t *m, gfx_t *g, int y)
{
    ip_line(g, 2, y, m->ip, g->w - 4, GFX_CENTER);
}

static void portrait_access(const screen_model_t *m, gfx_t *g)
{
    gfx_icon(g, (g->w - icon_lock.w) / 2, 3, &icon_lock, COLOR_ACCENT);
    centered(g, 18, SMALL, COLOR_ACCENT, "Access code");
    code_grid(g, 30, m->code, COLOR_SURFACE, COLOR_TEXT);

    portrait_hostname(m, g, 104, 91);
    portrait_ip(m, g, 139);
}

static void portrait_wifi(const screen_model_t *m, gfx_t *g)
{
    signal_t signal;
    describe_signal(m, &signal);
    signal_bars(g, (g->w - SIGNAL_W) / 2, 39, &signal);
    centered(g, 44, fitting(signal.word, g->w - 4), signal.bars > 1 ? COLOR_TEXT : signal.color, signal.word);
    centered(g, 58, SMALL, COLOR_MUTED, signal.dbm);
    stacked(g, 73, SMALL, COLOR_TEXT, m->ssid, 2, 12);
    portrait_hostname(m, g, 113, 98);
    portrait_ip(m, g, 141);
}

static void portrait_pairing(const screen_model_t *m, gfx_t *g)
{
    title_row(g, 6, &icon_lock, COLOR_PAIRING, "Pairing");
    code_grid(g, 26, m->code, gfx_mix(COLOR_BG, COLOR_PAIRING, 72), COLOR_TEXT);
    bar(g, 90, 6, m->seconds_left, SCREEN_PAIRING_SECONDS, COLOR_PAIRING);
    char left[16];
    snprintf(left, sizeof(left), "%u s", (unsigned)m->seconds_left);
    centered(g, 104, MEDIUM, COLOR_PAIRING, left);
    centered(g, 127, SMALL, COLOR_MUTED, "Open the");
    centered(g, 140, SMALL, COLOR_MUTED, "web page");
}

static void portrait_storage(const screen_model_t *m, gfx_t *g)
{
    const bool sd = strcmp(m->backend, "SD") == 0;
    space_t space;
    describe_space(m, &space);

    if (m->card_unused) {
        title_row(g, 4, &icon_sd, COLOR_AMBER, "SD unused");
    } else {
        title_row(g, 4, sd ? &icon_sd : &icon_chip, COLOR_ACCENT, sd ? "SD card" : "Internal");
    }
    const int d = 58, ring_y = 20;
    gfx_ring(g, (g->w - d) / 2, ring_y, d, 7, space.percent, space.level, COLOR_SURFACE);
    centered_at(g, g->w / 2, ring_y + 19, MEDIUM, COLOR_TEXT, space.used, d - 14);
    centered_at(g, g->w / 2, ring_y + 33, SMALL, COLOR_MUTED, "used", d - 14);

    if (space.known) {
        centered(g, 84, fitting(space.free, g->w - 4), COLOR_TEXT, space.free);
        centered(g, 100, SMALL, COLOR_MUTED, "free of");
        centered(g, 112, SMALL, COLOR_MUTED, space.total);
    } else {
        centered(g, 84, MEDIUM, COLOR_TEXT, "Space");
        centered(g, 100, SMALL, COLOR_MUTED, "unknown");
    }

    char count[24];
    snprintf(count, sizeof(count), "%" PRIu32 " %s", m->design_count, m->design_count == 1 ? "design" : "designs");
    centered_at(g, g->w / 2, 129, SMALL, COLOR_TEXT, count, g->w - 2);

    uint16_t c = m->usb_host ? COLOR_ACCENT : COLOR_MUTED;
    title_row(g, 143, &icon_usb, c, m->usb_host ? "Connected" : "No machine");
}

static void portrait_design(const screen_model_t *m, gfx_t *g)
{
    const int left = (g->w - CARD) / 2;
    char name[sizeof(m->name)];
    const char *extension = split_name(m->name, name, sizeof(name));
    if (m->details == 0) {
        draw_card(m, g, left, (GFX_LONG - CARD) / 2, extension);
        return;
    }
    const bool preview = draw_card(m, g, left, 3, extension);

    const int room = g->w - 2;
    int y = 82;
    if (m->details & SHOW_NAME) {
        int lines = gfx_text_wrap(g, 1, 82, SMALL, COLOR_TEXT, name, room, 2, LINE, GFX_CENTER);
        y = lines > 1 ? 108 : 101;
    }

    const design_info_t *info = &m->info;
    char text[32];
    if (info_known(info)) {
        if (m->details & SHOW_SIZE) {
            format_size(text, sizeof(text), info, room);
            centered_at(g, g->w / 2, y, SMALL, COLOR_MUTED, text, room);
            y += 12;
        }
        if (m->details & SHOW_STITCHES) {
            format_stitches(text, sizeof(text), info);
            centered_at(g, g->w / 2, y, SMALL, COLOR_MUTED, text, room);
            y += 12;
        }
        if (m->details & SHOW_COLORS) {
            draw_swatches(g, (g->w - swatches_width(info)) / 2, y + 1, info);
        }
    } else {
        format_bytes(text, sizeof(text), m->file_size);
        if (!preview) {
            y += 12 * gfx_text_wrap(g, 1, y, SMALL, COLOR_AMBER, "Can't preview", room, 2, 12, GFX_CENTER);
        }
        centered_at(g, g->w / 2, y, SMALL, COLOR_MUTED, text, room);
    }
    draw_position(m, g, g->w / 2, 144, true);
}

static void portrait_setup(const screen_model_t *m, gfx_t *g)
{
    char code[10];
    format_code(code, m->code);
    int size = qr_size(m);

    if (size == 0) {
        title_row(g, 8, &icon_wifi, COLOR_ACCENT, "Join Wi-Fi");
        stacked(g, 40, SMALL, COLOR_TEXT, m->ssid, 4, LINE);
        centered(g, 116, SMALL, COLOR_MUTED, "Access code");
        gfx_round_rect(g, 1, 128, g->w - 2, 19, 5, COLOR_SURFACE);
        centered_at(g, g->w / 2, 132, MEDIUM, COLOR_TEXT, code, g->w - 4);
        return;
    }

    int tile = qr_tile_size(size);
    draw_qr(m, g, (g->w - tile) / 2, (g->w - tile) / 2, size);
    title_row(g, 82, &icon_wifi, COLOR_ACCENT, "Join Wi-Fi");
    stacked(g, 99, SMALL, COLOR_TEXT, m->ssid, 3, LINE);
    gfx_fill(g, 4, 141, g->w - 8, 1, COLOR_BORDER);
    centered_at(g, g->w / 2, 146, fitting(code, g->w - 4), COLOR_TEXT, code, g->w - 4);
}

static void portrait_address(const screen_model_t *m, gfx_t *g)
{
    const int size = qr_size(m), tile = size > 0 ? qr_tile_size(size) : 0;
    /* A long name's larger code pushes the text down. */
    const int over = tile > 62 ? tile - 62 : 0, down = over > 8 ? 5 : over / 2;
    title_row(g, 5 - down / 2, &icon_wifi, COLOR_ACCENT, "Web page");
    if (size > 0) {
        draw_qr(m, g, (g->w - tile) / 2, 23 - down, size);
    }
    portrait_hostname(m, g, 110 + down / 2, 94 + down);
    portrait_ip(m, g, 141);
}

static void portrait_receiving(const screen_model_t *m, gfx_t *g)
{
    unsigned progress = m->progress > 100 ? 100 : m->progress;
    title_row(g, 8, &icon_download, COLOR_ACCENT, "Receiving");
    int lines = gfx_text_wrap(NULL, 0, 0, SMALL, 0, m->name, g->w - 4, 3, LINE, GFX_CENTER);
    stacked(g, 48 - lines * LINE / 2, SMALL, COLOR_TEXT, m->name, 3, LINE);
    const int d = 68, ring_y = 76;
    gfx_ring(g, (g->w - d) / 2, ring_y, d, 8, progress, COLOR_ACCENT, COLOR_SURFACE);
    char percent[8];
    snprintf(percent, sizeof(percent), "%u%%", progress);
    centered_at(g, g->w / 2, ring_y + (d - MEDIUM->cap_height) / 2, MEDIUM, COLOR_TEXT, percent, d - 18);
}

static void portrait_wifi_failed(const screen_model_t *m, gfx_t *g)
{
    char message[sizeof(m->message)];
    sentence(message, sizeof(message), m->message);
    gfx_icon(g, (g->w - icon_wifi_large.w) / 2, 6, &icon_wifi_large, COLOR_RED);
    centered(g, 30, SMALL, COLOR_RED, "Wi-Fi failed");
    stacked(g, 48, SMALL, COLOR_TEXT, message, 8, LINE);
}

static void draw_portrait(const screen_model_t *m, gfx_t *g)
{
    switch (m->id) {
    case SCREEN_BOOT:
        portrait_boot(g);
        break;
    case SCREEN_STORAGE_ERROR: {
        char title[24];
        const char *detail;
        storage_error_text(m, title, sizeof(title), &detail);
        portrait_notice(g, &icon_sd_large, COLOR_RED, title, detail);
        break;
    }
    case SCREEN_HOLD:
        portrait_hold(g);
        break;
    case SCREEN_FORGETTING:
        portrait_notice(g, &icon_wifi_off, COLOR_AMBER, "Forgetting Wi-Fi", "Please wait");
        break;
    case SCREEN_RECEIVING:
        portrait_receiving(m, g);
        break;
    case SCREEN_SAVING:
        portrait_notice(g, &icon_save, COLOR_AMBER, "Saving\xe2\x80\xa6", m->name);
        break;
    case SCREEN_SAVED:
        portrait_notice(g, &icon_check, COLOR_ACCENT, "Saved", m->name);
        break;
    case SCREEN_FAILED:
        portrait_notice(g, &icon_cross, COLOR_RED, "Failed", m->name);
        break;
    case SCREEN_PAIRING:
        portrait_pairing(m, g);
        break;
    case SCREEN_SETUP:
        portrait_setup(m, g);
        break;
    case SCREEN_CONNECTING:
        portrait_notice(g, &icon_wifi_large, COLOR_ACCENT, "Joining Wi-Fi", "Please wait");
        break;
    case SCREEN_WIFI_FAILED:
        portrait_wifi_failed(m, g);
        break;
    case SCREEN_ACCESS:
        portrait_access(m, g);
        break;
    case SCREEN_STORAGE:
        portrait_storage(m, g);
        break;
    case SCREEN_DESIGN:
        portrait_design(m, g);
        break;
    case SCREEN_ADDRESS:
        portrait_address(m, g);
        break;
    case SCREEN_WIFI:
        portrait_wifi(m, g);
        break;
    case SCREEN_LABEL:
        draw_label(m, g);
        break;
    case SCREEN_PICTURE:
        draw_picture(m, g);
        break;
    }
}

void screens_draw(const screen_model_t *m, gfx_t *g)
{
    const bool portrait = g->w < GFX_LONG;
    gfx_fill(g, 0, 0, g->w, portrait ? GFX_LONG : GFX_SHORT, COLOR_BG);
    if (portrait) {
        draw_portrait(m, g);
        return;
    }

    switch (m->id) {
    case SCREEN_BOOT:
        draw_boot(g);
        break;
    case SCREEN_STORAGE_ERROR: {
        char title[24];
        const char *detail;
        storage_error_text(m, title, sizeof(title), &detail);
        notice(g, &icon_sd_large, COLOR_RED, title, detail);
        break;
    }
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
    case SCREEN_ADDRESS:
        draw_address(m, g);
        break;
    case SCREEN_WIFI:
        draw_wifi(m, g);
        break;
    case SCREEN_LABEL:
        draw_label(m, g);
        break;
    case SCREEN_PICTURE:
        draw_picture(m, g);
        break;
    }
}

void screens_draw_bar(gfx_t *g, int width)
{
    gfx_fill(g, 0, (g->w == GFX_SHORT ? GFX_LONG : GFX_SHORT) - 1, width, 1, COLOR_ACCENT);
}
