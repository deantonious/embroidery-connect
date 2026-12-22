/*
 * The file readers mirror the ones in web/index.html (readPec, readJef, readExp,
 * readDst), so the screen shows what the web page shows. The file is read twice
 * through a small buffer, first for the bounds and then for drawing, because a
 * design can be larger than the free heap.
 */
#include "design_preview.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "gfx.h"

#define CANVAS_SIZE (PREVIEW_SIZE * 2)
#define CANVAS_BYTES (CANVAS_SIZE * CANVAS_SIZE / 2)
#define CANVAS_FILL 0.92f           /* leaves 4 % on each side */
#define THREAD_UNITS 3.5f           /* thread width in 0.1 mm, as on the web page */
#define MIN_RADIUS 0.75f            /* thinner strokes leave gaps and fade out when averaged */
#define MAX_RADIUS 3.0f
#define COORD_LIMIT 1000000
/* Bounds the drawing time for files made of endless edge-to-edge stitches. */
#define DRAW_STEP_BUDGET 3000000
#define BACKGROUND 0xF4EFE6
#define COLOR_TABLE 256
#define MAX_DISTINCT 64

typedef enum { FORMAT_NONE, FORMAT_PES, FORMAT_PEC, FORMAT_JEF, FORMAT_DST, FORMAT_EXP } format_t;

static const uint32_t PEC_PALETTE[] = {
    0x000000, 0x1a0a94, 0x0f75ff, 0x00934c, 0xbabdfe, 0xec0000, 0xe4995a, 0xcc48ab, 0xfdc4fa, 0xdd84cd,
    0x6bd38a, 0xe4a945, 0xffbd42, 0xffe600, 0x6cd900, 0xc1a941, 0xb5ad97, 0xba9c5f, 0xfaf59e, 0x808080,
    0x000000, 0x001cdf, 0xdf00b8, 0x626262, 0x69260d, 0xff0060, 0xbf8200, 0xf39178, 0xff6805, 0xf0f0f0,
    0xc832cd, 0xb0bf9b, 0x65bfeb, 0xffba04, 0xfff06c, 0xfeca15, 0xf38101, 0x37a923, 0x23465f, 0xa6a695,
    0xcebfa6, 0x96aa02, 0xffe3c6, 0xff99d7, 0x007004, 0xedccfb, 0xc089d8, 0xe7d9b4, 0xe90e86, 0xcf6829,
    0x408615, 0xdb1797, 0xffa704, 0xb9ffff, 0x228927, 0xb612cd, 0x00aa00, 0xfea9dc, 0xfed510, 0x0097df,
    0xffff84, 0xcfe774, 0xffc864, 0xffc8c8, 0xffc8c8,
};
#define PEC_PALETTE_SIZE (sizeof(PEC_PALETTE) / sizeof(PEC_PALETTE[0]))

static const uint32_t DEFAULT_COLORS[] = {
    0x1f4fbf, 0xd62828, 0x2a9d4b, 0xf2b705, 0x7b2cbf, 0xef6c00, 0x00a6a6, 0xe91e63, 0x5d4037, 0x222222,
};
#define DEFAULT_COUNT (sizeof(DEFAULT_COLORS) / sizeof(DEFAULT_COLORS[0]))

typedef struct {
    /* file */
    FILE *f;
    uint32_t length, pos, buf_start, buf_len;
    uint8_t buf[1024];
    uint8_t color_table[COLOR_TABLE]; /* palette indexes listed by the file */

    /* walk */
    int32_t x, y;
    bool in_line, block_counted;
    uint32_t color, stitches, colors;
    uint16_t distinct[MAX_DISTINCT];
    uint8_t distinct_count;
    int32_t min_x, min_y, max_x, max_y;

    /* drawing; canvas is NULL during the bounds pass */
    uint8_t *canvas;
    float scale, offset_x, offset_y, radius;
    int32_t steps_left;
    uint32_t palette[16];
    int palette_used;
    uint32_t pen_color;
    uint8_t pen;
} reader_t;

