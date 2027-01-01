/*
 * The slideshow's settings: their defaults, their form in the web API, and which designs they
 * pick. Plain C, so that it also builds on a computer.
 */
#include "show.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define SLIDE_MIN_S 2
#define SLIDE_MAX_S 3600

static const char *const PAGE_NAMES[SHOW_PAGES] = {"code", "storage", "design", "address", "label", "picture", "wifi"};
static const char *const ORDER_NAMES[SHOW_ORDERS] = {"new", "name", "shuffle"};
static const char *const COLOR_NAMES[SHOW_LABEL_COLORS] = {"teal", "amber", "pink", "purple", "white"};
static const char *const DETAIL_NAMES[] = {"name", "size", "stitches", "colors"};
#define DETAILS (sizeof(DETAIL_NAMES) / sizeof(DETAIL_NAMES[0]))

const char *const show_keys[] = {"pages", "from",    "inside", "newest", "order",
                                 "fresh", "details", "text",   "color",  "slide", "dim", NULL};

void show_defaults(show_settings_t *s, unsigned slide_s, unsigned dim_s)
{
    memset(s, 0, sizeof(*s));
    s->version = SHOW_VERSION;
    static const uint8_t order[SHOW_PAGES] = {SHOW_CODE, SHOW_STORAGE, SHOW_DESIGN, SHOW_ADDRESS,
                                              SHOW_WIFI, SHOW_LABEL,   SHOW_PICTURE};
    memcpy(s->order, order, sizeof(order));
    s->on = 1 << SHOW_CODE | 1 << SHOW_STORAGE | 1 << SHOW_DESIGN;
    s->whole_drive = 1;
    s->inside = 1;
    s->fresh = 1;
    s->details = SHOW_ALL_DETAILS;
    s->slide_s = slide_s;
    s->dim_s = dim_s;
}

bool show_valid(const show_settings_t *s)
{
    unsigned seen = 0;
    for (int i = 0; i < SHOW_PAGES; i++) {
        if (s->order[i] >= SHOW_PAGES) {
            return false;
        }
        seen |= 1u << s->order[i];
    }
    const unsigned all = (1u << SHOW_PAGES) - 1;
    return s->version == SHOW_VERSION && seen == all && s->on != 0 && (s->on & ~all) == 0 &&
           s->newest <= SHOW_DESIGNS_MAX && s->design_order < SHOW_ORDERS &&
           (s->details & ~SHOW_ALL_DETAILS) == 0 && s->color < SHOW_LABEL_COLORS && s->slide_s >= SLIDE_MIN_S &&
           s->slide_s <= SLIDE_MAX_S && memchr(s->from, 0, sizeof(s->from)) && memchr(s->text, 0, sizeof(s->text));
}

/* The number of the name of that length in the list, or -1. */
static int find_name(const char *const *names, int count, const char *name, size_t length)
{
    for (int i = 0; i < count; i++) {
        if (strlen(names[i]) == length && strncmp(names[i], name, length) == 0) {
            return i;
        }
    }
    return -1;
}

int show_page_by_name(const char *name)
{
    return find_name(PAGE_NAMES, SHOW_PAGES, name, strlen(name));
}

static bool set_pages(show_settings_t *s, const char *value)
{
    uint8_t order[SHOW_PAGES];
    unsigned seen = 0, on = 0;
    int n = 0;
    for (const char *c = value; *c != '\0';) {
        bool off = *c == '-';
        c += off;
        size_t length = strcspn(c, ",");
        int page = find_name(PAGE_NAMES, SHOW_PAGES, c, length);
        if (page < 0 || (seen & (1u << page))) {
            return false;
        }
        seen |= 1u << page;
        on |= off ? 0 : 1u << page;
        order[n++] = page;
        c += length;
        c += *c == ',';
    }
    if (on == 0) {
        return false;
    }
    /* Pages that aren't named are off and go last. */
    for (int i = 0; i < SHOW_PAGES; i++) {
        if (!(seen & (1u << s->order[i]))) {
            order[n++] = s->order[i];
        }
    }
    memcpy(s->order, order, sizeof(order));
    s->on = on;
    return true;
}

static bool set_details(show_settings_t *s, const char *value)
{
    unsigned details = 0;
    for (const char *c = value; *c != '\0';) {
        size_t length = strcspn(c, ",");
        int detail = find_name(DETAIL_NAMES, DETAILS, c, length);
        if (detail < 0) {
            return false;
        }
        details |= 1u << detail;
        c += length;
        c += *c == ',';
    }
    s->details = details;
    return true;
}

static bool set_text(show_settings_t *s, const char *value)
{
    value += strspn(value, " ");
    size_t length = strlen(value);
    while (length > 0 && value[length - 1] == ' ') {
        length--;
    }
    int characters = 0;
    for (size_t i = 0; i < length; i++) {
        unsigned char c = value[i];
        if (c < 0x20 || c == 0x7f) {
            return false;
        }
        characters += (c & 0xc0) != 0x80;
    }
    if (characters > SHOW_TEXT_CHARS) {
        return false;
    }
    memset(s->text, 0, sizeof(s->text));
    memcpy(s->text, value, length);
    return true;
}

static bool set_from(show_settings_t *s, const char *value)
{
    if (strlen(value) >= sizeof(s->from)) {
        return false;
    }
    s->whole_drive = strcmp(value, "*") == 0;
    memset(s->from, 0, sizeof(s->from));
    if (!s->whole_drive) {
        memcpy(s->from, value, strlen(value));
    }
    return true;
}

