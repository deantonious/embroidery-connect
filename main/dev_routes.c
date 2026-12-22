#include "dev_routes.h"

#if CONFIG_EC_DEV_DOWNLOAD_ROUTE

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "hal/wdt_hal.h"
#include "nvs.h"
#include "storage.h"

static const char *TAG = "dev_routes";

#define NVS_NS       "dev"
#define SKIP_USB_KEY "skip_usb"

static bool (*s_authorized)(httpd_req_t *req);

/*
 * TinyUSB owns the USB pins until a reset that reaches the RTC domain gives them back to
 * USB-Serial-JTAG. The next start then leaves the drive off once, so esptool finds its port.
 */
static void restart_without_drive(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, SKIP_USB_KEY, 1);
        nvs_commit(h);
        nvs_close(h);
    }
    wdt_hal_context_t rwdt = RWDT_HAL_CONTEXT_DEFAULT();
    wdt_hal_init(&rwdt, WDT_RWDT, 0, false);
    wdt_hal_write_protect_disable(&rwdt);
    wdt_hal_config_stage(&rwdt, WDT_STAGE0, 2000, WDT_STAGE_ACTION_RESET_RTC);
    wdt_hal_enable(&rwdt);
    wdt_hal_write_protect_enable(&rwdt);
    for (;;) {
        vTaskDelay(portMAX_DELAY);
    }
}

bool dev_skip_usb_once(void)
{
    nvs_handle_t h;
    uint8_t skip = 0;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_get_u8(h, SKIP_USB_KEY, &skip);
        if (skip) {
            nvs_erase_key(h, SKIP_USB_KEY);
            nvs_commit(h);
        }
        nvs_close(h);
    }
    return skip != 0;
}

static void restart_task(void *arg)
{
    /* Time for the reply to leave. */
    vTaskDelay(pdMS_TO_TICKS(1000));
    storage_shutdown();
    restart_without_drive();
}

static esp_err_t reply(httpd_req_t *req, const char *status, const char *body)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t download_handler(httpd_req_t *req)
{
    if (!s_authorized(req)) {
        return reply(req, "401 Unauthorized", "{\"error\":\"access code required\"}");
    }
    if (xTaskCreate(restart_task, "dev_download", 4096, NULL, 5, NULL) != pdPASS) {
        return reply(req, "500 Internal Server Error", "{\"error\":\"out of memory\"}");
    }
    return reply(req, "202 Accepted", "{\"ok\":true}");
}

static esp_err_t heap_handler(httpd_req_t *req)
{
    if (!s_authorized(req)) {
        return reply(req, "401 Unauthorized", "{\"error\":\"access code required\"}");
    }
    char body[128];
    const uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    snprintf(body, sizeof(body), "{\"free\":%u,\"largest\":%u,\"minimumEver\":%u}",
             (unsigned)heap_caps_get_free_size(caps), (unsigned)heap_caps_get_largest_free_block(caps),
             (unsigned)heap_caps_get_minimum_free_size(caps));
    return reply(req, "200 OK", body);
}

/* GET /api/dev/raw?lba=<n>&count=<n>: sectors as they are on the drive, for checking the file system. */
static esp_err_t raw_handler(httpd_req_t *req)
{
    if (!s_authorized(req)) {
        return reply(req, "401 Unauthorized", "{\"error\":\"access code required\"}");
    }
    char query[64], val[16];
    uint32_t lba = 0, count = 1;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        if (httpd_query_key_value(query, "lba", val, sizeof(val)) == ESP_OK) {
            lba = strtoul(val, NULL, 10);
        }
        if (httpd_query_key_value(query, "count", val, sizeof(val)) == ESP_OK) {
            count = strtoul(val, NULL, 10);
        }
    }
    const uint32_t batch = 8;
    uint8_t *buf = heap_caps_malloc(batch * 512, MALLOC_CAP_DMA);
    if (!buf) {
        return reply(req, "500 Internal Server Error", "{\"error\":\"out of memory\"}");
    }
    httpd_resp_set_type(req, "application/octet-stream");
    esp_err_t err = ESP_OK;
    while (count > 0 && err == ESP_OK) {
        uint32_t n = count < batch ? count : batch;
        err = storage_read_raw(lba, buf, n);
        if (err == ESP_OK) {
            err = httpd_resp_send_chunk(req, (char *)buf, n * 512);
        }
        lba += n;
        count -= n;
    }
    free(buf);
    return err == ESP_OK ? httpd_resp_send_chunk(req, NULL, 0) : ESP_FAIL;
}

