#pragma once
#include "sdkconfig.h"

#define LED_KIND_NONE   0
#define LED_KIND_WS2812 1
#define LED_KIND_APA102 2

#define BOARD_BOOT_GPIO 0

#if CONFIG_BOARD_S3_ZERO
#define BOARD_NAME       "ESP32-S3-Zero"
#define BOARD_LED_KIND   LED_KIND_WS2812
#define BOARD_LED_GPIO   21
#define BOARD_LED_CLK_GPIO (-1)
#define BOARD_HAS_SDMMC  0
#define BOARD_HAS_LCD    0

#elif CONFIG_BOARD_T_DONGLE_S3
#define BOARD_NAME       "T-Dongle-S3"
#define BOARD_LED_KIND   LED_KIND_APA102
#define BOARD_LED_GPIO   40
#define BOARD_LED_CLK_GPIO 39
#define BOARD_HAS_SDMMC  1
#define BOARD_SD_CLK     12
#define BOARD_SD_CMD     16
#define BOARD_SD_D0      14
#define BOARD_SD_D1      17
#define BOARD_SD_D2      21
#define BOARD_SD_D3      18
// 0.96" 160x80 ST7735, landscape.
#define BOARD_HAS_LCD    1
#define BOARD_LCD_MOSI   3
#define BOARD_LCD_CLK    5
#define BOARD_LCD_CS     4
#define BOARD_LCD_DC     2
#define BOARD_LCD_RST    1
#define BOARD_LCD_BL     38 // active low
#define BOARD_LCD_GAP_X  1
#define BOARD_LCD_GAP_Y  26

#elif CONFIG_BOARD_GENERIC_HEADLESS
#define BOARD_NAME       "ESP32-S3 dongle"
#define BOARD_LED_KIND   (CONFIG_EC_GENERIC_LED_GPIO >= 0 ? LED_KIND_WS2812 : LED_KIND_NONE)
#define BOARD_LED_GPIO   CONFIG_EC_GENERIC_LED_GPIO
#define BOARD_LED_CLK_GPIO (-1)
#define BOARD_HAS_SDMMC  0
#define BOARD_HAS_LCD    0

#else
#error "Pick a board in menuconfig (Embroidery Connect → Board)"
#endif
