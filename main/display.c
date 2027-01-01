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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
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
#define DIM_PERCENT     10
#define HOSTLESS_US     (10 * 1000000LL)
#define CHUNK_EVERY_US  (3 * 1000000LL)
#define CHUNK_BUDGET_MS 1000
#define TRANSITION_US   280000
#define QR_VERSION      4
#define NVS_NS          "display"
#define ROTATION_KEY    "rotation"
#define SHOW_KEY        "show"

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

// Written by the httpd task, read by ours.
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static transfer_t s_transfer;
static atomic_bool s_ready;
static atomic_bool s_woken;
static atomic_int s_hold;
static atomic_int s_rotation = CONFIG_EC_DISPLAY_ROTATION;
static show_settings_t s_settings; // under s_mux
static atomic_uint s_settings_changes;

static screen_model_t s_model, s_drawn;
static uint16_t *s_strip;
static bool s_portrait;     // as the panel is set now
static uint8_t s_backlight; // percent
static int s_bar;           // pixels of the bar that says when the next page comes

static struct {
    int64_t since_us;
    bool running;
    unsigned turn;     // counts the slides, so never the same for two in a row
    int slot;          // in settings.order; -1 when no page of it can be shown
    int left;          // designs still to come this round
    int cursor;        // next one in picks
    bool featured;     // showing a design that was just sent
    char path[SHOW_PATH_BUF]; // the design on screen
    int index;         // its number in the catalog
    int position;      // and in picks, from 1; 0 when it isn't one of them
} s_show;

static struct {
    uint8_t designs[SHOW_DESIGNS_MAX]; // catalog numbers
    int count;
    uint32_t generation;
    uint32_t seed;
    bool stale;
} s_picks;

// The last QR code made, shared by the screen's task and the web page's preview.
static SemaphoreHandle_t s_qr_lock;
static char s_qr_text[96];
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

static void load_settings(void)
{
    show_settings_t stored;
    show_defaults(&s_settings, CONFIG_EC_DISPLAY_SLIDE_S, CONFIG_EC_DISPLAY_DIM_AFTER_S);
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t size = sizeof(stored);
    if (nvs_get_blob(h, SHOW_KEY, &stored, &size) == ESP_OK && size == sizeof(stored)) {
        if (show_valid(&stored)) {
            s_settings = stored;
        }
    }
    nvs_close(h);
}

void display_settings(show_settings_t *out)
{
    portENTER_CRITICAL(&s_mux);
    *out = s_settings;
    portEXIT_CRITICAL(&s_mux);
}

esp_err_t display_set_settings(const show_settings_t *settings)
{
    if (!show_valid(settings)) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(h, SHOW_KEY, settings, sizeof(*settings));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err == ESP_OK) {
        portENTER_CRITICAL(&s_mux);
        s_settings = *settings;
        portEXIT_CRITICAL(&s_mux);
        atomic_fetch_add(&s_settings_changes, 1);
    }
    return err;
}

