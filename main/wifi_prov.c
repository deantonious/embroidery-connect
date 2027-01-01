#include "wifi_prov.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "mdns.h"
#include "nvs.h"

#include "http_api.h"

static const char *TAG = "wifi_prov";

#define NVS_NS "wifi"
#define HOSTNAME_KEY "hostname"
#define HOSTNAME_MAX 63
#define SSID_MAX 32
#define PASS_MAX 64
#define SCAN_MAX 20
#define STA_TIMEOUT_S 20
#define AP_RETRY_S 60
#define AP_IP "192.168.4.1"
#define AWAKE_US (10 * 1000 * 1000)

extern const char setup_html_start[] asm("_binary_setup_html_start");
extern const char setup_html_end[] asm("_binary_setup_html_end");

static volatile net_state_t s_state = NET_CONNECTING;
static volatile bool s_ap_up;
static bool s_have_creds;
static volatile bool s_scanning;
static volatile uint8_t s_last_reason;
static bool s_mdns_ready;
static char s_hostname[HOSTNAME_MAX + 1] = CONFIG_EC_HOSTNAME;
static SemaphoreHandle_t s_lock;
static esp_netif_t *s_sta_netif;

static SemaphoreHandle_t s_awake_lock;
static esp_timer_handle_t s_sleep_timer;
static int64_t s_last_traffic_us;
static bool s_awake;

static volatile bool s_dns_run;
static volatile TaskHandle_t s_dns_task;

static size_t dns_build_reply(uint8_t *buf, size_t len, size_t cap)
{
    if (len < 12) {
        return 0;
    }
    uint16_t flags = (uint16_t)((buf[2] << 8) | buf[3]);
    if ((flags & 0x8000) || ((flags >> 11) & 0x0F) != 0) {
        return 0;
    }
    if (((buf[4] << 8) | buf[5]) != 1) {
        return 0;
    }

    size_t pos = 12;
    for (;;) {
        if (pos >= len) {
            return 0;
        }
        uint8_t label = buf[pos];
        if (label == 0) {
            pos++;
            break;
        }
        if (label & 0xC0) {
            return 0;
        }
        pos += 1 + (size_t)label;
    }
    if (pos + 4 > len) {
        return 0;
    }
    uint16_t qtype = (uint16_t)((buf[pos] << 8) | buf[pos + 1]);
    size_t qend = pos + 4;
    if (qend + 16 > cap) {
        return 0;
    }

    bool answer = qtype == 1;
    buf[2] = (uint8_t)(0x80 | (buf[2] & 0x01));
    buf[3] = 0x80;
    buf[6] = 0;
    buf[7] = answer ? 1 : 0;
    buf[8] = buf[9] = buf[10] = buf[11] = 0;
    if (!answer) {
        return qend;
    }

    static const uint8_t rr[] = {0xC0, 0x0C, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x3C, 0x00, 0x04, 192, 168, 4, 1};
    memcpy(buf + qend, rr, sizeof rr);
    return qend + sizeof rr;
}

static void dns_task(void *arg)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0) {
        ESP_LOGE(TAG, "dns socket failed");
        s_dns_run = false;
        s_dns_task = NULL;
        vTaskDelete(NULL);
        return;
    }
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(53),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    // The timeout lets the loop notice s_dns_run going false without a signal.
    struct timeval tv = {.tv_sec = 1, .tv_usec = 0};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    if (bind(sock, (struct sockaddr *)&addr, sizeof addr) < 0) {
        ESP_LOGE(TAG, "dns bind failed");
        s_dns_run = false;
    }

    uint8_t buf[512];
    while (s_dns_run) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof from;
        int n = recvfrom(sock, buf, sizeof buf, 0, (struct sockaddr *)&from, &from_len);
        if (n <= 0) {
            continue;
        }
        size_t out = dns_build_reply(buf, (size_t)n, sizeof buf);
        if (out > 0) {
            sendto(sock, buf, out, 0, (struct sockaddr *)&from, from_len);
        }
    }
    close(sock);
    s_dns_task = NULL;
    vTaskDelete(NULL);
}

