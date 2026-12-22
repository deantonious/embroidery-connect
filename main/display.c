/*
 * Picks what the screen shows. Every tick it builds a model from the firmware's state and redraws
 * only when that model changed.
 */
#include "display.h"

#include "board.h"

#if BOARD_HAS_LCD

#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "qrcode.h"

#include "catalog.h"
#include "gfx.h"
#include "http_api.h"
#include "lcd_panel.h"
#include "screens.h"
#include "storage.h"
#include "wifi_prov.h"

static const char *TAG = "display";

#define TICK_MS         100
// Also runs catalog_refresh (directory walk, FatFs, the design renderer).
#define TASK_STACK      6144
#define TASK_PRIORITY   2
#define RESULT_US       (3 * 1000000LL)
#define SLIDE_US        (CONFIG_EC_DISPLAY_SLIDE_S * 1000000LL)
#define DIM_AFTER_US    (CONFIG_EC_DISPLAY_DIM_AFTER_S * 1000000LL)
#define DIM_PERCENT     10
#define HOSTLESS_US     (10 * 1000000LL)
#define CHUNK_EVERY_US  (3 * 1000000LL)
#define CHUNK_BUDGET_MS 1000
#define DESIGN_SLIDES   3
#define TRANSITION_US   280000
#define QR_VERSION      4
#define NVS_NS          "display"
#define ROTATION_KEY    "rotation"

_Static_assert(17 + 4 * QR_VERSION == SCREEN_QR_MAX, "QR buffer size");

typedef enum {
    TRANSFER_NONE,
    TRANSFER_RECEIVING,
    TRANSFER_SAVING,
    TRANSFER_SAVED,
    TRANSFER_FAILED,
} transfer_phase_t;

typedef struct {
    transfer_phase_t phase;
    char path[96];
    size_t total, received;
    int64_t result_until_us;
    bool feature; // show the sent design next
} transfer_t;

typedef enum {
    SLIDE_ACCESS,
    SLIDE_STORAGE,
    SLIDE_DESIGN, // and the DESIGN_SLIDES - 1 steps after it
    SLIDE_FEATURE = SLIDE_DESIGN + DESIGN_SLIDES,
} slide_t;

// Written by the httpd task, read by ours.
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static transfer_t s_transfer;
static atomic_bool s_ready;
static atomic_bool s_woken;
static atomic_int s_hold;
static atomic_int s_rotation = CONFIG_EC_DISPLAY_ROTATION;

static screen_model_t s_model, s_drawn;
static uint16_t *s_strip;
static bool s_portrait;     // as the panel is set now
static uint8_t s_backlight; // percent

static struct {
    int step;
    int64_t since_us;
    bool running;
    int cursor; // next design
    int design; // the one on screen
    char featured[96];
} s_show;

static uint8_t s_qr[sizeof(s_model.qr)];
static uint8_t s_qr_size;

void display_ready(void)
{
    atomic_store(&s_ready, true);
}

void display_set_hold(display_hold_t hold)
{
    atomic_store(&s_hold, hold);
}

void display_wake(void)
{
    atomic_store(&s_woken, true);
}

static bool rotation_is_valid(int degrees)
{
    return degrees == 0 || degrees == 90 || degrees == 180 || degrees == 270;
}

static void load_rotation(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    uint16_t degrees;
    if (nvs_get_u16(h, ROTATION_KEY, &degrees) == ESP_OK && rotation_is_valid(degrees)) {
        atomic_store(&s_rotation, degrees);
    }
    nvs_close(h);
}

bool display_present(void)
{
    return true;
}

int display_rotation(void)
{
    return atomic_load(&s_rotation);
}

esp_err_t display_set_rotation(int degrees)
{
    if (!rotation_is_valid(degrees)) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_u16(h, ROTATION_KEY, degrees);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err == ESP_OK) {
        atomic_store(&s_rotation, degrees);
    }
    return err;
}

