/*
 * A note in NVS of the design being replaced, so that a power cut in the middle can be put right
 * before anything deletes the files involved. See replace_recover.h.
 */
#pragma once
#include <stdbool.h>

typedef enum {
    REPLACE_CLEAN,     // there was nothing to do
    REPLACE_RECOVERED, // the drive was put right and may have changed
    REPLACE_FAILED,    // the note and every file are kept; delete nothing
} replace_result_t;

/**
 * @brief Notes what is about to be replaced. Call just before the old file is set aside.
 *
 * @param target Design being replaced, relative to the drive's top.
 * @param source Design being moved over it, or NULL for an upload.
 * @return true if the note is stored; false, with a warning logged, to go on without it.
 */
bool replace_guard_begin(const char *target, const char *source);
// Drops the note. Only once the clean-up is in flash.
void replace_guard_done(void);
// Acts on a note that was left behind. Only between storage_begin_local() and storage_end_local().
replace_result_t replace_guard_recover(void);
// The same at start-up, taking the drive itself and only if there is a note. Call before anything
// else reads the drive and before storage_start_usb().
void replace_guard_boot(void);