static bool parse_number(const char *value, long min, long max, long *out)
{
    size_t length = strlen(value);
    if (length == 0 || length > 5 || strspn(value, "0123456789") != length) {
        return false;
    }
    *out = strtol(value, NULL, 10);
    return *out >= min && *out <= max;
}

bool show_set(show_settings_t *s, const char *key, const char *value)
{
    long n;
    int i;
    if (strcmp(key, "pages") == 0) {
        return set_pages(s, value);
    }
    if (strcmp(key, "details") == 0) {
        return set_details(s, value);
    }
    if (strcmp(key, "text") == 0) {
        return set_text(s, value);
    }
    if (strcmp(key, "from") == 0) {
        return set_from(s, value);
    }
    if (strcmp(key, "order") == 0) {
        i = find_name(ORDER_NAMES, SHOW_ORDERS, value, strlen(value));
        s->design_order = i >= 0 ? i : s->design_order;
        return i >= 0;
    }
    if (strcmp(key, "color") == 0) {
        i = find_name(COLOR_NAMES, SHOW_LABEL_COLORS, value, strlen(value));
        s->color = i >= 0 ? i : s->color;
        return i >= 0;
    }
    if (strcmp(key, "inside") == 0 && parse_number(value, 0, 1, &n)) {
        s->inside = n;
    } else if (strcmp(key, "fresh") == 0 && parse_number(value, 0, 1, &n)) {
        s->fresh = n;
    } else if (strcmp(key, "newest") == 0 && parse_number(value, 0, SHOW_DESIGNS_MAX, &n)) {
        s->newest = n;
    } else if (strcmp(key, "slide") == 0 && parse_number(value, SLIDE_MIN_S, SLIDE_MAX_S, &n)) {
        s->slide_s = n;
    } else if (strcmp(key, "dim") == 0 && parse_number(value, 0, UINT16_MAX, &n)) {
        s->dim_s = n;
    } else {
        return false;
    }
    return true;
}

static void append(char *out, const char *prefix, const char *name)
{
    size_t n = strlen(out);
    snprintf(out + n, SHOW_LIST_BUF - n, "%s%s%s", n > 0 ? "," : "", prefix, name);
}

void show_pages_text(const show_settings_t *s, char out[SHOW_LIST_BUF])
{
    out[0] = '\0';
    for (int i = 0; i < SHOW_PAGES; i++) {
        append(out, show_is_on(s, s->order[i]) ? "" : "-", PAGE_NAMES[s->order[i]]);
    }
}

void show_details_text(const show_settings_t *s, char out[SHOW_LIST_BUF])
{
    out[0] = '\0';
    for (size_t i = 0; i < DETAILS; i++) {
        if (s->details & (1u << i)) {
            append(out, "", DETAIL_NAMES[i]);
        }
    }
}

const char *show_order_name(const show_settings_t *s)
{
    return ORDER_NAMES[s->design_order];
}

const char *show_color_name(const show_settings_t *s)
{
    return COLOR_NAMES[s->color];
}

static bool in_folder(const show_settings_t *s, const char *path)
{
    if (s->whole_drive) {
        return true;
    }
    const char *slash = strrchr(path, '/');
    size_t folder = slash != NULL ? (size_t)(slash - path) : 0;
    size_t from = strlen(s->from);
    /* The top level has every folder inside it, so there `inside` would mean the whole drive. */
    if (folder == from) {
        return strncasecmp(path, s->from, from) == 0;
    }
    return s->inside && from > 0 && folder > from && path[from] == '/' && strncasecmp(path, s->from, from) == 0;
}

int show_per_round(const show_settings_t *s, int count)
{
    return s->newest == 0 && count > SHOW_EACH_ROUND ? SHOW_EACH_ROUND : count;
}

static uint32_t shuffled(const char *path, uint32_t seed)
{
    uint32_t h = 2166136261u ^ seed;
    for (; *path != '\0'; path++) {
        h = (h ^ (uint8_t)*path) * 16777619u;
    }
    /* FNV's low bits follow the last letters closely; this spreads them. */
    h ^= h >> 15;
    h *= 0x85ebca6bu;
    return h ^ (h >> 13);
}

static int compare_names(const char *a, const char *b)
{
    const char *slash_a = strrchr(a, '/'), *slash_b = strrchr(b, '/');
    int order = strcasecmp(slash_a ? slash_a + 1 : a, slash_b ? slash_b + 1 : b);
    return order != 0 ? order : strcasecmp(a, b);
}

int show_pick(const show_settings_t *s, int listed, show_path_fn path_of, uint32_t seed, uint8_t out[SHOW_DESIGNS_MAX])
{
    static char path[SHOW_PATH_BUF], other[SHOW_PATH_BUF];
    static uint32_t keys[SHOW_DESIGNS_MAX];
    int most = s->newest != 0 ? s->newest : SHOW_DESIGNS_MAX;
    int n = 0;
    for (int i = 0; i < listed && n < most; i++) {
        if (!path_of(i, path) || !in_folder(s, path)) {
            continue;
        }
        int at = n;
        if (s->design_order == SHOW_SHUFFLED) {
            uint32_t key = shuffled(path, seed);
            for (; at > 0 && keys[at - 1] > key; at--) {
                keys[at] = keys[at - 1];
                out[at] = out[at - 1];
            }
            keys[at] = key;
        } else if (s->design_order == SHOW_BY_NAME) {
            for (; at > 0 && path_of(out[at - 1], other) && compare_names(other, path) > 0; at--) {
                out[at] = out[at - 1];
            }
        }
        out[at] = i;
        n++;
    }
    return n;
}