void display_transfer_begin(const char *path, size_t total)
{
    portENTER_CRITICAL(&s_mux);
    s_transfer = (transfer_t){.phase = TRANSFER_RECEIVING, .total = total};
    strlcpy(s_transfer.path, path, sizeof(s_transfer.path));
    portEXIT_CRITICAL(&s_mux);
    display_wake();
}

void display_transfer_progress(size_t received)
{
    portENTER_CRITICAL(&s_mux);
    s_transfer.received = received;
    portEXIT_CRITICAL(&s_mux);
}

void display_transfer_saving(void)
{
    portENTER_CRITICAL(&s_mux);
    s_transfer.phase = TRANSFER_SAVING;
    portEXIT_CRITICAL(&s_mux);
}

void display_transfer_end(bool ok)
{
    int64_t until = esp_timer_get_time() + RESULT_US;
    portENTER_CRITICAL(&s_mux);
    s_transfer.phase = ok ? TRANSFER_SAVED : TRANSFER_FAILED;
    s_transfer.result_until_us = until;
    s_transfer.feature = ok;
    portEXIT_CRITICAL(&s_mux);
    display_wake();
}

void display_transfer_cancel(void)
{
    portENTER_CRITICAL(&s_mux);
    s_transfer.phase = TRANSFER_NONE;
    portEXIT_CRITICAL(&s_mux);
}

static const char *base_name(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static void take_qr(esp_qrcode_handle_t qr)
{
    int size = esp_qrcode_get_size(qr);
    if (size > SCREEN_QR_MAX) {
        return;
    }
    memset(s_qr, 0, sizeof(s_qr));
    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            if (esp_qrcode_get_module(qr, x, y)) {
                s_qr[y * sizeof(s_model.qr[0]) + x / 8] |= 0x80 >> (x % 8);
            }
        }
    }
    s_qr_size = size;
}

// The setup network is open, so its name is all a phone needs.
static void make_qr(void)
{
    static bool done;
    if (done) {
        return;
    }
    done = true;
    char text[96] = "WIFI:S:";
    size_t n = strlen(text);
    // Cut like the access point's own name.
    char ssid[sizeof(s_model.ssid)];
    strlcpy(ssid, CONFIG_EC_SETUP_SSID, sizeof(ssid));
    for (const char *c = ssid; *c; c++) {
        if (strchr("\\;,\":", *c)) {
            text[n++] = '\\';
        }
        text[n++] = *c;
    }
    strlcpy(text + n, ";T:nopass;;", sizeof(text) - n);
    esp_qrcode_config_t cfg = {
        .display_func = take_qr,
        .max_qrcode_version = QR_VERSION,
        .qrcode_ecc_level = ESP_QRCODE_ECC_LOW,
    };
    if (esp_qrcode_generate(&cfg, text) != ESP_OK) {
        ESP_LOGW(TAG, "no QR code for the setup network");
        s_qr_size = 0;
    }
}

static bool model_transfer(screen_model_t *m, const transfer_t *t)
{
    switch (t->phase) {
    case TRANSFER_RECEIVING:
        m->id = SCREEN_RECEIVING;
        m->progress = t->total ? (uint8_t)((uint64_t)t->received * 100 / t->total) : 0;
        break;
    case TRANSFER_SAVING:
        m->id = SCREEN_SAVING;
        break;
    case TRANSFER_SAVED:
    case TRANSFER_FAILED:
        if (esp_timer_get_time() >= t->result_until_us) {
            return false;
        }
        m->id = t->phase == TRANSFER_SAVED ? SCREEN_SAVED : SCREEN_FAILED;
        break;
    default:
        return false;
    }
    strlcpy(m->name, base_name(t->path), sizeof(m->name));
    return true;
}