static void dns_start(void)
{
    if (s_dns_run) {
        return;
    }
    s_dns_run = true;
    if (s_dns_task == NULL) {
        TaskHandle_t h = NULL;
        if (xTaskCreate(dns_task, "dns", 3072, NULL, 3, &h) == pdPASS) {
            s_dns_task = h;
        } else {
            s_dns_run = false;
        }
    }
}

static void dns_stop(void)
{
    s_dns_run = false;
}

/*
 * Modem sleep parks the radio between beacons, which adds up to a fifth of a second to every
 * exchange and throttles transfers. Leaving it off all the time would raise the idle current, and
 * machines' USB ports are weak, so it is off only while someone is talking to the server.
 */
static void sleep_when_quiet(void *arg)
{
    (void)arg;
    xSemaphoreTake(s_awake_lock, portMAX_DELAY);
    int64_t left = s_last_traffic_us + AWAKE_US - esp_timer_get_time();
    if (left > 0) {
        esp_timer_start_once(s_sleep_timer, left);
    } else {
        s_awake = false;
        esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    }
    xSemaphoreGive(s_awake_lock);
}

void wifi_prov_stay_awake(void)
{
    // The setup access point never sleeps, and the driver ignores the setting for it.
    if (!s_sleep_timer || s_ap_up) {
        return;
    }
    xSemaphoreTake(s_awake_lock, portMAX_DELAY);
    s_last_traffic_us = esp_timer_get_time();
    if (!s_awake && esp_wifi_set_ps(WIFI_PS_NONE) == ESP_OK) {
        s_awake = true;
        esp_timer_start_once(s_sleep_timer, AWAKE_US);
    }
    xSemaphoreGive(s_awake_lock);
}

// Wi-Fi transmit peaks are a classic cause of brownouts on weak host USB ports.
static void cap_tx_power(void)
{
    esp_err_t err = esp_wifi_set_max_tx_power(CONFIG_EC_WIFI_MAX_TX_QDBM);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "set_max_tx_power: %s", esp_err_to_name(err));
    }
}

static void open_setup_ap(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_ap_up && s_state != NET_ONLINE) {
        wifi_config_t ap = {0};
        size_t n = strlen(CONFIG_EC_SETUP_SSID);
        if (n > SSID_MAX) {
            n = SSID_MAX;
        }
        memcpy(ap.ap.ssid, CONFIG_EC_SETUP_SSID, n);
        ap.ap.ssid_len = (uint8_t)n;
        ap.ap.channel = 1;
        ap.ap.max_connection = 4;
        ap.ap.authmode = WIFI_AUTH_OPEN;
        if (esp_wifi_set_mode(WIFI_MODE_APSTA) == ESP_OK && esp_wifi_set_config(WIFI_IF_AP, &ap) == ESP_OK) {
            s_ap_up = true;
            cap_tx_power();
            s_state = NET_SETUP_AP;
            dns_start();
            ESP_LOGI(TAG, "setup AP \"%s\" up", CONFIG_EC_SETUP_SSID);
        } else {
            ESP_LOGE(TAG, "could not start setup AP");
        }
    }
    xSemaphoreGive(s_lock);
}

