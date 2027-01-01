#include "gfx.h"

#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stddef.h>

#define ASCII_GLYPHS (0x7F - 0x20)
#define LATIN1_GLYPHS (0x100 - 0xA0)
#define ELLIPSIS_GLYPH (ASCII_GLYPHS + LATIN1_GLYPHS)
#define MISSING_GLYPH (ELLIPSIS_GLYPH + 1)
#define BAD_CODEPOINT 0xFFFD
#define ELLIPSIS 0x2026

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

/* NULL when the font has no way to show cp. */
static const gfx_glyph_t *glyph_of(const gfx_font_t *f, uint32_t cp)
{
    if (f->first != 0) {
        return cp >= f->first && cp <= '9' ? &f->glyphs[cp - f->first] : NULL;
    }
    int i = MISSING_GLYPH;
    if (cp >= 0x20 && cp < 0x7F) {
        i = cp - 0x20;
    } else if (cp >= 0xA0 && cp <= 0xFF) {
        i = ASCII_GLYPHS + cp - 0xA0;
    } else if (cp == ELLIPSIS) {
        i = ELLIPSIS_GLYPH;
    }
    return &f->glyphs[i];
}

static int advance_of(const gfx_font_t *f, uint32_t cp)
{
    const gfx_glyph_t *glyph = glyph_of(f, cp);
    return glyph ? glyph->advance : 0;
}

uint16_t gfx_mix(uint16_t under, uint16_t over, uint8_t alpha)
{
    /* Spreading the channels apart lets one multiplication blend all three. */
    const uint32_t mask = 0x07E0F81F;
    uint32_t a = (alpha + 4) >> 3;
    uint32_t u = (under | (uint32_t)under << 16) & mask;
    uint32_t o = (over | (uint32_t)over << 16) & mask;
    uint32_t mixed = ((o * a + u * (32 - a)) >> 5) & mask;
    return (uint16_t)(mixed | mixed >> 16);
}

/* x is already shifted; alpha 0-255. */
static void blend(gfx_t *g, int x, int y, uint16_t c, unsigned alpha)
{
    int row = y - g->y0;
    if (x < 0 || x >= g->w || row < 0 || row >= g->h || alpha == 0) {
        return;
    }
    uint16_t *px = &g->px[row * g->w + x];
    *px = alpha >= 255 ? c : gfx_mix(*px, c, alpha);
}

static bool misses(const gfx_t *g, int y, int h)
{
    return y >= g->y0 + g->h || y + h <= g->y0;
}

static void draw_bitmap(gfx_t *g, int x, int y, int w, int h, const uint8_t *bits, uint16_t c)
{
    if (misses(g, y, h)) {
        return;
    }
    for (int row = 0; row < h; row++) {
        for (int col = 0; col < w; col++) {
            int i = row * w + col;
            unsigned a = i & 1 ? bits[i / 2] & 0x0F : bits[i / 2] >> 4;
            blend(g, x + col, y + row, c, a * 17);
        }
    }
}

/* x is not yet shifted. Returns the advance. */
static int draw_glyph(gfx_t *g, int x, int y, const gfx_font_t *f, uint16_t c, uint32_t cp)
{
    const gfx_glyph_t *glyph = glyph_of(f, cp);
    if (glyph == NULL) {
        return 0;
    }
    draw_bitmap(g, x + g->ox + glyph->x, y + glyph->y, glyph->w, glyph->h, f->bits + glyph->offset, c);
    return glyph->advance;
}

/* Draws the characters before end and returns the x after the last one. */
static int draw_range(gfx_t *g, int x, int y, const gfx_font_t *f, uint16_t c, const char *utf8, const char *end)
{
    uint32_t cp;
    while (utf8 < end && (cp = next_char(&utf8)) != 0) {
        x += draw_glyph(g, x, y, f, c, cp);
    }
    return x;
}

/* The end of the longest prefix no wider than max_w, and that width. Stops early, so that a very long
   string costs no more than what is shown. */
