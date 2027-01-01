#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

#include "show.h"

typedef enum {
    DISPLAY_HOLD_NONE,
    DISPLAY_HOLD_HELD,
    DISPLAY_HOLD_ARMED,
} display_hold_t;

// Starts the screen task, which shows the boot screen until display_ready().
void display_init(void);
void display_ready(void);
void display_set_hold(display_hold_t hold);
void display_wake(void);
bool display_present(void); // the board has a screen
// Degrees clockwise from the default landscape: 0, 90, 180 or 270.
int display_rotation(void);
// Saves the rotation, which the screen task then applies. ESP_ERR_INVALID_ARG for other values.
esp_err_t display_set_rotation(int degrees);
// What the slideshow shows. Setting it saves it and starts the slideshow over.
void display_settings(show_settings_t *out);
esp_err_t display_set_settings(const show_settings_t *settings);
// Keeps the designs' folder on the folder it named when that one, or one above it, is moved.
void display_follow_folder(const char *from, const char *to);
// Draws one page as it would be with these settings, strip by strip from the top. `design` and its
// position are for SHOW_DESIGN. ESP_ERR_NOT_FOUND for a design without a preview slot.
typedef esp_err_t (*display_strip_fn)(void *ctx, const uint16_t *px, size_t bytes);
esp_err_t display_preview(const show_settings_t *settings, show_page_t page, const char *design, int position,
                          int total, bool upright, display_strip_fn strip, void *ctx);
void display_transfer_begin(const char *path, size_t total);
void display_transfer_progress(size_t received);
void display_transfer_saving(void);
void display_transfer_end(bool ok);
void display_transfer_cancel(void); // nothing to report, e.g. "file exists"