static void go_online(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state = NET_ONLINE;
    if (s_ap_up) {
        dns_stop();
        esp_wifi_set_mode(WIFI_MODE_STA);
        cap_tx_power();
        s_ap_up = false;
    }
    if (!s_mdns_ready) {
        if (mdns_init() == ESP_OK) {
            mdns_hostname_set(s_hostname);
            mdns_instance_name_set(CONFIG_EC_DISPLAY_NAME);
            mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
            s_mdns_ready = true;
        } else {
            ESP_LOGE(TAG, "mdns init failed");
        }
    }
    xSemaphoreGive(s_lock);
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (s_have_creds) {
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *ev = data;
        ESP_LOGW(TAG, "disconnected from \"%.*s\", reason %d, rssi %d", ev->ssid_len, (const char *)ev->ssid,
                 ev->reason, ev->rssi);
        // The driver reports a generic follow-up failure after the real cause; keep the cause.
        if (ev->reason != WIFI_REASON_CONNECTION_FAIL && ev->reason != WIFI_REASON_ASSOC_LEAVE) {
            s_last_reason = ev->reason;
        }
        if (s_state == NET_ONLINE) {
            s_state = s_ap_up ? NET_SETUP_AP : NET_CONNECTING;
        }
        // Each attempt scans every channel, which takes the radio away from the setup AP; while it
        // is up, fallback_task retries at a slow pace instead.
        if (s_have_creds && !s_scanning && !s_ap_up) {
            esp_wifi_connect();
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = data;
        ESP_LOGI(TAG, "online at " IPSTR, IP2STR(&ev->ip_info.ip));
        s_last_reason = 0;
        go_online();
    }
}

static void fallback_task(void *arg)
{
    int offline_s = 0;
    int ap_s = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (s_ap_up && s_have_creds && s_state != NET_ONLINE) {
            wifi_sta_list_t clients;
            bool phone_on_setup = esp_wifi_ap_get_sta_list(&clients) == ESP_OK && clients.num > 0;
            if (phone_on_setup) {
                ap_s = 0;
            } else if (++ap_s >= AP_RETRY_S) {
                ap_s = 0;
                esp_wifi_connect();
            }
        }
        if (s_state == NET_CONNECTING && !s_ap_up) {
            if (++offline_s >= STA_TIMEOUT_S) {
                ESP_LOGW(TAG, "not connected after %d s, opening setup AP", STA_TIMEOUT_S);
                open_setup_ap();
                offline_s = 0;
            }
        } else {
            offline_s = 0;
        }
    }
}

static bool load_credentials(wifi_config_t *cfg)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    char ssid[SSID_MAX + 1] = {0};
    char pass[PASS_MAX + 1] = {0};
    size_t sl = sizeof ssid;
    size_t pl = sizeof pass;
    bool ok = nvs_get_str(h, "ssid", ssid, &sl) == ESP_OK && ssid[0] != '\0';
    if (ok && nvs_get_str(h, "pass", pass, &pl) != ESP_OK) {
        pass[0] = '\0';
    }
    nvs_close(h);
    if (ok) {
        memcpy(cfg->sta.ssid, ssid, strlen(ssid));
        memcpy(cfg->sta.password, pass, strlen(pass));
    }
    return ok;
}

static bool hostname_is_valid(const char *s)
{
    size_t n = strlen(s);
    if (n == 0 || n > HOSTNAME_MAX || s[0] == '-' || s[n - 1] == '-') {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) {
            return false;
        }
    }
    return true;
}

static void load_hostname(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    char name[HOSTNAME_MAX + 1];
    size_t len = sizeof(name);
    if (nvs_get_str(h, HOSTNAME_KEY, name, &len) == ESP_OK && hostname_is_valid(name)) {
        strcpy(s_hostname, name);
    }
    nvs_close(h);
}

const char *wifi_prov_hostname(void)
{
    return s_hostname;
}

esp_err_t wifi_prov_set_hostname(const char *name)
{
    const char *next = name[0] ? name : CONFIG_EC_HOSTNAME;
    if (!hostname_is_valid(next)) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = name[0] ? nvs_set_str(h, HOSTNAME_KEY, name) : nvs_erase_key(h, HOSTNAME_KEY);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK; // resetting a hostname that was never changed
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        return err;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    strcpy(s_hostname, next);
    if (s_mdns_ready) {
        mdns_hostname_set(s_hostname);
    }
    // Used for DHCP from the next (re)connection.
    esp_netif_set_hostname(s_sta_netif, s_hostname);
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "hostname is now %s", s_hostname);
    return ESP_OK;
}

esp_err_t wifi_prov_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    ESP_ERROR_CHECK(esp_netif_init());
    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    s_sta_netif = esp_netif_create_default_wifi_sta();
    load_hostname();
    esp_netif_set_hostname(s_sta_netif, s_hostname);
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    // Credentials live in our own NVS namespace; keeping the driver's copy in RAM avoids two sources of truth.
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL));

    wifi_config_t sta = {0};
    s_have_creds = load_credentials(&sta);
    s_state = s_have_creds ? NET_CONNECTING : NET_SETUP_AP;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    if (s_have_creds) {
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta));
        ESP_LOGI(TAG, "joining saved network \"%s\"", (const char *)sta.sta.ssid);
    }
    ESP_ERROR_CHECK(esp_wifi_start());
    cap_tx_power();

    s_awake_lock = xSemaphoreCreateMutex();
    const esp_timer_create_args_t sleep_args = {.callback = sleep_when_quiet, .name = "wifi_sleep"};
    if (!s_awake_lock || esp_timer_create(&sleep_args, &s_sleep_timer) != ESP_OK) {
        ESP_LOGW(TAG, "modem sleep stays at its default");
        s_sleep_timer = NULL;
    }

    if (!s_have_creds) {
        // APSTA even without credentials: the scan in /api/scan needs the STA interface.
        s_state = NET_CONNECTING;
        open_setup_ap();
    }

    xTaskCreate(fallback_task, "wifi_fb", 3072, NULL, 3, NULL);
    return ESP_OK;
}

