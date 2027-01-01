idf_component_register(
    SRCS "main.c" "storage.c" "wifi_prov.c" "http_api.c" "status_led.c"
         "catalog.c" "design_preview.c" "display.c" "show.c" "font_nunito.c" "icons.c" "gfx.c" "lcd_panel.c" "screens.c" "device_info.c"
         "flash_coalesce.c" "flash_wrap.c" "usb_msc.c" "card_fs.c" "sd_card.c" "dev_routes.c" "fat_check.c" "drive_clean.c"
         "replace_guard.c" "replace_recover.c"
    INCLUDE_DIRS "."
    REQUIRES soc hal esp_hw_support esp_app_format esp_wifi esp_netif esp_event nvs_flash esp_http_server fatfs wear_levelling sdmmc driver vfs lwip esp_partition esp_timer esp_lcd esp_rom
    EMBED_TXTFILES "web/setup.html")

# The device's page is stored compressed, as browsers take it. Below idf_component_register, as
# the script-mode pass that collects requirements stops there.
idf_build_get_property(python PYTHON)
set(index_html "${COMPONENT_DIR}/web/index.html")
set(index_gz "${CMAKE_CURRENT_BINARY_DIR}/index.html.gz")
add_custom_command(OUTPUT "${index_gz}"
    COMMAND ${python} -c "import gzip,sys;open(sys.argv[2],'wb').write(gzip.compress(open(sys.argv[1],'rb').read(),9,mtime=0))" "${index_html}" "${index_gz}"
    DEPENDS "${index_html}"
    VERBATIM)
add_custom_target(index_html_gz DEPENDS "${index_gz}")
target_add_binary_data(${COMPONENT_LIB} "${index_gz}" BINARY DEPENDS index_html_gz)

# flash_wrap.c and usb_msc.c take over these calls of FatFs, esp_tinyusb and TinyUSB at link time.
# -u pulls the replacements in even where the only caller comes later on the link line.
foreach(symbol wl_read wl_write wl_erase_range tud_msc_read10_cb tud_msc_write10_cb tud_msc_scsi_cb usbd_edpt_xfer)
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=${symbol}" "-u __wrap_${symbol}")
endforeach()
