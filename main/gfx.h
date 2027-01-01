#pragma once

#include <stdint.h>

/* The screen's two sides: landscape is LONG wide, portrait SHORT wide. */
#define GFX_LONG 160
#define GFX_SHORT 80
/* A strip is 160x16 in landscape and 80x32 in portrait: the same buffer either way. */
#define GFX_STRIP_PIXELS (GFX_LONG * 16)
#define GFX_RGB(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))

/* One strip of the screen, rows y0..y0+h-1 and w pixels wide. All drawing is shifted right by ox
   and then clips to the strip, so a whole screen, or two sliding past each other, needs no framebuffer. */
typedef struct {
    uint16_t *px;
    int w; /* of the screen: GFX_LONG or GFX_SHORT */
    int y0;
    int h;
    int ox;
} gfx_t;

/* Coverage bitmaps are 4 bits per pixel, high nibble first, rows not padded. */
typedef struct {
    uint16_t offset; /* into the font's bits */
    uint8_t w, h;
    int8_t x, y; /* from the pen position and the top of a capital */
    uint8_t advance;
} gfx_glyph_t;

/* Glyphs for U+0020-007E, U+00A0-00FF, U+2026 and a "missing" box; or for one run of characters up to '9'. */
typedef struct {
    uint8_t cap_height;
    uint8_t first; /* of that run; 0 = the whole set */
    const gfx_glyph_t *glyphs;
    const uint8_t *bits;
} gfx_font_t;

typedef struct {
    uint8_t w, h;
    const uint8_t *bits;
} gfx_icon_t;

extern const gfx_font_t gfx_font_small, gfx_font_medium, gfx_font_digits, gfx_font_tiny;

typedef enum { GFX_LEFT, GFX_CENTER } gfx_align_t;

uint16_t gfx_mix(uint16_t under, uint16_t over, uint8_t alpha);
void gfx_fill(gfx_t *g, int x, int y, int w, int h, uint16_t c);
void gfx_round_rect(gfx_t *g, int x, int y, int w, int h, int radius, uint16_t c);
/* A ring of diameter d, filled clockwise from the top up to percent. */
void gfx_ring(gfx_t *g, int x, int y, int d, int thickness, unsigned percent, uint16_t c, uint16_t track);
void gfx_icon(gfx_t *g, int x, int y, const gfx_icon_t *icon, uint16_t c);
/* RGB565 native endian, with rounded corners. */
void gfx_image(gfx_t *g, int x, int y, int w, int h, int radius, const uint16_t *px);

/* In all text calls y is the top of a capital letter. */
int gfx_text_width(const gfx_font_t *f, const char *utf8);
/* Longer text than max_w pixels ends in an ellipsis. Returns the width drawn. */
int gfx_text_fit(gfx_t *g, int x, int y, const gfx_font_t *f, uint16_t c, const char *utf8, int max_w);
/* Wraps over at most max_lines, pitch pixels apart; the last line ends in an ellipsis if cut.
   With GFX_CENTER each line is centred in x..x+max_w. A NULL g only counts. Returns lines used. */
int gfx_text_wrap(gfx_t *g, int x, int y, const gfx_font_t *f, uint16_t c, const char *utf8, int max_w,
                  int max_lines, int pitch, gfx_align_t align);
