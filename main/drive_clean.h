/*
 * Windows marks a drive "not closed cleanly" while it writes. Unplugging leaves the mark behind, and
 * so does our own reconnect after an upload; Windows then offers to scan and fix at every connection.
 * This takes the mark away, but only from a drive that fat_check.c finds consistent.
 *
 * Only for moments when nobody else uses the drive: not mounted here, no USB host attached.
 */
#pragma once
#include <stdint.h>
#include "sdmmc_cmd.h"
#include "wear_levelling.h"

/* card is NULL when the drive is the internal flash. Call before the volume is first read. */
void drive_clean_init(wl_handle_t wl, sdmmc_card_t *card);
void drive_clean(uint32_t sectors, uint32_t budget_ms);