net_state_t wifi_prov_state(void)
{
    return s_state;
}

void wifi_prov_ip(char *buf, size_t len)
{
    if (buf == NULL || len == 0) {
        return;
    }
    esp_netif_ip_info_t info;
    if (s_state == NET_ONLINE && s_sta_netif && esp_netif_get_ip_info(s_sta_netif, &info) == ESP_OK && info.ip.addr != 0) {
        snprintf(buf, len, IPSTR, IP2STR(&info.ip));
    } else {
        snprintf(buf, len, "%s", AP_IP);
    }
}

int wifi_prov_signal(char *ssid, size_t len)
{
    wifi_ap_record_t ap;
    if (s_state != NET_ONLINE || esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
        snprintf(ssid, len, "%s", "");
        return 0;
    }
    snprintf(ssid, len, "%s", (const char *)ap.ssid);
    return ap.rssi;
}

const char *wifi_prov_last_error(void)
{
    switch (s_last_reason) {
    case 0:
        return NULL;
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_MIC_FAILURE:
        return "wrong password";
    case WIFI_REASON_NO_AP_FOUND:
        return "network not found (it must be 2.4 GHz)";
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
        return "the network's security mode isn't supported (try WPA2 or WPA2/WPA3)";
    case WIFI_REASON_AUTH_FAIL:
        return "the access point refused the device";
    default:
        return "couldn't join";
    }
}

void wifi_prov_forget_and_restart(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, "ssid");
        nvs_erase_key(h, "pass");
        nvs_commit(h);
        nvs_close(h);
    }
    esp_restart();
}

static esp_err_t send_404(httpd_req_t *req)
{
    return httpd_resp_send_404(req);
}

static esp_err_t setup_page_handler(httpd_req_t *req)
{
    if (s_state != NET_SETUP_AP) {
        return send_404(req);
    }
    httpd_resp_set_type(req, "text/html");
    // EMBED_TXTFILES appends a NUL, which is inside [start, end).
    return httpd_resp_send(req, setup_html_start, (ssize_t)(setup_html_end - setup_html_start - 1));
}

static esp_err_t probe_handler(httpd_req_t *req)
{
    if (s_state != NET_SETUP_AP) {
        return send_404(req);
    }
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://" AP_IP "/setup");
    return httpd_resp_send(req, NULL, 0);
}

static int ap_rssi_cmp(const void *a, const void *b)
{
    return (int)((const wifi_ap_record_t *)b)->rssi - (int)((const wifi_ap_record_t *)a)->rssi;
}

static size_t json_escape(const uint8_t *in, char *out, size_t cap)
{
    size_t o = 0;
    for (const uint8_t *p = in; *p && o + 7 < cap; p++) {
        uint8_t c = *p;
        if (c == '"' || c == '\\') {
            out[o++] = '\\';
            out[o++] = (char)c;
        } else if (c < 0x20 || c == 0x7F) {
            o += (size_t)snprintf(out + o, cap - o, "\\u%04x", c);
        } else {
            out[o++] = (char)c;
        }
    }
    out[o] = '\0';
    return o;
}

