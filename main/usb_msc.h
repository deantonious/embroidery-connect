/*
 * The firmware's own versions of the parts of esp_tinyusb's mass-storage callbacks that decide
 * whether data is safe, hooked in with --wrap (see CMakeLists.txt).
 *
 * esp_tinyusb accepts a write, tells the host it succeeded and writes it later, so a failure is
 * never seen. Here a write is carried out before it is answered, and everything a write command
 * buffered is in flash before its status goes to the host.
 */
#pragma once
#include "sdmmc_cmd.h"
#include "wear_levelling.h"

/* card == NULL: the drive is the wear-levelled partition wl. Call before USB starts. */
void usb_msc_init(wl_handle_t wl, sdmmc_card_t *card);
/* Held around a local mount, so it cannot happen in the middle of a host write. */
void usb_msc_lock(void);
void usb_msc_unlock(void);
/*
 * Waits until the host has stopped writing. Taking the drive in the middle of a copy would leave
 * the host's half-finished changes on it, and its cached view of the drive wrong. False if the
 * host is still at it after a while.
 */
bool usb_msc_wait_quiet(void);
/* A flush outside the USB callbacks failed: the host's current command has to fail too. */
void usb_msc_report_lost_write(void);
