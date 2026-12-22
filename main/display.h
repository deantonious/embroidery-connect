#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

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
void display_transfer_begin(const char *path, size_t total);
void display_transfer_progress(size_t received);
void display_transfer_saving(void);
void display_transfer_end(bool ok);
void display_transfer_cancel(void); // nothing to report, e.g. "file exists"
