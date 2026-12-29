/*
 * Puts the drive right after a power cut while one design was replacing another: by an upload, which
 * sets the old file aside as REPLACE_OLD_NAME and renames REPLACE_TEMP_NAME into its place, or by a
 * move over an existing file.
 *
 * Only FatFs, free of ESP-IDF includes, so that it can be tested on a PC. replace_guard.c keeps the
 * note of what was being replaced.
 */
#pragma once
#include <stdbool.h>

// Both at the top of the drive.
#define REPLACE_TEMP_NAME ".ec-upload.tmp"
#define REPLACE_OLD_NAME  ".ec-replaced.tmp"

/**
 * @brief Leaves one complete design at the target and no two directory entries sharing its data.
 *
 * Safe to be cut off at any point and run again.
 *
 * @param target Drive-qualified path of the design being replaced, such as "0:/a/b.pes".
 * @param source Drive-qualified path of the design being moved over it, or NULL for an upload.
 * @param flush  Puts every write so far into flash; returns 0 on success.
 * @param ctx    Passed to @p flush.
 * @return true when done and flushed; false to try again later, having deleted nothing unsafely.
 */
bool replace_recover(const char *target, const char *source, int (*flush)(void *ctx), void *ctx);
