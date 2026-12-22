#include "dev_routes.h"

#if CONFIG_EC_DEV_DOWNLOAD_ROUTE

#include <inttypes.h>
#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_private/periph_ctrl.h"
#include "esp_system.h"
#include "soc/rtc_cntl_reg.h"
#include "soc/usb_serial_jtag_reg.h"
#include "storage.h"

static const char *TAG = "dev_routes";

#define USB_DM_GPIO 19
#define USB_DP_GPIO 20

static bool (*s_authorized)(httpd_req_t *req);

static void enter_download_mode(void)
{
    /* TinyUSB took the pins' PHY for USB-OTG; the ROM's loader expects it on USB-Serial-JTAG. */
    periph_module_reset(PERIPH_USB_MODULE);
    periph_module_disable(PERIPH_USB_MODULE);
    CLEAR_PERI_REG_MASK(RTC_CNTL_USB_CONF_REG,
                        RTC_CNTL_SW_HW_USB_PHY_SEL | RTC_CNTL_SW_USB_PHY_SEL | RTC_CNTL_USB_PAD_ENABLE);
    CLEAR_PERI_REG_MASK(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_PHY_SEL | USB_SERIAL_JTAG_USB_PAD_ENABLE);
    /* Holding both lines low is an unplug to the host, so it enumerates the loader afresh. */
    const gpio_config_t low = {
        .pin_bit_mask = 1ULL << USB_DM_GPIO | 1ULL << USB_DP_GPIO,
        .mode = GPIO_MODE_OUTPUT_OD,
    };
    gpio_config(&low);
    gpio_set_level(USB_DM_GPIO, 0);
    gpio_set_level(USB_DP_GPIO, 0);
    vTaskDelay(pdMS_TO_TICKS(100));
    SET_PERI_REG_MASK(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_USB_PAD_ENABLE);
    REG_WRITE(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
}

static void restart_task(void *arg)
{
    /* Time for the reply to leave. */
    vTaskDelay(pdMS_TO_TICKS(1000));
    /* Flush and leave the card idle while USB still works; the flags set then survive the reset. */
    storage_shutdown();
    enter_download_mode();
    esp_restart();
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

void dev_routes_register(httpd_handle_t server, bool (*authorized)(httpd_req_t *req))
{
    s_authorized = authorized;
    const httpd_uri_t routes[] = {
        {.uri = "/api/dev/download", .method = HTTP_POST, .handler = download_handler},
        {.uri = "/api/dev/heap", .method = HTTP_GET, .handler = heap_handler},
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        if (httpd_register_uri_handler(server, &routes[i]) != ESP_OK) {
            ESP_LOGE(TAG, "register %s failed", routes[i].uri);
        }
    }
    ESP_LOGW(TAG, "development routes are enabled");
}

#endif
