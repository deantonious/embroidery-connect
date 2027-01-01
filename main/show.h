#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* What the slideshow goes through: the settings behind "Customize screen" on the web page. */

typedef enum {
    SHOW_CODE,
    SHOW_STORAGE,
    SHOW_DESIGN,
    SHOW_ADDRESS,
    SHOW_LABEL,
    SHOW_PICTURE,
    SHOW_WIFI,
    SHOW_PAGES,
} show_page_t;

typedef enum { SHOW_NEWEST_FIRST, SHOW_BY_NAME, SHOW_SHUFFLED, SHOW_ORDERS } show_order_t;

/* What stands next to a design's picture. */
enum { SHOW_NAME = 1, SHOW_SIZE = 2, SHOW_STITCHES = 4, SHOW_COLORS = 8, SHOW_ALL_DETAILS = 15 };

typedef enum { SHOW_TEAL, SHOW_AMBER, SHOW_PINK, SHOW_PURPLE, SHOW_WHITE, SHOW_LABEL_COLORS } show_color_t;

#define SHOW_VERSION    2
#define SHOW_EACH_ROUND 3 /* designs, when going through all of them */
#define SHOW_PATH_BUF   96
#define SHOW_TEXT_CHARS 40
#define SHOW_TEXT_BUF   (SHOW_TEXT_CHARS * 4 + 1)
#define SHOW_LIST_BUF   64
#define SHOW_DESIGNS_MAX 128

/* Stored as it is, so any change to it needs a new SHOW_VERSION. */
typedef struct {
    uint8_t version;
    uint8_t order[SHOW_PAGES]; /* every page once, in the order shown */
    uint8_t on;                /* a bit per page */
    uint8_t whole_drive;       /* 1: every design, whatever `from` says */
    uint8_t inside;            /* 1: also the folders inside `from` */
    uint8_t newest;            /* only this many, all of them every round; 0 = all, a few each round */
    uint8_t design_order;      /* show_order_t */
    uint8_t fresh;             /* 1: a design that was just sent is shown at once */
    uint8_t details;           /* SHOW_NAME and so on */
    uint8_t color;             /* show_color_t */
    uint16_t slide_s;
    uint16_t dim_s;            /* 0 = never */
    char from[SHOW_PATH_BUF];  /* a folder, "" for the top level */
    char text[SHOW_TEXT_BUF];
} show_settings_t;

void show_defaults(show_settings_t *s, unsigned slide_s, unsigned dim_s);
bool show_valid(const show_settings_t *s);

/* The names of the settings, as the web API uses them, up to a NULL. */
extern const char *const show_keys[];
/* Sets one from text. False, with nothing changed, if the value isn't one it can have.
   The caller checks that it is valid UTF-8 and, for "from", a possible path. */
bool show_set(show_settings_t *s, const char *key, const char *value);

/* -1 if there is no page of that name. */
int show_page_by_name(const char *name);
/* "code,storage,design,-address": in order, with a dash in front of a page that is off. */
void show_pages_text(const show_settings_t *s, char out[SHOW_LIST_BUF]);
/* "name,size,stitches,colors" */
void show_details_text(const show_settings_t *s, char out[SHOW_LIST_BUF]);
const char *show_order_name(const show_settings_t *s);
const char *show_color_name(const show_settings_t *s);

static inline bool show_is_on(const show_settings_t *s, show_page_t page)
{
    return s->on & (1u << page);
}

/* How many of `count` picked designs one round shows. */
int show_per_round(const show_settings_t *s, int count);

/* The path of design i, 0 = newest. */
typedef bool (*show_path_fn)(int i, char path[SHOW_PATH_BUF]);

/* Fills out with the numbers of the designs to go through, in order, and returns how many.
   The seed decides the shuffled order. Not reentrant. */
int show_pick(const show_settings_t *s, int listed, show_path_fn path_of, uint32_t seed,
              uint8_t out[SHOW_DESIGNS_MAX]);