static const char *prefix(const gfx_font_t *f, const char *utf8, int max_w, int *width)
{
    int used = 0;
    const char *end = utf8;
    for (const char *scan = utf8;;) {
        uint32_t cp = next_char(&scan);
        if (cp == 0) {
            end = scan;
            break;
        }
        if (used + advance_of(f, cp) > max_w) {
            break;
        }
        used += advance_of(f, cp);
        end = scan;
    }
    *width = used;
    return end;
}

static bool whole(const char *end)
{
    return next_char(&end) == 0;
}

int gfx_text_width(const gfx_font_t *f, const char *utf8)
{
    int width;
    prefix(f, utf8, INT_MAX, &width);
    return width;
}

/* The width gfx_text_fit would draw; *end is where the text stops and *cut whether an ellipsis follows. */
static int fit(const gfx_font_t *f, const char *utf8, int max_w, const char **end, bool *cut)
{
    int width;
    *end = prefix(f, utf8, max_w, &width);
    *cut = !whole(*end);
    if (!*cut) {
        return width;
    }
    int dots = advance_of(f, ELLIPSIS);
    if (dots > max_w) {
        *end = utf8;
        *cut = false;
        return 0;
    }
    *end = prefix(f, utf8, max_w - dots, &width);
    return width + dots;
}

static void draw_fitted(gfx_t *g, int x, int y, const gfx_font_t *f, uint16_t c, const char *utf8,
                        const char *end, bool cut)
{
    x = draw_range(g, x, y, f, c, utf8, end);
    if (cut) {
        draw_glyph(g, x, y, f, c, ELLIPSIS);
    }
}

int gfx_text_fit(gfx_t *g, int x, int y, const gfx_font_t *f, uint16_t c, const char *utf8, int max_w)
{
    const char *end;
    bool cut;
    int width = fit(f, utf8, max_w, &end, &cut);
    draw_fitted(g, x, y, f, c, utf8, end, cut);
    return width;
}

static bool breaks_after(uint32_t cp)
{
    return cp == ' ' || cp == '_' || cp == '-' || cp == '.';
}

int gfx_text_wrap(gfx_t *g, int x, int y, const gfx_font_t *f, uint16_t c, const char *utf8, int max_w,
                  int max_lines, int pitch, gfx_align_t align)
{
    int lines = 0;
    while (*utf8 != 0 && lines < max_lines) {
        int width;
        const char *end = prefix(f, utf8, max_w, &width);
        const char *next = end;
        bool cut = false;
        if (!whole(end)) {
            if (lines == max_lines - 1 || end == utf8) {
                width = fit(f, utf8, max_w, &end, &cut);
                next = "";
            } else {
                const char *after = end;
                if (next_char(&after) == ' ') {
                    next = after;
                } else {
                    /* Centred text on a narrow screen would rather have a short line than a split word. */
                    int least = align == GFX_CENTER && max_w <= GFX_SHORT ? 0 : max_w;
                    int used = 0;
                    for (const char *scan = utf8; scan < end;) {
                        uint32_t cp = next_char(&scan);
                        used += advance_of(f, cp);
                        /* A break very early in the line would waste most of it. */
                        if ((breaks_after(cp) || (least == 0 && cp == '/')) && used * 3 >= least) {
                            next = scan;
                            width = used;
                        }
                    }
                    if (next != end) {
                        end = next;
                    }
                }
            }
        }
        if (g != NULL) {
            int left = align == GFX_CENTER ? x + (max_w - width) / 2 : x;
            draw_fitted(g, left, y + lines * pitch, f, c, utf8, end, cut);
        }
        utf8 = next;
        while (*utf8 == ' ') {
            utf8++;
        }
        lines++;
    }
    return lines;
}

/* How much of the pixel (col, row) of a w x h rounded rectangle is inside it, 0-255. */
static unsigned corner_alpha(int col, int row, int w, int h, int radius)
{
    float dx = radius - (col + 0.5f), dy = radius - (row + 0.5f);
    float right = col + 0.5f - (w - radius), bottom = row + 0.5f - (h - radius);
    dx = dx > right ? dx : right;
    dy = dy > bottom ? dy : bottom;
    if (dx <= 0 || dy <= 0) {
        return 255;
    }
    float inside = radius - sqrtf(dx * dx + dy * dy) + 0.5f;
    return inside <= 0 ? 0 : inside >= 1 ? 255 : (unsigned)(inside * 255);
}