static esp_err_t scan_handler(httpd_req_t *req)
{
    if (s_state != NET_SETUP_AP) {
        return send_404(req);
    }
    // The driver refuses to scan while the station is mid-connect, and a slow retry of the saved
    // network may be under way; stop it for the length of the scan.
    s_scanning = true;
    if (s_have_creds) {
        esp_wifi_disconnect();
    }
    wifi_scan_config_t scan = {.show_hidden = false};
    esp_err_t err = ESP_FAIL;
    for (int attempt = 0; attempt < 3 && err != ESP_OK; attempt++) {
        if (attempt) {
            vTaskDelay(pdMS_TO_TICKS(300));
        }
        err = esp_wifi_scan_start(&scan, true);
    }
    s_scanning = false;
    uint16_t num = 0;
    wifi_ap_record_t *recs = NULL;
    if (err == ESP_OK) {
        esp_wifi_scan_get_ap_num(&num);
        if (num > 40) {
            num = 40;
        }
        recs = calloc(num ? num : 1, sizeof *recs);
        if (recs == NULL || esp_wifi_scan_get_ap_records(&num, recs) != ESP_OK) {
            num = 0;
        }
        ESP_LOGI(TAG, "scan found %u networks", num);
    } else {
        ESP_LOGW(TAG, "scan failed: %s", esp_err_to_name(err));
    }
    if (s_have_creds && !s_ap_up) {
        esp_wifi_connect();
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr_chunk(req, "[");
    if (recs != NULL && num > 0) {
        qsort(recs, num, sizeof *recs, ap_rssi_cmp);
        int sent = 0;
        for (uint16_t i = 0; i < num && sent < SCAN_MAX; i++) {
            if (recs[i].ssid[0] == '\0') {
                continue;
            }
            bool dup = false;
            for (uint16_t j = 0; j < i; j++) {
                if (strcmp((const char *)recs[i].ssid, (const char *)recs[j].ssid) == 0) {
                    dup = true;
                    break;
                }
            }
            if (dup) {
                continue;
            }
            char esc[SSID_MAX * 6 + 1];
            json_escape(recs[i].ssid, esc, sizeof esc);
            char line[SSID_MAX * 6 + 80];
            snprintf(line, sizeof line, "%s{\"ssid\":\"%s\",\"rssi\":%d,\"secure\":%s}", sent ? "," : "", esc,
                     recs[i].rssi, recs[i].authmode != WIFI_AUTH_OPEN ? "true" : "false");
            httpd_resp_sendstr_chunk(req, line);
            sent++;
        }
    }
    free(recs);
    httpd_resp_sendstr_chunk(req, "]");
    return httpd_resp_sendstr_chunk(req, NULL);
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

// Decodes src[0..src_len) into dst; returns the decoded length, or -1 on overflow or a bad escape.
static int url_decode(const char *src, size_t src_len, char *dst, size_t dst_cap)
{
    size_t o = 0;
    for (size_t i = 0; i < src_len; i++) {
        char c = src[i];
        if (c == '+') {
            c = ' ';
        } else if (c == '%') {
            if (i + 2 >= src_len) {
                return -1;
            }
            int hi = hex_val(src[i + 1]);
            int lo = hex_val(src[i + 2]);
            if (hi < 0 || lo < 0) {
                return -1;
            }
            c = (char)((hi << 4) | lo);
            i += 2;
        }
        if (o + 1 >= dst_cap) {
            return -1;
        }
        dst[o++] = c;
    }
    dst[o] = '\0';
    return (int)o;
}

// Finds key in an urlencoded body and decodes its value. Returns -1 if absent or invalid.
static int form_field(const char *body, size_t len, const char *key, char *dst, size_t dst_cap)
{
    size_t klen = strlen(key);
    size_t pos = 0;
    while (pos < len) {
        size_t end = pos;
        while (end < len && body[end] != '&') {
            end++;
        }
        if (end - pos > klen && memcmp(body + pos, key, klen) == 0 && body[pos + klen] == '=') {
            size_t vstart = pos + klen + 1;
            return url_decode(body + vstart, end - vstart, dst, dst_cap);
        }
        pos = end + 1;
    }
    return -1;
}

static size_t html_escape(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    for (const char *p = in; *p; p++) {
        const char *rep = NULL;
        switch (*p) {
        case '&': rep = "&amp;"; break;
        case '<': rep = "&lt;"; break;
        case '>': rep = "&gt;"; break;
        case '"': rep = "&quot;"; break;
        case '\'': rep = "&#39;"; break;
        default: break;
        }
        size_t need = rep ? strlen(rep) : 1;
        if (o + need + 1 > cap) {
            break;
        }
        if (rep) {
            memcpy(out + o, rep, need);
        } else {
            out[o] = *p;
        }
        o += need;
    }
    out[o] = '\0';
    return o;
}

static void restart_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
}

static esp_err_t save_handler(httpd_req_t *req)
{
    if (s_state != NET_SETUP_AP) {
        return send_404(req);
    }
    if (req->content_len == 0 || req->content_len > 512) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad request size");
    }

    char body[513];
    size_t got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, body + got, req->content_len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (r <= 0) {
            return ESP_FAIL;
        }
        got += (size_t)r;
    }

    char ssid[SSID_MAX + 1];
    char pass[PASS_MAX + 1];
    int sl = form_field(body, got, "ssid", ssid, sizeof ssid);
    int pl = form_field(body, got, "pass", pass, sizeof pass);
    if (pl < 0) {
        pass[0] = '\0';
        pl = 0;
    }
    if (sl < 1 || sl > SSID_MAX) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "SSID must be 1 to 32 characters");
    }

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Could not save");
    }
    esp_err_t e = nvs_set_str(h, "ssid", ssid);
    if (e == ESP_OK) {
        e = nvs_set_str(h, "pass", pass);
    }
    if (e == ESP_OK) {
        e = nvs_commit(h);
    }
    nvs_close(h);
    if (e != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Could not save");
    }

    char esc[SSID_MAX * 6 + 1];
    html_escape(ssid, esc, sizeof esc);
    httpd_resp_set_type(req, "text/html");
    httpd_resp_sendstr_chunk(req,
                             "<!doctype html><html><head><meta charset=\"utf-8\">"
                             "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
                             "<title>Embroidery Connect setup</title></head>"
                             "<body style=\"font-family:sans-serif;max-width:32rem;margin:2rem auto;padding:0 1rem\">"
                             "<h1>Saved</h1><p>Saved. The device is restarting and joining <b>");
    httpd_resp_sendstr_chunk(req, esc);
    const char *code = http_api_access_code();
    char grouped[16];
    snprintf(grouped, sizeof grouped, "%.4s %s", code, code + 4);
    httpd_resp_sendstr_chunk(req,
                             "</b>; reconnect your phone to your normal Wi-Fi and open <b>http://");
    httpd_resp_sendstr_chunk(req, s_hostname);
    httpd_resp_sendstr_chunk(req,
                             ".local</b></p>"
                             "<p style=\"font:700 2rem/1.2 ui-monospace,monospace;letter-spacing:.1em;margin:1.5rem 0 .5rem\">");
    httpd_resp_sendstr_chunk(req, grouped);
    httpd_resp_sendstr_chunk(req,
                             "</p><p>Note this code. You'll need it to send designs. Lost it? "
                             "Press the button on the device once while it's on your Wi-Fi.</p></body></html>");
    esp_err_t sent = httpd_resp_sendstr_chunk(req, NULL);

    xTaskCreate(restart_task, "prov_restart", 4096, NULL, 5, NULL);
    return sent;
}

