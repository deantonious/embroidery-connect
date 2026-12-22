/*
 * Puts flash_coalesce.c between the wear-levelling layer and everything that writes to it (FatFs
 * and esp_tinyusb), by wrapping wl_read, wl_write and wl_erase_range at link time.
 *
 * What these calls wrote may still be in RAM when they return: whoever finishes an operation has
 * to call flash_wrap_flush() and pass its error on.
 */
#pragma once
#include "esp_err.h"

/* Until this is called the wrappers pass straight through. */
esp_err_t flash_wrap_init(void);
/* Puts everything into flash. Returns the first write failure that has not been reported yet. */
esp_err_t flash_wrap_flush(void);
