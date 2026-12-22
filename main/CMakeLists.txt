idf_component_register(
    SRCS "main.c" "storage.c" "wifi_prov.c" "http_api.c" "status_led.c"
         "catalog.c" "design_preview.c" "display.c" "font_nunito.c" "icons.c" "gfx.c" "lcd_panel.c" "screens.c" "device_info.c"
    INCLUDE_DIRS "."
    REQUIRES esp_app_format esp_wifi esp_netif esp_event nvs_flash esp_http_server fatfs wear_levelling sdmmc driver vfs lwip esp_partition esp_timer esp_lcd esp_rom
    EMBED_TXTFILES "web/index.html" "web/setup.html")
