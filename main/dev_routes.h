/*
 * Development aid, compiled in only with CONFIG_EC_DEV_DOWNLOAD_ROUTE:
 * POST /api/dev/download restarts into the ROM's USB download mode, so the board can be flashed
 * without touching its button; GET /api/dev/heap reports the heap.
 */
#pragma once
#include <stdbool.h>
#include "sdkconfig.h"
#include "esp_http_server.h"

#if CONFIG_EC_DEV_DOWNLOAD_ROUTE
/* authorized decides whether a request carries the access code. */
void dev_routes_register(httpd_handle_t server, bool (*authorized)(httpd_req_t *req));
#endif
