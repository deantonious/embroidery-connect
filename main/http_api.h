#pragma once
#include <stdbool.h>

#include "esp_err.h"

esp_err_t http_api_start(void);
const char *http_api_access_code(void);
void http_api_open_pairing(void);
bool http_api_pairing_open(void);
int http_api_pairing_seconds_left(void); // 0 when closed