/* The byte at pos, or -1 past the end or on a read error. */
static int byte_at(reader_t *r, uint32_t pos)
{
    if (pos >= r->length) {
        return -1;
    }
    if (pos < r->buf_start || pos - r->buf_start >= r->buf_len) {
        r->buf_start = pos;
        r->buf_len = 0;
        if (fseek(r->f, (long)pos, SEEK_SET) != 0) {
            return -1;
        }
        r->buf_len = fread(r->buf, 1, sizeof(r->buf), r->f);
        if (r->buf_len == 0) {
            return -1;
        }
    }
    return r->buf[pos - r->buf_start];
}

static int next_byte(reader_t *r)
{
    int value = byte_at(r, r->pos);
    if (value >= 0) {
        r->pos++;
    }
    return value;
}

static bool le32_at(reader_t *r, uint32_t pos, uint32_t *out)
{
    *out = 0;
    for (int i = 0; i < 4; i++) {
        int b = byte_at(r, pos + i);
        if (b < 0) {
            return false;
        }
        *out |= (uint32_t)b << (8 * i);
    }
    return true;
}

static int32_t clamp_coord(int32_t v)
{
    return v > COORD_LIMIT ? COORD_LIMIT : v < -COORD_LIMIT ? -COORD_LIMIT : v;
}

static uint8_t palette_index(reader_t *r, uint32_t color)
{
    int best = 1;
    int32_t best_distance = INT32_MAX;
    for (int i = 1; i <= r->palette_used; i++) {
        int dr = (int)(r->palette[i] >> 16 & 0xFF) - (int)(color >> 16 & 0xFF);
        int dg = (int)(r->palette[i] >> 8 & 0xFF) - (int)(color >> 8 & 0xFF);
        int db = (int)(r->palette[i] & 0xFF) - (int)(color & 0xFF);
        int32_t distance = dr * dr + dg * dg + db * db;
        if (distance < best_distance) {
            best_distance = distance;
            best = i;
        }
    }
    if (best_distance != 0 && r->palette_used < 15) {
        r->palette[++r->palette_used] = color;
        return r->palette_used;
    }
    return best;
}

static void stamp(reader_t *r, float cx, float cy)
{
    int x0 = (int)(cx - r->radius), x1 = (int)(cx + r->radius);
    int y0 = (int)(cy - r->radius), y1 = (int)(cy + r->radius);
    for (int y = y0 < 0 ? 0 : y0; y <= y1 && y < CANVAS_SIZE; y++) {
        for (int x = x0 < 0 ? 0 : x0; x <= x1 && x < CANVAS_SIZE; x++) {
            float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
            if (dx * dx + dy * dy <= r->radius * r->radius) {
                uint8_t *cell = &r->canvas[(y * CANVAS_SIZE + x) / 2];
                *cell = x & 1 ? (*cell & 0x0F) | (r->pen << 4) : (*cell & 0xF0) | r->pen;
            }
        }
    }
}

static void draw_segment(reader_t *r, int32_t ax, int32_t ay, int32_t bx, int32_t by)
{
    if (r->pen == 0 || r->pen_color != r->color) {
        r->pen = palette_index(r, r->color);
        r->pen_color = r->color;
    }
    float x0 = ax * r->scale + r->offset_x, y0 = ay * r->scale + r->offset_y;
    float dx = bx * r->scale + r->offset_x - x0, dy = by * r->scale + r->offset_y - y0;
    float span = fabsf(dx) > fabsf(dy) ? fabsf(dx) : fabsf(dy);
    /* Both ends lie inside the bounds, so span stays below CANVAS_SIZE unless the
       file changed between the two passes. */
    int steps = span < CANVAS_SIZE ? (int)(span / 0.7f) + 1 : 1;
    for (int i = 0; i <= steps && r->steps_left > 0; i++, r->steps_left--) {
        stamp(r, x0 + dx * i / steps, y0 + dy * i / steps);
    }
}

static void add_point(reader_t *r, int32_t x, int32_t y)
{
    r->min_x = x < r->min_x ? x : r->min_x;
    r->max_x = x > r->max_x ? x : r->max_x;
    r->min_y = y < r->min_y ? y : r->min_y;
    r->max_y = y > r->max_y ? y : r->max_y;
}