void display_follow_folder(const char *from, const char *to)
{
    show_settings_t settings;
    display_settings(&settings);
    size_t n = strlen(from);
    if (settings.whole_drive || strncasecmp(settings.from, from, n) != 0 ||
        (settings.from[n] != 0 && settings.from[n] != '/')) {
        return;
    }
    char moved[2 * SHOW_PATH_BUF];
    snprintf(moved, sizeof(moved), "%s%s", to, settings.from + n);
    if (!show_set(&settings, "from", moved) || display_set_settings(&settings) != ESP_OK) {
        ESP_LOGW(TAG, "could not follow the designs' folder to %s", to);
    }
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

static void model_qr(screen_model_t *m, const char *text)
{
    xSemaphoreTake(s_qr_lock, portMAX_DELAY);
    if (strcmp(s_qr_text, text) != 0) {
        strlcpy(s_qr_text, text, sizeof(s_qr_text));
        s_qr_size = 0;
        esp_qrcode_config_t cfg = {
            .display_func = take_qr,
            .max_qrcode_version = QR_VERSION,
            .qrcode_ecc_level = ESP_QRCODE_ECC_LOW,
        };
        if (esp_qrcode_generate(&cfg, text) != ESP_OK) {
            ESP_LOGW(TAG, "no QR code for %s", text);
            s_qr_size = 0;
        }
    }
    m->qr_size = s_qr_size;
    if (s_qr_size > 0) {
        memcpy(m->qr, s_qr, sizeof(m->qr));
    }
    xSemaphoreGive(s_qr_lock);
}

// The setup network is open, so its name is all a phone needs.
static void model_setup_qr(screen_model_t *m)
{
    char text[sizeof(s_qr_text)] = "WIFI:S:";
    size_t n = strlen(text);
    // Cut like the access point's own name.
    char ssid[sizeof(m->ssid)];
    strlcpy(ssid, CONFIG_EC_SETUP_SSID, sizeof(ssid));
    for (const char *c = ssid; *c; c++) {
        if (strchr("\\;,\":", *c)) {
            text[n++] = '\\';
        }
        text[n++] = *c;
    }
    strlcpy(text + n, ";T:nopass;;", sizeof(text) - n);
    model_qr(m, text);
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
        model_setup_qr(m);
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

static bool path_of(int index, char path[SHOW_PATH_BUF])
{
    static catalog_entry_t entry;
    if (!catalog_get(index, &entry)) {
        return false;
    }
    strlcpy(path, entry.path, SHOW_PATH_BUF);
    return true;
}

// Finds the design on screen again among the picks and in the catalog.
static void locate_design(void)
{
    char path[SHOW_PATH_BUF];
    s_show.position = 0;
    for (int i = 0; i < s_picks.count; i++) {
        if (path_of(s_picks.designs[i], path) && strcasecmp(path, s_show.path) == 0) {
            s_show.position = i + 1;
            s_show.index = s_picks.designs[i];
            s_show.cursor = i + 1;
            return;
        }
    }
    static catalog_entry_t entry;
    s_show.index = find_design(s_show.path, &entry);
}

static void update_picks(const show_settings_t *s)
{
    uint32_t generation = catalog_generation();
    if (!s_picks.stale && generation == s_picks.generation) {
        return;
    }
    s_picks.stale = false;
    s_picks.generation = generation;
    s_picks.count = show_pick(s, catalog_listed(), path_of, s_picks.seed, s_picks.designs);
    locate_design();
}

static bool can_show(const show_settings_t *s, show_page_t page)
{
    switch (page) {
    case SHOW_DESIGN: return s_picks.count > 0;
    case SHOW_LABEL: return s->text[0] != 0;
    case SHOW_PICTURE: return catalog_picture(false) != NULL;
    default: return true;
    }
}

static void next_design(const show_settings_t *s)
{
    if (s_show.cursor >= s_picks.count) {
        s_show.cursor = 0;
        if (s->design_order == SHOW_SHUFFLED) {
            s_picks.seed++;
            s_picks.count = show_pick(s, catalog_listed(), path_of, s_picks.seed, s_picks.designs);
        }
    }
    s_show.index = s_picks.designs[s_show.cursor];
    if (!path_of(s_show.index, s_show.path)) {
        s_show.path[0] = 0;
    }
    s_show.position = ++s_show.cursor;
}

static void next_slide(const show_settings_t *s)
{
    s_show.turn++;
    if (s_show.featured) {
        s_show.featured = false;
        s_show.left = 0;
        s_show.slot = -1; // the round starts over
    }
    if (s_show.left > 0 && s_picks.count > 0) {
        s_show.left--;
        next_design(s);
        return;
    }
    s_show.left = 0;
    for (int i = 0; i < SHOW_PAGES; i++) {
        int slot = (s_show.slot + 1 + i) % SHOW_PAGES;
        show_page_t page = s->order[slot];
        if (!show_is_on(s, page) || !can_show(s, page)) {
            continue;
        }
        s_show.slot = slot;
        if (page == SHOW_DESIGN) {
            int round = show_per_round(s, s_picks.count);
            if (round == s_picks.count) {
                s_show.cursor = s_picks.count; // every round has all of them, from the first
            }
            s_show.left = round - 1;
            next_design(s);
        }
        return;
    }
    s_show.slot = -1;
}

// Not the access code when no page can be shown: hiding it may have been the point.
static show_page_t current_page(const show_settings_t *s)
{
    return s_show.featured ? SHOW_DESIGN : s_show.slot < 0 ? SHOW_STORAGE : (show_page_t)s->order[s_show.slot];
}

// Measured every 2 s, as each new number redraws the page.
static int steady_signal(int dbm)
{
    static int64_t measured_us;
    static int steady;
    int64_t now = esp_timer_get_time();
    if (dbm == 0 || steady == 0 || now - measured_us >= 2000000) {
        steady = dbm;
        measured_us = now;
    }
    return steady;
}

static void model_page(screen_model_t *m, const show_settings_t *s, show_page_t page, bool upright)
{
    switch (page) {
    case SHOW_DESIGN: // see model_design()
        break;
    case SHOW_CODE:
        m->id = SCREEN_ACCESS;
        strlcpy(m->code, http_api_access_code(), sizeof(m->code));
        break;
    case SHOW_ADDRESS: {
        m->id = SCREEN_ADDRESS;
        char url[sizeof(m->hostname) + 16];
        snprintf(url, sizeof(url), "http://%s.local", wifi_prov_hostname());
        model_qr(m, url);
        break;
    }
    case SHOW_WIFI:
        m->id = SCREEN_WIFI;
        m->signal = wifi_prov_signal(m->ssid, sizeof(m->ssid));
        break;
    case SHOW_LABEL:
        m->id = SCREEN_LABEL;
        strlcpy(m->text, s->text, sizeof(m->text));
        m->color = s->color;
        break;
    case SHOW_PICTURE:
        m->id = SCREEN_PICTURE;
        m->picture = catalog_picture(upright);
        break;
    default: {
        m->id = SCREEN_STORAGE;
        strlcpy(m->backend, storage_backend_name(), sizeof(m->backend));
        m->space_known = catalog_space(&m->total_bytes, &m->free_bytes);
        m->design_count = catalog_count();
        m->usb_host = storage_usb_host_connected();
        storage_card_t card;
        m->card_unused = storage_card_status(&card) && strcmp(card.state, "error") == 0;
        break;
    }
    }
    if (page == SHOW_CODE || page == SHOW_ADDRESS || page == SHOW_WIFI) {
        strlcpy(m->hostname, wifi_prov_hostname(), sizeof(m->hostname));
        wifi_prov_ip(m->ip, sizeof(m->ip));
    }
}

static void model_design(screen_model_t *m, const show_settings_t *s, const catalog_entry_t *entry, int position,
                         int total)
{
    m->id = SCREEN_DESIGN;
    strlcpy(m->name, base_name(entry->path), sizeof(m->name));
    m->file_size = entry->size;
    m->info = entry->info;
    m->preview = entry->preview;
    m->has_preview = entry->preview != NULL;
    m->details = s->details;
    m->position = position;
    m->position_total = position > 0 ? total : 0;
}

static void model_slideshow(screen_model_t *m, const show_settings_t *s, int64_t now, const transfer_t *transfer)
{
    static catalog_entry_t entry;
    update_picks(s);

    if (!s_show.running) {
        s_show.running = true;
        s_show.featured = false;
        s_show.left = 0;
        s_show.slot = -1;
        next_slide(s);
        s_show.since_us = now;
    } else if (now - s_show.since_us >= s->slide_s * 1000000LL) {
        next_slide(s);
        s_show.since_us = now;
    }

    if (transfer->feature) {
        portENTER_CRITICAL(&s_mux);
        s_transfer.feature = false;
        portEXIT_CRITICAL(&s_mux);
        if (s->fresh && show_is_on(s, SHOW_DESIGN) && find_design(transfer->path, &entry) >= 0) {
            strlcpy(s_show.path, transfer->path, sizeof(s_show.path));
            locate_design();
            s_show.featured = true;
            s_show.turn++;
            s_show.since_us = now;
        }
    }

    show_page_t page = current_page(s);
    if (page == SHOW_DESIGN && (s_show.index < 0 || !catalog_get(s_show.index, &entry))) {
        // It was deleted.
        next_slide(s);
        s_show.since_us = now;
        page = current_page(s);
    } else if (!s_show.featured && !can_show(s, page)) {
        next_slide(s);
        s_show.since_us = now;
        page = current_page(s);
    }
    if (page == SHOW_DESIGN && s_show.index >= 0 && catalog_get(s_show.index, &entry)) {
        model_design(m, s, &entry, s_show.position, s_picks.count);
    } else {
        model_page(m, s, page == SHOW_DESIGN ? SHOW_STORAGE : page, s_portrait);
        m->signal = steady_signal(m->signal);
    }
}

static int screen_width(void)
{
    return s_portrait ? GFX_SHORT : GFX_LONG;
}

static int screen_height(void)
{
    return s_portrait ? GFX_LONG : GFX_SHORT;
}

// How far the bar is. A page that has nothing after it gets none.
static int bar_width(const show_settings_t *s, int64_t now)
{
    int screens = 0;
    for (int page = 0; page < SHOW_PAGES; page++) {
        if (show_is_on(s, page) && can_show(s, page)) {
            screens += page == SHOW_DESIGN ? s_picks.count : 1;
        }
    }
    if (screens < 2 && !s_show.featured) {
        return 0;
    }
    int64_t width = (now - s_show.since_us) * screen_width() / (s->slide_s * 1000000LL);
    return width > screen_width() ? screen_width() : (int)width;
}

// old_model slides out to the left while new_model, a screen width behind it, slides in; NULL: only new_model.
static bool draw_frame(const screen_model_t *old_model, const screen_model_t *new_model, int ox)
{
    const int w = screen_width();
    const int height = screen_height();
    const int strip_h = GFX_STRIP_PIXELS / w;
    for (int y = 0; y < height; y += strip_h) {
        gfx_t g = {.px = s_strip, .w = w, .y0 = y, .h = strip_h, .ox = ox};
        if (old_model != NULL) {
            g.ox = ox - w;
            screens_draw(old_model, &g);
            g.ox = ox;
        }
        screens_draw(new_model, &g);
        if (old_model == NULL) {
            screens_draw_bar(&g, s_bar);
        }
        esp_err_t err = lcd_panel_draw_strip(y, strip_h, s_strip);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "draw: %s", esp_err_to_name(err));
            return false;
        }
    }
    return true;
}