/* GET /api/dev/sd?width=<1|4>&khz=<n>&lba=<n>: reads one card sector that way, with every error. */
static esp_err_t sd_handler(httpd_req_t *req)
{
    if (!s_authorized(req)) {
        return reply(req, "401 Unauthorized", "{\"error\":\"access code required\"}");
    }
    char query[64], val[16];
    static const char *const names[] = {"width", "khz", "lba"};
    uint32_t v[3] = {0, 20000, 0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        for (int i = 0; i < 3; i++) {
            if (httpd_query_key_value(query, names[i], val, sizeof(val)) == ESP_OK) {
                v[i] = strtoul(val, NULL, 10);
            }
        }
    }
    static char out[512];
    storage_test_card(v[0], v[1], v[2], out, sizeof(out));
    return reply(req, "200 OK", out);
}

/* GET /api/dev/wifi?tx=<quarter dBm>: the state of the link, after changing the transmit power if asked. */
static esp_err_t wifi_handler(httpd_req_t *req)
{
    if (!s_authorized(req)) {
        return reply(req, "401 Unauthorized", "{\"error\":\"access code required\"}");
    }
    char query[32], val[8];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "tx", val, sizeof(val)) == ESP_OK) {
        esp_wifi_set_max_tx_power(atoi(val));
    }
    wifi_ap_record_t ap = {0};
    int8_t tx = 0;
    wifi_ps_type_t ps = 0;
    esp_wifi_sta_get_ap_info(&ap);
    esp_wifi_get_max_tx_power(&tx);
    esp_wifi_get_ps(&ps);
    char body[160];
    snprintf(body, sizeof(body), "{\"rssi\":%d,\"channel\":%d,\"second\":%d,\"b\":%d,\"g\":%d,\"n\":%d,\"txQdbm\":%d,\"sleep\":%d}",
             ap.rssi, ap.primary, ap.second, ap.phy_11b, ap.phy_11g, ap.phy_11n, tx, ps);
    return reply(req, "200 OK", body);
}

/* POST /api/dev/sink: takes a body and drops it, to time the network alone. */
static esp_err_t sink_handler(httpd_req_t *req)
{
    if (!s_authorized(req)) {
        return reply(req, "401 Unauthorized", "{\"error\":\"access code required\"}");
    }
    char *buf = malloc(4096);
    int left = req->content_len;
    while (buf && left > 0) {
        int n = httpd_req_recv(req, buf, left < 4096 ? left : 4096);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (n <= 0) {
            free(buf);
            return ESP_FAIL;
        }
        left -= n;
    }
    free(buf);
    return reply(req, "200 OK", "{\"ok\":true}");
}

void dev_routes_register(httpd_handle_t server, bool (*authorized)(httpd_req_t *req))
{
    s_authorized = authorized;
    const httpd_uri_t routes[] = {
        {.uri = "/api/dev/download", .method = HTTP_POST, .handler = download_handler},
        {.uri = "/api/dev/heap", .method = HTTP_GET, .handler = heap_handler},
        {.uri = "/api/dev/raw", .method = HTTP_GET, .handler = raw_handler},
        {.uri = "/api/dev/sd", .method = HTTP_GET, .handler = sd_handler},
        {.uri = "/api/dev/wifi", .method = HTTP_GET, .handler = wifi_handler},
        {.uri = "/api/dev/sink", .method = HTTP_POST, .handler = sink_handler},
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        if (httpd_register_uri_handler(server, &routes[i]) != ESP_OK) {
            ESP_LOGE(TAG, "register %s failed", routes[i].uri);
        }
    }
    ESP_LOGW(TAG, "development routes are enabled");
}

#endif