// Everything except the slideshow, in the status light's order. False when the slideshow is on.
static bool model_status(screen_model_t *m, const transfer_t *transfer)
{
    if (!atomic_load(&s_ready)) {
        m->id = SCREEN_BOOT;
        return true;
    }
    if (!storage_ok()) {
        m->id = SCREEN_STORAGE_ERROR;
        storage_card_t card;
        if (storage_card_status(&card) && strcmp(card.state, "unreadable") == 0) {
            strlcpy(m->card_fs, card.fs, sizeof(m->card_fs));
        }
        return true;
    }
    int hold = atomic_load(&s_hold);
    if (hold != DISPLAY_HOLD_NONE) {
        m->id = hold == DISPLAY_HOLD_ARMED ? SCREEN_FORGETTING : SCREEN_HOLD;
        return true;
    }
    if (model_transfer(m, transfer)) {
        return true;
    }
    net_state_t net = wifi_prov_state();
    if (net == NET_ONLINE && http_api_pairing_open()) {
        m->id = SCREEN_PAIRING;
        strlcpy(m->code, http_api_access_code(), sizeof(m->code));
        m->seconds_left = http_api_pairing_seconds_left();
        return true;
    }
    if (net == NET_SETUP_AP) {
        m->id = SCREEN_SETUP;
        strlcpy(m->code, http_api_access_code(), sizeof(m->code));
        strlcpy(m->ssid, CONFIG_EC_SETUP_SSID, sizeof(m->ssid));
        make_qr();
        m->qr_size = s_qr_size;
        memcpy(m->qr, s_qr, sizeof(m->qr));
        return true;
    }
    if (net == NET_CONNECTING) {
        const char *error = wifi_prov_last_error();
        m->id = error ? SCREEN_WIFI_FAILED : SCREEN_CONNECTING;
        if (error) {
            strlcpy(m->message, error, sizeof(m->message));
        }
        return true;
    }
    return false;
}

static int find_design(const char *path, catalog_entry_t *entry)
{
    int listed = catalog_listed();
    for (int i = 0; i < listed; i++) {
        if (catalog_get(i, entry) && strcasecmp(entry->path, path) == 0) {
            return i;
        }
    }
    return -1;
}

static void next_slide(int listed)
{
    int step = s_show.step == SLIDE_FEATURE ? SLIDE_ACCESS : s_show.step + 1;
    // With fewer than three designs a round shows each of them once.
    int designs = listed < DESIGN_SLIDES ? listed : DESIGN_SLIDES;
    if (step >= SLIDE_DESIGN + designs) {
        step = SLIDE_ACCESS;
    }
    if (step >= SLIDE_DESIGN) {
        s_show.design = s_show.cursor % listed;
        s_show.cursor = s_show.design + 1;
    }
    s_show.step = step;
}

static void model_slideshow(screen_model_t *m, int64_t now, transfer_t *transfer)
{
    static catalog_entry_t entry;
    int listed = catalog_listed();

    if (!s_show.running) {
        s_show.running = true;
        s_show.step = SLIDE_ACCESS;
        s_show.since_us = now;
    } else if (now - s_show.since_us >= SLIDE_US) {
        next_slide(listed);
        s_show.since_us = now;
    }

    if (transfer->feature) {
        portENTER_CRITICAL(&s_mux);
        s_transfer.feature = false;
        portEXIT_CRITICAL(&s_mux);
        if (find_design(transfer->path, &entry) >= 0) {
            strlcpy(s_show.featured, transfer->path, sizeof(s_show.featured));
            s_show.step = SLIDE_FEATURE;
            s_show.since_us = now;
        }
    }

    bool design = false;
    int index = 0;
    if (s_show.step == SLIDE_FEATURE) {
        index = find_design(s_show.featured, &entry);
        design = index >= 0;
        if (design) {
            s_show.design = index;
            s_show.cursor = index + 1;
        }
    } else if (s_show.step >= SLIDE_DESIGN && listed > 0) {
        index = s_show.design % listed;
        design = catalog_get(index, &entry);
    }

    if (design) {
        m->id = SCREEN_DESIGN;
        strlcpy(m->name, base_name(entry.path), sizeof(m->name));
        m->file_size = entry.size;
        m->info = entry.info;
        m->preview = entry.preview;
        m->has_preview = entry.preview != NULL;
        m->position = index + 1;
        m->position_total = listed;
    } else if (s_show.step == SLIDE_STORAGE) {
        m->id = SCREEN_STORAGE;
        strlcpy(m->backend, storage_backend_name(), sizeof(m->backend));
        m->space_known = catalog_space(&m->total_bytes, &m->free_bytes);
        m->design_count = catalog_count();
        m->usb_host = storage_usb_host_connected();
        storage_card_t card;
        m->card_unused = storage_card_status(&card) && strcmp(card.state, "error") == 0;
    } else {
        m->id = SCREEN_ACCESS;
        strlcpy(m->code, http_api_access_code(), sizeof(m->code));
        strlcpy(m->hostname, wifi_prov_hostname(), sizeof(m->hostname));
        wifi_prov_ip(m->ip, sizeof(m->ip));
    }
}

