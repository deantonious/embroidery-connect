#include "gfx.h"

#include <stdbool.h>
#include <stddef.h>

#define ASCII_GLYPHS (0x7F - 0x20)
#define LATIN1_GLYPHS (0x100 - 0xA0)
#define MISSING_GLYPH (ASCII_GLYPHS + LATIN1_GLYPHS)
#define BAD_CODEPOINT 0xFFFD

/* The next visible character, or 0 at the end. Combining marks are skipped:
   FAT names may arrive decomposed, and the base letter alone is readable. */
static uint32_t next_char(const char **text)
{
    static const uint32_t smallest[] = {0, 0, 0x80, 0x800, 0x10000};
    for (;;) {
        const uint8_t *s = (const uint8_t *)*text;
        if (s[0] == 0) {
            return 0;
        }
        int len = s[0] < 0x80 ? 1 : (s[0] & 0xE0) == 0xC0 ? 2 : (s[0] & 0xF0) == 0xE0 ? 3
                  : (s[0] & 0xF8) == 0xF0 ? 4 : 0;
        uint32_t cp = len == 1 ? s[0] : len ? s[0] & (0x7F >> len) : BAD_CODEPOINT;
        for (int i = 1; i < len; i++) {
            /* A NUL fails this test, so a cut-off sequence never reads past the end. */
            if ((s[i] & 0xC0) != 0x80) {
                len = 0;
                break;
            }
            cp = (cp << 6) | (s[i] & 0x3F);
        }
        if (len == 0 || cp < smallest[len]) {
            cp = BAD_CODEPOINT;
            len = 1;
        }
        *text += len;
        if (cp < 0x300 || cp > 0x36F) {
            return cp;
        }
    }
}

static int glyph_index(uint32_t cp)
{
    if (cp >= 0x20 && cp < 0x7F) {
        return cp - 0x20;
    }
    if (cp >= 0xA0 && cp <= 0xFF) {
        return ASCII_GLYPHS + cp - 0xA0;
    }
    return MISSING_GLYPH;
}

static void draw_glyph(gfx_t *g, int x, int y, const gfx_font_t *f, uint16_t c, uint32_t cp)
{
    const uint8_t *bits = f->bits + glyph_index(cp) * f->h * f->bytes_per_row;
    for (int row = 0; row < f->h; row++) {
        int sy = y + row - g->y0;
        if (sy < 0 || sy >= g->h) {
            continue;
        }
        for (int col = 0; col < f->w; col++) {
            int sx = x + col;
            if (sx >= 0 && sx < GFX_W && (bits[row * f->bytes_per_row + col / 8] & (0x80 >> (col % 8)))) {
                g->px[sy * GFX_W + sx] = c;
            }
        }
    }
}

/* Draws up to count characters and returns the x after the last one. */
static int draw_chars(gfx_t *g, int x, int y, const gfx_font_t *f, uint16_t c, const char *utf8, int count)
{
    uint32_t cp;
    while (count-- > 0 && x < GFX_W && (cp = next_char(&utf8)) != 0) {
        draw_glyph(g, x, y, f, c, cp);
        x += f->w;
    }
    return x;
}

void gfx_fill(gfx_t *g, int x, int y, int w, int h, uint16_t c)
{
    int x0 = x < 0 ? 0 : x;
    int x1 = x + w > GFX_W ? GFX_W : x + w;
    int y0 = y < g->y0 ? g->y0 : y;
    int y1 = y + h > g->y0 + g->h ? g->y0 + g->h : y + h;
    for (int row = y0; row < y1; row++) {
        for (int col = x0; col < x1; col++) {
            g->px[(row - g->y0) * GFX_W + col] = c;
        }
    }
}

int gfx_text_cols(const char *utf8)
{
    int cols = 0;
    while (next_char(&utf8) != 0) {
        cols++;
    }
    return cols;
}

void gfx_text(gfx_t *g, int x, int y, const gfx_font_t *f, uint16_t c, const char *utf8)
{
    draw_chars(g, x, y, f, c, utf8, gfx_text_cols(utf8));
}

void gfx_text_fit(gfx_t *g, int x, int y, const gfx_font_t *f, uint16_t c, const char *utf8, int max_cols)
{
    if (gfx_text_cols(utf8) <= max_cols) {
        draw_chars(g, x, y, f, c, utf8, max_cols);
        return;
    }
    int kept = max_cols > 3 ? max_cols - 3 : 0;
    x = draw_chars(g, x, y, f, c, utf8, kept);
    draw_chars(g, x, y, f, c, "...", max_cols - kept);
}

static bool breaks_after(uint32_t cp)
{
    return cp == ' ' || cp == '_' || cp == '-' || cp == '.';
}

int gfx_text_wrap(gfx_t *g, int x, int y, const gfx_font_t *f, uint16_t c, const char *utf8, int max_cols,
                  int max_lines)
{
    if (max_cols < 1) {
        return 0;
    }
    int lines = 0;
    while (*utf8 != 0 && lines < max_lines) {
        if (lines == max_lines - 1 || gfx_text_cols(utf8) <= max_cols) {
            gfx_text_fit(g, x, y + lines * f->h, f, c, utf8, max_cols);
            return lines + 1;
        }

        const char *scan = utf8;
        const char *soft_end = NULL;
        int soft_cols = 0;
        for (int i = 1; i <= max_cols; i++) {
            /* A break very early in the line would waste most of it. */
            if (breaks_after(next_char(&scan)) && i * 3 >= max_cols) {
                soft_end = scan;
                soft_cols = i;
            }
        }
        const char *hard_end = scan;
        const char *after = scan;
        int cols = max_cols;
        if (next_char(&after) == ' ') {
            hard_end = after;
        } else if (soft_end != NULL) {
            hard_end = soft_end;
            cols = soft_cols;
        }

        draw_chars(g, x, y + lines * f->h, f, c, utf8, cols);
        utf8 = hard_end;
        while (*utf8 == ' ') {
            utf8++;
        }
        lines++;
    }
    return lines;
}

void gfx_image(gfx_t *g, int x, int y, int w, int h, const uint16_t *px)
{
    for (int row = 0; row < h; row++) {
        int sy = y + row - g->y0;
        if (sy < 0 || sy >= g->h) {
            continue;
        }
        for (int col = 0; col < w; col++) {
            int sx = x + col;
            if (sx >= 0 && sx < GFX_W) {
                g->px[sy * GFX_W + sx] = px[row * w + col];
            }
        }
    }
}
