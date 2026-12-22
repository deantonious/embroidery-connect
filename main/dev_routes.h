/*
 * Development aid, compiled in only with CONFIG_EC_DEV_DOWNLOAD_ROUTE:
 * POST /api/dev/download restarts once without the USB drive, which leaves the port to esptool, so
 * the board can be flashed without touching its button; GET /api/dev/heap reports the heap;
 * GET /api/dev/raw reads sectors of the drive.
 */
#pragma once
#include <stdbool.h>
#include "sdkconfig.h"
#include "esp_http_server.h"

#if CONFIG_EC_DEV_DOWNLOAD_ROUTE
/* authorized decides whether a request carries the access code. */
void dev_routes_register(httpd_handle_t server, bool (*authorized)(httpd_req_t *req));
/* True once after POST /api/dev/download: this start should leave the USB port to esptool. */
bool dev_skip_usb_once(void);
#endif