void wifi_prov_register_handlers(httpd_handle_t server)
{
    static const char *const probes[] = {"/generate_204", "/gen_204", "/hotspot-detect.html",
                                         "/connecttest.txt", "/ncsi.txt", "/fwlink"};
    httpd_uri_t u = {.method = HTTP_GET, .user_ctx = NULL};

    u.uri = "/setup";
    u.handler = setup_page_handler;
    if (httpd_register_uri_handler(server, &u) != ESP_OK) {
        ESP_LOGE(TAG, "register %s failed", u.uri);
    }

    u.uri = "/api/scan";
    u.handler = scan_handler;
    if (httpd_register_uri_handler(server, &u) != ESP_OK) {
        ESP_LOGE(TAG, "register %s failed", u.uri);
    }

    u.method = HTTP_POST;
    u.uri = "/api/wifi";
    u.handler = save_handler;
    if (httpd_register_uri_handler(server, &u) != ESP_OK) {
        ESP_LOGE(TAG, "register %s failed", u.uri);
    }

    u.method = HTTP_GET;
    u.handler = probe_handler;
    for (size_t i = 0; i < sizeof probes / sizeof probes[0]; i++) {
        u.uri = probes[i];
        if (httpd_register_uri_handler(server, &u) != ESP_OK) {
            ESP_LOGE(TAG, "register %s failed", u.uri);
        }
    }
}
