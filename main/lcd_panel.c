#include "lcd_panel.h"

#include "board.h"

#if BOARD_HAS_LCD

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"

#include "gfx.h"

static const char *TAG = "lcd_panel";

#define LCD_HOST      SPI2_HOST
#define LCD_PCLK_HZ   (20 * 1000 * 1000)
#define BL_FREQ_HZ    5000
#define BL_MAX_DUTY   255
#define DMA_WAIT      pdMS_TO_TICKS(500)

#define CMD_SLPOUT 0x11
#define CMD_CASET  0x2A
#define CMD_RASET  0x2B
#define CMD_RAMWR  0x2C
#define CMD_MADCTL 0x36
#define MADCTL_MY  0x80
#define MADCTL_MX  0x40
#define MADCTL_MV  0x20
#define MADCTL_BGR 0x08

typedef struct {
    uint8_t cmd;
    uint8_t len;
    uint8_t data[16];
} lcd_cmd_t;

// The values of LilyGO's T-Dongle-S3 example (MIT).
static const lcd_cmd_t INIT_SEQUENCE[] = {
    {0xB1, 3, {0x05, 0x3A, 0x3A}},
    {0xB2, 3, {0x05, 0x3A, 0x3A}},
    {0xB3, 6, {0x05, 0x3A, 0x3A, 0x05, 0x3A, 0x3A}},
    {0xB4, 1, {0x03}},
    {0xC0, 3, {0x62, 0x02, 0x04}},
    {0xC1, 1, {0xC0}},
    {0xC2, 2, {0x0D, 0x00}},
    {0xC3, 2, {0x8D, 0x6A}},
    {0xC4, 2, {0x8D, 0xEE}},
    {0xC5, 1, {0x0E}},
    {0x21, 0, {0}}, // INVON
    {0x3A, 1, {0x05}},
    {0xE0, 16, {0x10, 0x0E, 0x02, 0x03, 0x0E, 0x07, 0x02, 0x07, 0x0A, 0x12, 0x27, 0x37, 0x00, 0x0D, 0x0E, 0x10}},
    {0xE1, 16, {0x10, 0x0E, 0x03, 0x03, 0x0F, 0x06, 0x02, 0x08, 0x0A, 0x13, 0x26, 0x36, 0x00, 0x0D, 0x0E, 0x10}},
    {0x13, 0, {0}}, // NORON
    {0x29, 0, {0}}, // DISPON
};

static esp_lcd_panel_io_handle_t s_io;
static SemaphoreHandle_t s_done;
static bool s_portrait;

// The panel is natively portrait, so both landscapes exchange rows and columns (MV).
static const struct {
    int rotation;
    uint8_t madctl;
} ORIENTATIONS[] = {
    {0, MADCTL_MV | MADCTL_MY},
    {90, 0},
    {180, MADCTL_MV | MADCTL_MX},
    {270, MADCTL_MX | MADCTL_MY},
};

static bool on_color_done(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *data, void *ctx)
{
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_done, &woken);
    return woken == pdTRUE;
}

static esp_err_t set_window(uint8_t cmd, int first, int last)
{
    const uint8_t range[] = {first >> 8, first & 0xFF, last >> 8, last & 0xFF};
    return esp_lcd_panel_io_tx_param(s_io, cmd, range, sizeof(range));
}

esp_err_t lcd_panel_draw_strip(int y0, int h, uint16_t *px)
{
    const int w = s_portrait ? GFX_SHORT : GFX_LONG;
    // The visible area sits in the middle of the controller's 132x162 RAM, so mirroring keeps the gaps.
    const int gap_x = s_portrait ? BOARD_LCD_GAP_Y : BOARD_LCD_GAP_X;
    const int gap_y = s_portrait ? BOARD_LCD_GAP_X : BOARD_LCD_GAP_Y;
    for (int i = 0; i < w * h; i++) {
        px[i] = __builtin_bswap16(px[i]);
    }
    ESP_RETURN_ON_ERROR(set_window(CMD_CASET, gap_x, gap_x + w - 1), TAG, "caset");
    ESP_RETURN_ON_ERROR(set_window(CMD_RASET, gap_y + y0, gap_y + y0 + h - 1), TAG, "raset");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_color(s_io, CMD_RAMWR, px, w * h * sizeof(*px)), TAG, "ramwr");
    return xSemaphoreTake(s_done, DMA_WAIT) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