/* Fills with c, or copies px when it is not NULL. */
static void rounded(gfx_t *g, int x, int y, int w, int h, int radius, uint16_t c, const uint16_t *px)
{
    if (w <= 0 || h <= 0 || misses(g, y, h)) {
        return;
    }
    int most = (w < h ? w : h) / 2;
    radius = radius > most ? most : radius;
    x += g->ox;
    int first = g->y0 > y ? g->y0 - y : 0;
    int last = g->y0 + g->h - y < h ? g->y0 + g->h - y : h;
    int from = x < 0 ? -x : 0;
    int to = g->w - x < w ? g->w - x : w;
    for (int row = first; row < last; row++) {
        bool curved = row < radius || row >= h - radius;
        for (int col = from; col < to; col++) {
            unsigned a = curved && (col < radius || col >= w - radius) ? corner_alpha(col, row, w, h, radius) : 255;
            blend(g, x + col, y + row, px ? px[row * w + col] : c, a);
        }
    }
}

void gfx_fill(gfx_t *g, int x, int y, int w, int h, uint16_t c)
{
    rounded(g, x, y, w, h, 0, c, NULL);
}

void gfx_round_rect(gfx_t *g, int x, int y, int w, int h, int radius, uint16_t c)
{
    rounded(g, x, y, w, h, radius, c, NULL);
}

void gfx_image(gfx_t *g, int x, int y, int w, int h, int radius, const uint16_t *px)
{
    rounded(g, x, y, w, h, radius, 0, px);
}

static float clamp01(float v)
{
    return v < 0 ? 0 : v > 1 ? 1 : v;
}

void gfx_ring(gfx_t *g, int x, int y, int d, int thickness, unsigned percent, uint16_t c, uint16_t track)
{
    if (misses(g, y, d)) {
        return;
    }
    percent = percent > 100 ? 100 : percent;
    const float pi = 3.14159265f;
    float centre = d / 2.0f, outer = d / 2.0f, inner = outer - thickness;
    float middle = (outer + inner) / 2, half = thickness / 2.0f;
    float sweep = percent * 2 * pi / 100;
    float end_x = middle * sinf(sweep), end_y = -middle * cosf(sweep);

    for (int row = 0; row < d; row++) {
        if (y + row < g->y0 || y + row >= g->y0 + g->h) {
            continue;
        }
        for (int col = 0; col < d; col++) {
            float dx = col + 0.5f - centre, dy = row + 0.5f - centre;
            float distance = sqrtf(dx * dx + dy * dy);
            float ring = clamp01(outer - distance + 0.5f) * clamp01(distance - inner + 0.5f);
            if (ring <= 0) {
                continue;
            }
            blend(g, x + g->ox + col, y + row, track, (unsigned)(ring * 255));
            float angle = atan2f(dx, -dy);
            angle = angle < 0 ? angle + 2 * pi : angle;
            float arc = 0;
            if (percent >= 100) {
                arc = ring;
            } else if (percent > 0) {
                if (angle <= sweep) {
                    arc = ring;
                }
                /* Round ends. */
                float start = clamp01(half - sqrtf(dx * dx + (dy + middle) * (dy + middle)) + 0.5f);
                float ex = dx - end_x, ey = dy - end_y;
                float end = clamp01(half - sqrtf(ex * ex + ey * ey) + 0.5f);
                arc = arc > start ? arc : start;
                arc = arc > end ? arc : end;
            }
            blend(g, x + g->ox + col, y + row, c, (unsigned)(arc * 255));
        }
    }
}

void gfx_icon(gfx_t *g, int x, int y, const gfx_icon_t *icon, uint16_t c)
{
    draw_bitmap(g, x + g->ox, y, icon->w, icon->h, icon->bits, c);
}