static void new_color(reader_t *r, uint32_t color)
{
    r->color = color;
    r->in_line = false;
    r->block_counted = false;
}

/* Remembers a thread color that is actually sewn. */
static void add_swatch(reader_t *r)
{
    uint16_t color = GFX_RGB(r->color >> 16 & 0xFF, r->color >> 8 & 0xFF, r->color & 0xFF);
    for (int i = 0; i < r->distinct_count; i++) {
        if (r->distinct[i] == color) {
            return;
        }
    }
    if (r->distinct_count < MAX_DISTINCT) {
        r->distinct[r->distinct_count++] = color;
    }
}

/* Moves by (dx, dy). A jump moves without sewing and ends the current line. */
static void move(reader_t *r, int32_t dx, int32_t dy, bool jump)
{
    int32_t x = clamp_coord(r->x + dx);
    int32_t y = clamp_coord(r->y + dy);
    if (jump) {
        r->in_line = false;
    } else {
        if (!r->in_line) {
            r->in_line = true;
            add_point(r, r->x, r->y);
            if (!r->block_counted) {
                r->block_counted = true;
                r->colors++;
                add_swatch(r);
            }
        }
        add_point(r, x, y);
        r->stitches++;
        if (r->canvas != NULL) {
            draw_segment(r, r->x, r->y, x, y);
        }
    }
    r->x = x;
    r->y = y;
}

static int32_t sign12(int32_t v)
{
    return v & 0x800 ? v - 0x1000 : v;
}

/* Brother PEC stitch data. PES files contain a PEC section starting at start. */
static bool walk_pec(reader_t *r, uint32_t start)
{
    if (start > r->length || r->length - start <= 532) {
        return false;
    }
    int count = byte_at(r, start + 48);
    if (count < 0) {
        return false;
    }
    count++;
    for (int i = 0; i < count; i++) {
        int b = byte_at(r, start + 49 + i);
        if (b < 0) {
            return false;
        }
        r->color_table[i] = b % PEC_PALETTE_SIZE;
    }
    int color_index = 0;
    new_color(r, PEC_PALETTE[r->color_table[0]]);

    r->pos = start + 532;
    for (;;) {
        int a = next_byte(r);
        int b = next_byte(r);
        if (b < 0 || (a == 0xFF && b == 0x00)) {
            break;
        }
        if (a == 0xFE && b == 0xB0) {
            r->pos++;
            color_index = (color_index + 1) % count;
            new_color(r, PEC_PALETTE[r->color_table[color_index]]);
            continue;
        }

        /* Each coordinate is one byte (7-bit) or two (12-bit, flagged by the top
           bit). Flag bits 0x30 on a long one mark a jump or trim. */
        int flags = 0;
        int32_t dx, dy;
        if (a & 0x80) {
            flags |= a & 0x30;
            dx = sign12(((a & 0x0F) << 8) | b);
            b = next_byte(r);
        } else {
            dx = a > 63 ? a - 128 : a;
        }
        if (b < 0) {
            break;
        }
        if (b & 0x80) {
            int low = next_byte(r);
            if (low < 0) {
                break;
            }
            flags |= b & 0x30;
            dy = sign12(((b & 0x0F) << 8) | low);
        } else {
            dy = b > 63 ? b - 128 : b;
        }
        move(r, dx, dy, flags != 0);
    }
    return true;
}