static int screen_width(void)
{
    return s_portrait ? GFX_SHORT : GFX_LONG;
}

// old_model slides out to the left while new_model, a screen width behind it, slides in; NULL: only new_model.
static bool draw_frame(const screen_model_t *old_model, const screen_model_t *new_model, int ox)
{
    const int w = screen_width();
    const int height = s_portrait ? GFX_LONG : GFX_SHORT;
    const int strip_h = GFX_STRIP_PIXELS / w;
    for (int y = 0; y < height; y += strip_h) {
        gfx_t g = {.px = s_strip, .w = w, .y0 = y, .h = strip_h, .ox = ox};
        if (old_model != NULL) {
            g.ox = ox - w;
            screens_draw(old_model, &g);
            g.ox = ox;
        }
        screens_draw(new_model, &g);
        esp_err_t err = lcd_panel_draw_strip(y, strip_h, s_strip);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "draw: %s", esp_err_to_name(err));
            return false;
        }
    }
    return true;
}

// Timed rather than counted in frames, so that an upload slowing us down only drops frames.
// Each strip waits for its transfer, which lets other tasks run.
static void slide_to_next_page(void)
{
    int64_t start = esp_timer_get_time();
    for (;;) {
        float left = 1 - (float)(esp_timer_get_time() - start) / TRANSITION_US;
        if (left <= 0) {
            break;
        }
        // Ease out.
        if (!draw_frame(&s_drawn, &s_model, (int)lroundf(screen_width() * left * left * left))) {
            return;
        }
    }
    draw_frame(NULL, &s_model, 0);
}

static void update_backlight(int64_t now, bool slideshow)
{
    static int64_t active_us;
    static int last_kind = -1;
    static bool last_host;

    int kind = slideshow ? SCREEN_ACCESS : (int)s_model.id;
    bool host = atomic_load(&s_ready) && storage_usb_host_connected();
    if (atomic_exchange(&s_woken, false) || kind != last_kind || host != last_host) {
        active_us = now;
    }
    last_kind = kind;
    last_host = host;

    bool keep_lit = s_model.id == SCREEN_SETUP || s_model.id == SCREEN_PAIRING;
    bool dim = DIM_AFTER_US > 0 && !keep_lit && now - active_us >= DIM_AFTER_US;
    uint8_t want = dim ? DIM_PERCENT : 100;
    if (want != s_backlight) {
        s_backlight = want;
        lcd_panel_backlight(want);
    }
}

// Renders what the boot scan left over, but only while no machine would notice the drive missing.
static void continue_scan(int64_t now, bool idle)
{
    static int64_t host_seen_us, chunk_us;
    if (!atomic_load(&s_ready) || storage_usb_host_connected()) {
        host_seen_us = now;
        return;
    }
    if (!idle || !catalog_pending() || !storage_ok() || now - host_seen_us < HOSTLESS_US ||
        now - chunk_us < CHUNK_EVERY_US) {
        return;
    }
    if (storage_begin_local(false) == ESP_OK) {
        catalog_refresh(CHUNK_BUDGET_MS, NULL);
        storage_end_local(false);
    }
    chunk_us = esp_timer_get_time();
}

