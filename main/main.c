#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "board.h"
#include "catalog.h"
#include "device_info.h"
#include "display.h"
#include "esp_heap_caps.h"
#include "http_api.h"
#include "replace_guard.h"
#include "status_led.h"
#include "storage.h"
#include "wifi_prov.h"

static const char *TAG = "main";

#define BOOT_SCAN_MS 5000

static void watch_boot_button(void *arg)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << BOARD_BOOT_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&io);
    int held_ms = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(100));
        bool down = gpio_get_level(BOARD_BOOT_GPIO) == 0;
        if (down && held_ms == 0) {
            display_wake();
        }
        if (!down && held_ms > 0 && held_ms < 2000) {
            ESP_LOGI(TAG, "BOOT tapped: pairing window open");
            http_api_open_pairing();
        }
        held_ms = down ? held_ms + 100 : 0;
        // Shorter presses are pairing taps, so the hold only shows once it can no longer be one.
        status_led_set_hold(held_ms >= 2000 ? LED_HOLD_HELD : LED_HOLD_NONE);
        display_set_hold(held_ms >= 2000 ? DISPLAY_HOLD_HELD : DISPLAY_HOLD_NONE);
        if (held_ms >= 5000) {
            ESP_LOGW(TAG, "BOOT held 5 s: forgetting Wi-Fi");
            status_led_set_hold(LED_HOLD_ARMED);
            display_set_hold(DISPLAY_HOLD_ARMED);
            vTaskDelay(pdMS_TO_TICKS(500));
            wifi_prov_forget_and_restart();
        }
    }
}

static led_net_t current_net_led(void)
{
    switch (wifi_prov_state()) {
    case NET_SETUP_AP:
        return LED_NET_SETUP;
    case NET_CONNECTING:
        return wifi_prov_last_error() ? LED_NET_FAILED : LED_NET_CONNECTING;
    default:
        if (http_api_pairing_open()) {
            return LED_NET_PAIRING;
        }
        return storage_usb_host_connected() ? LED_NET_ONLINE_HOST : LED_NET_ONLINE_FREE;
    }
}

static void follow_network_state(void *arg)
{
    for (;;) {
        status_led_set_net(current_net_led());
        vTaskDelay(pdMS_TO_TICKS(250));
    }
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    status_led_init();
    display_init();

    err = storage_init();
    if (err == ESP_OK) {
        // A replace cut off by a power loss is put right before anything else touches the files.
        replace_guard_boot();
        // The info file is put back before the machine first sees the drive, so it never sees it change.
        device_info_restore();
        // Previews are read before the machine can see the drive, so it never loses it for them.
        if (BOARD_HAS_LCD) {
            catalog_init();
            if (storage_ok() && storage_begin_local(false) == ESP_OK) {
                catalog_refresh(BOOT_SCAN_MS, NULL);
                storage_end_local(false);
            }
        }
        err = storage_start_usb();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "no storage");
        status_led_set_storage_error(true);
        display_ready();
        return;
    }
    ESP_LOGI(TAG, "%s, storage %s%s", BOARD_NAME, storage_backend_name(), storage_ok() ? "" : " (ERROR)");

    ESP_ERROR_CHECK(wifi_prov_start());
    ESP_ERROR_CHECK(http_api_start());
    device_info_start();

    xTaskCreate(watch_boot_button, "boot_btn", 4096, NULL, 5, NULL);
    xTaskCreate(follow_network_state, "net_led", 3072, NULL, 4, NULL);
    display_ready();
    ESP_LOGI(TAG, "heap free %u B, largest block %u B", (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
}