// Only the row the bar is on, with what the page has there.
static void draw_bar_row(void)
{
    const int y = screen_height() - 1;
    gfx_t g = {.px = s_strip, .w = screen_width(), .y0 = y, .h = 1};
    screens_draw(&s_model, &g);
    screens_draw_bar(&g, s_bar);
    esp_err_t err = lcd_panel_draw_strip(y, 1, s_strip);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "draw: %s", esp_err_to_name(err));
    }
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

static void update_backlight(int64_t now, bool slideshow, unsigned dim_s)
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
    bool dim = dim_s > 0 && !keep_lit && now - active_us >= dim_s * 1000000LL;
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
    static show_settings_t settings;
    unsigned settings_seen = atomic_load(&s_settings_changes);
    display_settings(&settings);
    s_picks.stale = true;
    s_picks.seed = esp_random();
    uint32_t drawn_generation = 0;
    bool drawn = false;
    int rotation = 0; // as lcd_panel_init left it
    int drawn_bar = 0;
    unsigned drawn_page = 0; // the slideshow's turn; 0 = not the slideshow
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

        unsigned changes = atomic_load(&s_settings_changes);
        if (changes != settings_seen) {
            settings_seen = changes;
            display_settings(&settings);
            s_picks.stale = true;
            s_show.running = false;
            s_show.cursor = 0;
            s_show.path[0] = 0;
            display_wake();
        }

        uint32_t generation = catalog_generation();
        memset(&s_model, 0, sizeof(s_model));
        bool slideshow = !model_status(&s_model, &transfer);
        if (slideshow) {
            model_slideshow(&s_model, &settings, now, &transfer);
        } else {
            s_show.running = false;
        }

        unsigned page = slideshow ? s_show.turn : 0;
        s_bar = slideshow ? bar_width(&settings, now) : 0;
        if (!drawn || memcmp(&s_model, &s_drawn, sizeof(s_model)) != 0 ||
            ((s_model.id == SCREEN_DESIGN || s_model.id == SCREEN_PICTURE) && generation != drawn_generation)) {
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
        } else if (s_bar != drawn_bar) {
            draw_bar_row();
        }
        drawn_bar = s_bar;
        drawn_page = page;
        update_backlight(now, slideshow, settings.dim_s);
        continue_scan(now, transfer.phase != TRANSFER_RECEIVING && transfer.phase != TRANSFER_SAVING);

        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(TICK_MS));
    }
}

