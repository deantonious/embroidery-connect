#pragma once

#include <stdbool.h>
#include <stddef.h>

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
void display_transfer_begin(const char *path, size_t total);
void display_transfer_progress(size_t received);
void display_transfer_saving(void);
void display_transfer_end(bool ok);
void display_transfer_cancel(void); // nothing to report, e.g. "file exists"