// True after turning the panel: it is dark then and everything has to be drawn again.
static bool apply_rotation(int degrees)
{
    // Dark until the new frame is there; the old one would show sheared.
    s_backlight = 0;
    lcd_panel_backlight(0);
    esp_err_t err = lcd_panel_set_rotation(degrees);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "rotation: %s", esp_err_to_name(err));
        return false;
    }
    s_portrait = degrees == 90 || degrees == 270;
    display_wake();
    return true;
}

static void display_task(void *arg)
{
    uint32_t drawn_generation = 0;
    bool drawn = false;
    int rotation = 0; // as lcd_panel_init left it
    int drawn_page = 0; // slideshow step + 1; 0 = not the slideshow
    TickType_t last_wake = xTaskGetTickCount();

    for (;;) {
        int64_t now = esp_timer_get_time();
        portENTER_CRITICAL(&s_mux);
        transfer_t transfer = s_transfer;
        portEXIT_CRITICAL(&s_mux);

        int wanted = display_rotation();
        if (wanted != rotation && apply_rotation(wanted)) {
            rotation = wanted;
            drawn = false;
            drawn_page = 0; // no sliding from a picture of the other orientation
        }

        uint32_t generation = catalog_generation();
        memset(&s_model, 0, sizeof(s_model));
        bool slideshow = !model_status(&s_model, &transfer);
        if (slideshow) {
            model_slideshow(&s_model, now, &transfer);
        } else {
            s_show.running = false;
        }

        int page = slideshow ? s_show.step + 1 : 0;
        if (!drawn || memcmp(&s_model, &s_drawn, sizeof(s_model)) != 0 ||
            (s_model.id == SCREEN_DESIGN && generation != drawn_generation)) {
            if (page != 0 && drawn_page != 0 && page != drawn_page) {
                slide_to_next_page();
                // Don't run the ticks the animation took in a burst.
                last_wake = xTaskGetTickCount();
            } else {
                draw_frame(NULL, &s_model, 0);
            }
            // memcpy, so that the padding stays equal for the memcmp.
            memcpy(&s_drawn, &s_model, sizeof(s_drawn));
            drawn_generation = generation;
            drawn = true;
        }
        drawn_page = page;
        update_backlight(now, slideshow);
        continue_scan(now, transfer.phase != TRANSFER_RECEIVING && transfer.phase != TRANSFER_SAVING);

        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(TICK_MS));
    }
}

void display_init(void)
{
    load_rotation();
    esp_err_t err = lcd_panel_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "no screen: %s", esp_err_to_name(err));
        return;
    }
    s_strip = heap_caps_malloc(GFX_STRIP_PIXELS * sizeof(*s_strip), MALLOC_CAP_DMA);
    if (!s_strip || xTaskCreate(display_task, "display", TASK_STACK, NULL, TASK_PRIORITY, NULL) != pdPASS) {
        ESP_LOGE(TAG, "no screen: out of memory");
    }
}

#else

void display_init(void) {}
void display_ready(void) {}
void display_set_hold(display_hold_t hold) { (void)hold; }
void display_wake(void) {}
bool display_present(void) { return false; }
int display_rotation(void) { return 0; }
esp_err_t display_set_rotation(int degrees) { (void)degrees; return ESP_ERR_NOT_SUPPORTED; }
void display_transfer_begin(const char *path, size_t total) { (void)path; (void)total; }
void display_transfer_progress(size_t received) { (void)received; }
void display_transfer_saving(void) {}
void display_transfer_end(bool ok) { (void)ok; }
void display_transfer_cancel(void) {}

#endif