esp_err_t display_preview(const show_settings_t *settings, show_page_t page, const char *design, int position,
                          int total, bool upright, display_strip_fn strip, void *ctx)
{
    screen_model_t *m = calloc(1, sizeof(*m));
    catalog_entry_t *entry = malloc(sizeof(*entry));
    uint16_t *px = malloc(GFX_STRIP_PIXELS * sizeof(*px));
    esp_err_t err = m && entry && px && s_qr_lock ? ESP_OK : ESP_ERR_NO_MEM;
    if (err == ESP_OK && page == SHOW_DESIGN) {
        if (find_design(design, entry) >= 0) {
            model_design(m, settings, entry, position, total);
        } else {
            err = ESP_ERR_NOT_FOUND;
        }
    } else if (err == ESP_OK) {
        model_page(m, settings, page, upright);
    }
    const int w = upright ? GFX_SHORT : GFX_LONG, height = upright ? GFX_LONG : GFX_SHORT;
    const int strip_h = GFX_STRIP_PIXELS / w;
    for (int y = 0; err == ESP_OK && y < height; y += strip_h) {
        gfx_t g = {.px = px, .w = w, .y0 = y, .h = strip_h};
        screens_draw(m, &g);
        err = strip(ctx, px, GFX_STRIP_PIXELS * sizeof(*px));
    }
    free(px);
    free(entry);
    free(m);
    return err;
}

void display_init(void)
{
    load_rotation();
    load_settings();
    s_qr_lock = xSemaphoreCreateMutex();
    if (!s_qr_lock) {
        ESP_LOGE(TAG, "no screen: out of memory");
        return;
    }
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
void display_settings(show_settings_t *out) { show_defaults(out, 5, 300); }
esp_err_t display_set_settings(const show_settings_t *settings) { (void)settings; return ESP_ERR_NOT_SUPPORTED; }
void display_follow_folder(const char *from, const char *to) { (void)from; (void)to; }
esp_err_t display_preview(const show_settings_t *settings, show_page_t page, const char *design, int position,
                          int total, bool upright, display_strip_fn strip, void *ctx)
{
    (void)settings; (void)page; (void)design; (void)position; (void)total; (void)upright; (void)strip; (void)ctx;
    return ESP_ERR_NOT_SUPPORTED;
}
void display_transfer_begin(const char *path, size_t total) { (void)path; (void)total; }
void display_transfer_progress(size_t received) { (void)received; }
void display_transfer_saving(void) {}
void display_transfer_end(bool ok) { (void)ok; }
void display_transfer_cancel(void) {}

#endif
