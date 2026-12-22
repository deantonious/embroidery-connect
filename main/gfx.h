#pragma once

#include <stdint.h>

#define GFX_W 160
#define GFX_H 80
#define GFX_STRIP_H 16
#define GFX_RGB(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))

/* One strip of the screen, rows y0..y0+h-1 and GFX_W wide. All drawing clips to it,
   so a whole screen can be drawn without a framebuffer. */
typedef struct {
    uint16_t *px;
    int y0;
    int h;
} gfx_t;

/* Glyphs for U+0020-007E, then U+00A0-00FF, then a "missing" box. */
typedef struct {
    uint8_t w, h, bytes_per_row;
    const uint8_t *bits;
} gfx_font_t;

extern const gfx_font_t gfx_font_6x12, gfx_font_8x16, gfx_font_16x32;

void gfx_fill(gfx_t *g, int x, int y, int w, int h, uint16_t c);
void gfx_text(gfx_t *g, int x, int y, const gfx_font_t *f, uint16_t c, const char *utf8);
/* At most max_cols characters; longer text ends in "..." */
void gfx_text_fit(gfx_t *g, int x, int y, const gfx_font_t *f, uint16_t c, const char *utf8, int max_cols);
/* Wraps over at most max_lines; the last line ends in "..." if cut. Returns lines used. */
int gfx_text_wrap(gfx_t *g, int x, int y, const gfx_font_t *f, uint16_t c, const char *utf8, int max_cols,
                  int max_lines);
int gfx_text_cols(const char *utf8);
void gfx_image(gfx_t *g, int x, int y, int w, int h, const uint16_t *px);