/* Janome JEF. Thread colors are stand-ins, as on the web page. */
static bool walk_jef(reader_t *r)
{
    uint32_t data, count;
    if (!le32_at(r, 0, &data) || !le32_at(r, 24, &count)) {
        return false;
    }
    if (count > 0 && (r->length < 116 || count > (r->length - 116) / 4)) {
        return false;
    }
    for (uint32_t i = 0; i < count && i < COLOR_TABLE; i++) {
        uint32_t value;
        if (!le32_at(r, 116 + 4 * i, &value)) {
            return false;
        }
        r->color_table[i] = value % DEFAULT_COUNT;
    }
    uint32_t color_index = 0;
    new_color(r, DEFAULT_COLORS[count > 0 ? r->color_table[0] : 0]);

    r->pos = data;
    for (;;) {
        int a = next_byte(r);
        int b = next_byte(r);
        if (b < 0) {
            break;
        }
        if (a != 0x80) {
            move(r, (int8_t)a, -(int8_t)b, false);
            continue;
        }
        /* 0x80 starts a command: 0x10 end, 0x01 color change, anything else a jump. */
        if (b == 0x10) {
            break;
        }
        int dx = next_byte(r);
        int dy = next_byte(r);
        if (dy < 0) {
            break;
        }
        if (b == 0x01) {
            color_index++;
            uint32_t slot = count > 0 ? color_index % count : COLOR_TABLE;
            new_color(r, DEFAULT_COLORS[slot < COLOR_TABLE ? r->color_table[slot]
                                                           : color_index % DEFAULT_COUNT]);
        } else {
            move(r, (int8_t)dx, -(int8_t)dy, true);
        }
    }
    return true;
}

/* Melco EXP. Stores no colors. */
static bool walk_exp(reader_t *r)
{
    uint32_t color_index = 0;
    new_color(r, DEFAULT_COLORS[0]);
    r->pos = 0;
    for (;;) {
        int a = next_byte(r);
        int b = next_byte(r);
        if (b < 0) {
            break;
        }
        if (a != 0x80) {
            move(r, (int8_t)a, -(int8_t)b, false);
            continue;
        }
        /* 0x80 starts a command: bit 0 set is a color change, otherwise a jump. */
        int dx = next_byte(r);
        int dy = next_byte(r);
        if (dy < 0) {
            break;
        }
        if (b & 0x01) {
            new_color(r, DEFAULT_COLORS[++color_index % DEFAULT_COUNT]);
        } else {
            move(r, (int8_t)dx, -(int8_t)dy, true);
        }
    }
    return true;
}

/* The value of one axis in a DST record byte; bits are +1, -1, +9, -9 times unit. */
static int32_t ternary(int byte, int plus1, int minus1, int plus9, int minus9, int unit)
{
    return unit * (!!(byte & plus1) - !!(byte & minus1) + 9 * (!!(byte & plus9) - !!(byte & minus9)));
}

/* Tajima DST. Stores no colors. Each stitch is 3 bytes in balanced ternary. */
static bool walk_dst(reader_t *r)
{
    uint32_t color_index = 0;
    new_color(r, DEFAULT_COLORS[0]);
    r->pos = 512;
    for (;;) {
        int a = next_byte(r);
        int b = next_byte(r);
        int c = next_byte(r);
        if (c < 0 || (c & 0xF3) == 0xF3) {
            break;
        }
        if ((c & 0xC3) == 0xC3) {
            new_color(r, DEFAULT_COLORS[++color_index % DEFAULT_COUNT]);
            continue;
        }
        int32_t dx = ternary(a, 0x01, 0x02, 0x04, 0x08, 1) + ternary(b, 0x01, 0x02, 0x04, 0x08, 3);
        int32_t dy = ternary(a, 0x80, 0x40, 0x20, 0x10, 1) + ternary(b, 0x80, 0x40, 0x20, 0x10, 3);
        dx += 81 * (!!(c & 0x04) - !!(c & 0x08));
        dy += 81 * (!!(c & 0x20) - !!(c & 0x10));
        move(r, dx, -dy, (c & 0x80) != 0);
    }
    return true;
}

static bool walk(reader_t *r, format_t format)
{
    r->x = r->y = 0;
    r->stitches = r->colors = 0;
    r->distinct_count = 0;
    r->min_x = r->min_y = INT32_MAX;
    r->max_x = r->max_y = INT32_MIN;

    switch (format) {
    case FORMAT_PES: {
        uint32_t start;
        return le32_at(r, 8, &start) && walk_pec(r, start);
    }
    case FORMAT_PEC:
        return walk_pec(r, 8);
    case FORMAT_JEF:
        return walk_jef(r);
    case FORMAT_EXP:
        return walk_exp(r);
    case FORMAT_DST:
        return walk_dst(r);
    default:
        return false;
    }
}

