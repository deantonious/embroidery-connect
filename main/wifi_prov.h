#pragma once
#include <stddef.h>
#include "esp_err.h"
#include "esp_http_server.h"

typedef enum {
    NET_SETUP_AP,
    NET_CONNECTING,
    NET_ONLINE,
} net_state_t;

// Joins the saved network, or opens the setup access point (with a captive DNS) when there is
// none or it can't be joined within 20 s.
esp_err_t wifi_prov_start(void);
net_state_t wifi_prov_state(void);
void wifi_prov_ip(char *buf, size_t len);
// The network it is on ("" if none) and how strong that comes in, in dBm (0 if none).
int wifi_prov_signal(char *ssid, size_t len);
void wifi_prov_forget_and_restart(void);
// Call on any HTTP traffic: modem sleep stays off until the traffic has been quiet for a while.
// Cheap and safe from any task; does nothing while the setup access point is up.
void wifi_prov_stay_awake(void);
// The device's hostname (reachable as <hostname>.local). Defaults to CONFIG_EC_HOSTNAME and can
// be changed at runtime; the choice is kept in NVS and survives forgetting Wi-Fi.
const char *wifi_prov_hostname(void);
// Validates, stores and applies a new hostname: mDNS answers to it at once, DHCP uses it from the
// next connection. An empty name goes back to the default. Returns ESP_ERR_INVALID_ARG when the
// name is not a valid hostname (1-63 of a-z, 0-9 and '-', not starting or ending with '-').
esp_err_t wifi_prov_set_hostname(const char *name);
// Why the last attempt to join the saved network failed, in words, or NULL.
const char *wifi_prov_last_error(void);

// Adds the setup routes (/setup, /api/scan, POST /api/wifi and captive-portal probes) to the
// shared server. They only answer while in NET_SETUP_AP.
void wifi_prov_register_handlers(httpd_handle_t server);
