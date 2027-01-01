#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "design_preview.h"
#include "gfx.h"
#include "show.h"

typedef enum {
    SCREEN_BOOT,
    SCREEN_STORAGE_ERROR,
    SCREEN_HOLD,
    SCREEN_FORGETTING,
    SCREEN_RECEIVING,
    SCREEN_SAVING,
    SCREEN_SAVED,
    SCREEN_FAILED,
    SCREEN_PAIRING,
    SCREEN_SETUP,
    SCREEN_CONNECTING,
    SCREEN_WIFI_FAILED,
    SCREEN_ACCESS,
    SCREEN_STORAGE,
    SCREEN_DESIGN,
    SCREEN_ADDRESS,
    SCREEN_LABEL,
    SCREEN_PICTURE,
    SCREEN_WIFI,
} screen_id_t;

#define SCREEN_QR_MAX 33

/* Everything a screen shows; each screen reads only its own fields. */
typedef struct {
    screen_id_t id;
    char code[9];          /* 8 digits */
    char hostname[64];     /* without .local */
    char ip[40];
    char ssid[33];         /* setup network, or the one it is on */
    int8_t signal;         /* of that one, in dBm; 0 = none */
    char message[96];      /* wifi error */
    char name[96];         /* file name without folders (transfer, design) */
    uint8_t progress;      /* 0-100 */
    uint16_t seconds_left; /* pairing */
    char backend[8];       /* "SD" / "Flash" */
    char card_fs[16];      /* storage error: what an unreadable card holds; empty otherwise */
    bool card_unused;      /* a card is in the slot but doesn't respond */
    bool space_known;
    uint64_t total_bytes, free_bytes;
    uint32_t design_count;
    bool usb_host;
    uint32_t file_size;
    design_info_t info; /* all zero = unknown */
    bool has_preview;
    const uint16_t *preview;
    uint16_t position, position_total; /* "2/14"; no total, no position */
    uint8_t details;                   /* what stands next to the design: SHOW_NAME and so on */
    char text[SHOW_TEXT_BUF];          /* the label */
    uint8_t color;                     /* the label's, a show_color_t */
    const uint16_t *picture;           /* fills the screen, so it is for one orientation; NULL = none */
    uint8_t qr_size;                   /* 0 = no QR */
    /* module (x, y) is dark if qr[y][x / 8] & (0x80 >> (x % 8)) */
    uint8_t qr[SCREEN_QR_MAX][(SCREEN_QR_MAX + 7) / 8];
} screen_model_t;

#define SCREEN_PAIRING_SECONDS 120

/* Draws one strip; call for y0 = 0, 16, ... 64. */
void screens_draw(const screen_model_t *m, gfx_t *g);
/* The bar that grows until the next page comes, over the screen's last row, which every page but
   the user's picture leaves empty. Call it after screens_draw. */
void screens_draw_bar(gfx_t *g, int width);
