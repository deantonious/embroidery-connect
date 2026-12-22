#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define PREVIEW_SIZE 72
#define DESIGN_SWATCHES 8

typedef struct {
    uint16_t width, height; /* 0.1 mm */
    uint32_t stitches;
    uint16_t colors;
    uint8_t swatch_count; /* different thread colors, which may exceed DESIGN_SWATCHES */
    uint8_t reserved;     /* no padding: these structs are compared and checksummed bytewise */
    uint16_t swatches[DESIGN_SWATCHES]; /* RGB565, the first ones in sewing order */
} design_info_t;

/* .pes .pec .jef .dst .exp, any case */
bool design_preview_supported(const char *name);

/* Reads the design from f and renders it into out (PREVIEW_SIZE * PREVIEW_SIZE RGB565).
   False when unreadable, without stitches or out of memory. */
bool design_preview_render(FILE *f, const char *name, design_info_t *info, uint16_t *out);