static format_t format_of(const char *name)
{
    static const struct {
        const char *ext;
        format_t format;
    } formats[] = {
        {".pes", FORMAT_PES}, {".pec", FORMAT_PEC}, {".jef", FORMAT_JEF},
        {".dst", FORMAT_DST}, {".exp", FORMAT_EXP},
    };
    const char *dot = strrchr(name, '.');
    for (size_t i = 0; dot != NULL && i < sizeof(formats) / sizeof(formats[0]); i++) {
        if (strcasecmp(dot, formats[i].ext) == 0) {
            return formats[i].format;
        }
    }
    return FORMAT_NONE;
}

bool design_preview_supported(const char *name)
{
    return format_of(name) != FORMAT_NONE;
}

/* Averages each 2x2 block of the canvas into one output pixel. */
static void downscale(const reader_t *r, uint16_t *out)
{
    for (int y = 0; y < PREVIEW_SIZE; y++) {
        for (int x = 0; x < PREVIEW_SIZE; x++) {
            uint32_t red = 0, green = 0, blue = 0;
            for (int row = 0; row < 2; row++) {
                uint8_t cell = r->canvas[(y * 2 + row) * (CANVAS_SIZE / 2) + x];
                uint32_t pair[2] = {r->palette[cell & 0x0F], r->palette[cell >> 4]};
                for (int i = 0; i < 2; i++) {
                    red += pair[i] >> 16 & 0xFF;
                    green += pair[i] >> 8 & 0xFF;
                    blue += pair[i] & 0xFF;
                }
            }
            out[y * PREVIEW_SIZE + x] = GFX_RGB((red + 2) / 4, (green + 2) / 4, (blue + 2) / 4);
        }
    }
}

static uint16_t clamp_u16(int64_t v)
{
    return v > UINT16_MAX ? UINT16_MAX : (uint16_t)v;
}

static bool render(reader_t *r, format_t format, design_info_t *info, uint16_t *out)
{
    if (fseek(r->f, 0, SEEK_END) != 0) {
        return false;
    }
    long length = ftell(r->f);
    if (length <= 0) {
        return false;
    }
    r->length = length;

    if (!walk(r, format) || r->stitches == 0) {
        return false;
    }
    design_info_t found = {
        .width = clamp_u16((int64_t)r->max_x - r->min_x),
        .height = clamp_u16((int64_t)r->max_y - r->min_y),
        .stitches = r->stitches,
        .colors = clamp_u16(r->colors),
        .swatch_count = r->distinct_count,
    };
    for (int i = 0; i < r->distinct_count && i < DESIGN_SWATCHES; i++) {
        found.swatches[i] = r->distinct[i];
    }

    r->canvas = calloc(1, CANVAS_BYTES);
    if (r->canvas == NULL) {
        return false;
    }
    float width = (float)r->max_x - r->min_x, height = (float)r->max_y - r->min_y;
    float scale_x = CANVAS_SIZE * CANVAS_FILL / (width > 0 ? width : 1);
    float scale_y = CANVAS_SIZE * CANVAS_FILL / (height > 0 ? height : 1);
    r->scale = scale_x < scale_y ? scale_x : scale_y;
    r->offset_x = (CANVAS_SIZE - width * r->scale) / 2 - r->min_x * r->scale;
    r->offset_y = (CANVAS_SIZE - height * r->scale) / 2 - r->min_y * r->scale;
    float radius = r->scale * THREAD_UNITS / 2;
    r->radius = radius < MIN_RADIUS ? MIN_RADIUS : radius > MAX_RADIUS ? MAX_RADIUS : radius;
    r->steps_left = DRAW_STEP_BUDGET;
    r->palette[0] = BACKGROUND;

    bool ok = walk(r, format);
    if (ok) {
        downscale(r, out);
        *info = found;
    }
    free(r->canvas);
    return ok;
}

bool design_preview_render(FILE *f, const char *name, design_info_t *info, uint16_t *out)
{
    memset(info, 0, sizeof(*info));
    format_t format = format_of(name);
    if (f == NULL || format == FORMAT_NONE) {
        return false;
    }
    reader_t *r = calloc(1, sizeof(*r));
    if (r == NULL) {
        return false;
    }
    r->f = f;
    bool ok = render(r, format, info, out);
    free(r);
    return ok;
}
