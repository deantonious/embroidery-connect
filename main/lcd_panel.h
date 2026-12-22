#pragma once

#include <stdint.h>

#include "esp_err.h"

// Brings up the panel and clears it; the backlight stays off until lcd_panel_backlight().
esp_err_t lcd_panel_init(void);
// Degrees clockwise from the default landscape: 0, 90, 180 or 270. Redraw everything afterwards.
esp_err_t lcd_panel_set_rotation(int rotation);
// Draws rows y0..y0+h-1 over the full width, which is GFX_SHORT at 90 and 270. px must be DMA-capable
// and in native endian; it is byte-swapped in place. Returns when px is reusable.
esp_err_t lcd_panel_draw_strip(int y0, int h, uint16_t *px);
void lcd_panel_backlight(uint8_t percent);