void lcd_panel_backlight(uint8_t percent)
{
    percent = percent > 100 ? 100 : percent;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, BL_MAX_DUTY * percent / 100);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

static esp_err_t backlight_init(void)
{
    const ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_8_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = BL_FREQ_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_RETURN_ON_ERROR(ledc_timer_config(&timer), TAG, "backlight timer");
    const ledc_channel_config_t channel = {
        .gpio_num = BOARD_LCD_BL,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .timer_sel = LEDC_TIMER_0,
        .duty = 0,
        .flags.output_invert = 1, // the backlight is active low
    };
    return ledc_channel_config(&channel);
}

esp_err_t lcd_panel_set_rotation(int rotation)
{
    for (size_t i = 0; i < sizeof(ORIENTATIONS) / sizeof(ORIENTATIONS[0]); i++) {
        if (ORIENTATIONS[i].rotation == rotation) {
            const uint8_t madctl = ORIENTATIONS[i].madctl | MADCTL_BGR;
            ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(s_io, CMD_MADCTL, &madctl, 1), TAG, "orientation");
            s_portrait = rotation == 90 || rotation == 270;
            return ESP_OK;
        }
    }
    return ESP_ERR_INVALID_ARG;
}

static esp_err_t clear_screen(void)
{
    const size_t bytes = GFX_STRIP_PIXELS * sizeof(uint16_t);
    uint16_t *black = heap_caps_malloc(bytes, MALLOC_CAP_DMA);
    if (!black) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = ESP_OK;
    const int strip_h = GFX_STRIP_PIXELS / GFX_LONG;
    for (int y = 0; y < GFX_SHORT && err == ESP_OK; y += strip_h) {
        memset(black, 0, bytes);
        err = lcd_panel_draw_strip(y, strip_h, black);
    }
    free(black);
    return err;
}

esp_err_t lcd_panel_init(void)
{
    ESP_RETURN_ON_ERROR(backlight_init(), TAG, "backlight");

    s_done = xSemaphoreCreateBinary();
    if (!s_done) {
        return ESP_ERR_NO_MEM;
    }
    const gpio_config_t rst = {.pin_bit_mask = 1ULL << BOARD_LCD_RST, .mode = GPIO_MODE_OUTPUT};
    ESP_RETURN_ON_ERROR(gpio_config(&rst), TAG, "reset pin");

    const spi_bus_config_t bus = {
        .mosi_io_num = BOARD_LCD_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = BOARD_LCD_CLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = GFX_STRIP_PIXELS * sizeof(uint16_t),
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(LCD_HOST, &bus, SPI_DMA_CH_AUTO), TAG, "spi bus");
    const esp_lcd_panel_io_spi_config_t io = {
        .cs_gpio_num = BOARD_LCD_CS,
        .dc_gpio_num = BOARD_LCD_DC,
        .spi_mode = 0,
        .pclk_hz = LCD_PCLK_HZ,
        .trans_queue_depth = 4,
        .on_color_trans_done = on_color_done,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST, &io, &s_io), TAG, "panel io");

    gpio_set_level(BOARD_LCD_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(BOARD_LCD_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(120));

    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(s_io, CMD_SLPOUT, NULL, 0), TAG, "sleep out");
    vTaskDelay(pdMS_TO_TICKS(120));
    for (size_t i = 0; i < sizeof(INIT_SEQUENCE) / sizeof(INIT_SEQUENCE[0]); i++) {
        const lcd_cmd_t *c = &INIT_SEQUENCE[i];
        ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(s_io, c->cmd, c->len ? c->data : NULL, c->len), TAG, "init");
    }
    // Every orientation shows the same part of the panel's RAM, so clearing in one covers all.
    ESP_RETURN_ON_ERROR(lcd_panel_set_rotation(0), TAG, "orientation");
    return clear_screen();
}

#endif
