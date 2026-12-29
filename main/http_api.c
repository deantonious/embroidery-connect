#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_rom_crc.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs.h"
#include "sdkconfig.h"

#include "board.h"
#include "catalog.h"
#include "dev_routes.h"
#include "device_info.h"
#include "display.h"
#include "http_api.h"
#include "replace_guard.h"
#include "replace_recover.h"
#include "status_led.h"
#include "storage.h"
#include "wifi_prov.h"

#define CODE_LEN          8
#define MACHINE_MAX       32
#define PAIRING_OPEN_US   (120LL * 1000000LL)
#define PAIRING_LINGER_US (2LL * 1000000LL)
#define REL_MAX           95
#define MAX_COMPONENTS    4
#define PATH_BUF          160
#define QUERY_BUF         320
#define MOVE_QUERY_BUF    640 // two paths, each byte of which may arrive as %XX
#define DISPLAY_BODY_MAX  1024
#define MAX_UPLOAD        8388608u
#define SPARE_BYTES       (16u * 1024u)
#define DRAIN_CHUNK       512
// Whole flash pages and SD blocks: what a streamed upload is received in and a download is sent in.
#define STREAM_CHUNK      (16u * 1024u)
#define SEND_CHUNK        (8u * 1024u)
#define MIN_CHUNK         4096u
// Without PSRAM the heap is also Wi-Fi's; buffering is only worth it for modest files.
#define RAM_BUFFER_MAX    (96u * 1024u)
#define RAM_BUFFER_MARGIN (64u * 1024u)
#define VERIFY_CHUNK      4096
#define MAX_STALLS        20
#define GUESSERS          8
#define GUESS_LIMIT       10
#define GUESS_LOCKOUT_US  (60LL * 1000000LL)
#define PREVIEW_BUDGET_MS 1500
#define MAX_LIST          500
#define MAX_FOLDER_LIST   200
#define INCOMING_MAX      60 // leaves room for a file name within REL_MAX
#define MAX_DEPTH         3
#define LIST_CAP_LIMIT    (160u * 1024u)
#define TEMP_FILE         STORAGE_MOUNT "/" REPLACE_TEMP_NAME
#define OLD_FILE          STORAGE_MOUNT "/" REPLACE_OLD_NAME

extern const uint8_t index_gz_start[] asm("_binary_index_html_gz_start");
extern const uint8_t index_gz_end[] asm("_binary_index_html_gz_end");

static const char *TAG = "http_api";

static char s_code[CODE_LEN + 1];
static char s_machine[MACHINE_MAX + 1]; // the page knows what the id stands for
static char s_incoming[INCOMING_MAX + 1]; // where uploads that name no folder go; "" for the top level
static bool s_temp_checked;
static atomic_llong s_pairing_end_us;
static char s_page_etag[11]; // quoted CRC32 of the compressed page

// An address that sent wrong codes. Only the server task uses these.
typedef struct {
    uint8_t addr[16]; // IPv4 as ::ffff:a.b.c.d
    int wrong;        // in a row
    int64_t locked_until_us;
    int64_t used_us;  // 0: the entry is free
} guesser_t;

static guesser_t s_guessers[GUESSERS];

typedef struct {
    size_t received;
    bool socket_dead;
} upload_ctx_t;

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
    int count;
    bool truncated;
    bool oom;
} listing_t;

static void generate_code(void)
{
    for (int i = 0; i < CODE_LEN; i++) {
        uint32_t v;
        // Reject the top sliver of the range so every digit is equally likely.
        do {
            v = esp_random();
        } while (v >= 4294967290u);
        s_code[i] = '0' + (v % 10);
    }
    s_code[CODE_LEN] = 0;
}

static bool code_is_well_formed(const char *s)
{
    if (strlen(s) != CODE_LEN) {
        return false;
    }
    for (int i = 0; i < CODE_LEN; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
    }
    return true;
}

static void load_or_create_code(void)
{
    nvs_handle_t h;
    if (nvs_open("http", NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "NVS unavailable, access code will not survive a reboot");
        generate_code();
        return;
    }
    size_t size = sizeof(s_code);
    if (nvs_get_str(h, "code", s_code, &size) == ESP_OK && code_is_well_formed(s_code)) {
        nvs_close(h);
        return;
    }
    generate_code();
    if (nvs_set_str(h, "code", s_code) != ESP_OK || nvs_commit(h) != ESP_OK) {
        ESP_LOGW(TAG, "could not store the access code");
    }
    nvs_close(h);
}

// Empty (not set) or an id of a-z, 0-9 and -, which is also safe to put into JSON as it is.
static bool machine_is_valid(const char *s)
{
    size_t len = strlen(s);
    return len <= MACHINE_MAX && strspn(s, "abcdefghijklmnopqrstuvwxyz0123456789-") == len;
}

static void load_machine(void)
{
    nvs_handle_t h;
    if (nvs_open("http", NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t size = sizeof(s_machine);
    if (nvs_get_str(h, "machine", s_machine, &size) != ESP_OK || !machine_is_valid(s_machine)) {
        s_machine[0] = 0;
    }
    nvs_close(h);
}

// Stores a setting and, only if that worked, the copy in use.
static esp_err_t save_setting(const char *key, const char *value, char *kept, size_t cap)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open("http", NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(h, key, value);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err == ESP_OK) {
        strlcpy(kept, value, cap);
    }
    return err;
}

const char *http_api_access_code(void)
{
    return s_code;
}

void http_api_open_pairing(void)
{
    atomic_store(&s_pairing_end_us, esp_timer_get_time() + PAIRING_OPEN_US);
}

bool http_api_pairing_open(void)
{
    return esp_timer_get_time() < atomic_load(&s_pairing_end_us);
}

int http_api_pairing_seconds_left(void)
{
    long long left = atomic_load(&s_pairing_end_us) - esp_timer_get_time();
    return left > 0 ? (int)((left + 999999) / 1000000) : 0;
}

// The client has the code now, so stop showing it soon instead of waiting out the window.
static void close_pairing_soon(void)
{
    long long limit = esp_timer_get_time() + PAIRING_LINGER_US;
    long long end = atomic_load(&s_pairing_end_us);
    while (end > limit && !atomic_compare_exchange_weak(&s_pairing_end_us, &end, limit)) {
    }
}

static bool peer_address(httpd_req_t *req, uint8_t addr[16])
{
    struct sockaddr_storage peer;
    socklen_t len = sizeof(peer);
    if (getpeername(httpd_req_to_sockfd(req), (struct sockaddr *)&peer, &len) != 0) {
        return false;
    }
    // The server's socket is IPv6 where the build has it, with IPv4 callers mapped into it.
#if CONFIG_LWIP_IPV6
    if (peer.ss_family == AF_INET6) {
        memcpy(addr, &((struct sockaddr_in6 *)&peer)->sin6_addr, 16);
        return true;
    }
#endif
    if (peer.ss_family != AF_INET) {
        return false;
    }
    memset(addr, 0, 10);
    addr[10] = addr[11] = 0xFF;
    memcpy(addr + 12, &((struct sockaddr_in *)&peer)->sin_addr, 4);
    return true;
}

// The entry of the address the request came from. With add, one is made for it in the place of the
// address heard from least recently; without, NULL when it has none.
static guesser_t *guesser(httpd_req_t *req, bool add)
{
    uint8_t addr[16];
    if (!peer_address(req, addr)) {
        return NULL;
    }
    guesser_t *oldest = &s_guessers[0];
    for (int i = 0; i < GUESSERS; i++) {
        guesser_t *g = &s_guessers[i];
        if (g->used_us && memcmp(g->addr, addr, sizeof(addr)) == 0) {
            g->used_us = esp_timer_get_time();
            return g;
        }
        if (g->used_us < oldest->used_us) {
            oldest = g;
        }
    }
    if (!add) {
        return NULL;
    }
    *oldest = (guesser_t){.used_us = esp_timer_get_time()};
    memcpy(oldest->addr, addr, sizeof(addr));
    return oldest;
}

// Seconds until the caller's codes are looked at again; 0 when they are now.
static int lockout_seconds_left(httpd_req_t *req)
{
    guesser_t *g = guesser(req, false);
    long long left = g ? g->locked_until_us - esp_timer_get_time() : 0;
    return left > 0 ? (int)((left + 999999) / 1000000) : 0;
}

static bool authorized(httpd_req_t *req)
{
    size_t n = httpd_req_get_hdr_value_len(req, "X-Access-Code");
    // A request without a code is not a guess.
    if (n == 0 || lockout_seconds_left(req) > 0) {
        return false;
    }
    char given[CODE_LEN + 1];
    uint8_t diff = 1;
    if (n == CODE_LEN && httpd_req_get_hdr_value_str(req, "X-Access-Code", given, sizeof(given)) == ESP_OK) {
        diff = 0;
        for (int i = 0; i < CODE_LEN; i++) {
            diff |= (uint8_t)(given[i] ^ s_code[i]);
        }
    }
    guesser_t *g = guesser(req, diff != 0);
    if (diff != 0) {
        if (g && ++g->wrong >= GUESS_LIMIT) {
            g->wrong = 0;
            g->locked_until_us = esp_timer_get_time() + GUESS_LOCKOUT_US;
            ESP_LOGW(TAG, "too many wrong codes from one address, ignoring it for a while");
        }
        return false;
    }
    if (g) {
        g->wrong = 0;
    }
    close_pairing_soon();
    return true;
}

static const char *status_line(int code)
{
    switch (code) {
    case 201: return "201 Created";
    case 400: return "400 Bad Request";
    case 408: return "408 Request Timeout";
    case 409: return "409 Conflict";
    case 503: return "503 Service Unavailable";
    case 507: return "507 Insufficient Storage";
    default:  return "500 Internal Server Error";
    }
}

static const char *code_message(int code)
{
    switch (code) {
    case 400: return "upload incomplete";
    case 408: return "upload timed out";
    case 409: return "file exists";
    case 503: return storage_ok() ? "drive busy" : "storage error";
    case 507: return "not enough free space";
    default:  return "storage error";
    }
}

// httpd_resp_set_hdr keeps the pointer, not a copy, and the server handles one request at a time,
// so a single buffer outlives the response it is attached to.
static char s_origin[128];

static void add_cors(httpd_req_t *req)
{
    if (httpd_req_get_hdr_value_str(req, "Origin", s_origin, sizeof(s_origin)) != ESP_OK) {
        strcpy(s_origin, "*");
    }
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", s_origin);
    httpd_resp_set_hdr(req, "Vary", "Origin");
}

static esp_err_t send_json(httpd_req_t *req, const char *status, const char *body)
{
    add_cors(req);
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t send_error(httpd_req_t *req, const char *status, const char *msg)
{
    char body[96];
    snprintf(body, sizeof(body), "{\"error\":\"%s\"}", msg);
    return send_json(req, status, body);
}

// Returning ESP_FAIL makes the server close the socket, which is what we want when part of the
// request body is still unread.
static esp_err_t reject_and_close(httpd_req_t *req, const char *status, const char *msg)
{
    send_error(req, status, msg);
    return ESP_FAIL;
}

// The answer to a request that authorized() turned down.
static esp_err_t reject_unauthorized(httpd_req_t *req)
{
    int wait = lockout_seconds_left(req);
    if (wait == 0) {
        return reject_and_close(req, "401 Unauthorized", "access code required");
    }
    char seconds[8]; // in use until the response is sent
    snprintf(seconds, sizeof(seconds), "%d", wait);
    httpd_resp_set_hdr(req, "Retry-After", seconds);
    // Without this a page on another origin can't read the header.
    httpd_resp_set_hdr(req, "Access-Control-Expose-Headers", "Retry-After");
    return reject_and_close(req, "429 Too Many Requests", "too many wrong codes, wait a minute");
}

static esp_err_t send_no_content(httpd_req_t *req)
{
    add_cors(req);
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t preflight_handler(httpd_req_t *req)
{
    add_cors(req);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, DELETE, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "X-Access-Code, Content-Type");
    httpd_resp_set_hdr(req, "Access-Control-Max-Age", "600");
    char pna[8];
    // Chrome asks permission to reach a private address from a page served elsewhere.
    if (httpd_req_get_hdr_value_str(req, "Access-Control-Request-Private-Network", pna, sizeof(pna)) == ESP_OK &&
        strcasecmp(pna, "true") == 0) {
        httpd_resp_set_hdr(req, "Access-Control-Allow-Private-Network", "true");
    }
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t drive_take(bool will_change)
{
    esp_err_t err = storage_begin_local(will_change);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "storage_begin_local failed: %s", esp_err_to_name(err));
    }
    return err;
}

// Previews are read while the drive is still ours, so the machine loses it only once per change.
static void drive_give(bool changed, const char *changed_path)
{
    if (changed) {
        catalog_refresh(PREVIEW_BUDGET_MS, changed_path);
    }
    storage_end_local(changed);
}

static esp_err_t send_drive_unavailable(httpd_req_t *req)
{
    return send_error(req, "503 Service Unavailable", storage_ok() ? "drive busy" : "storage error");
}

// Finishes a replace that was cut off. False when that failed: nothing may be deleted then, as
// two names may still share one file's data.
static bool recover_pending(void)
{
    replace_result_t result = replace_guard_recover();
    if (result == REPLACE_RECOVERED) {
        storage_mark_changed();
    }
    return result != REPLACE_FAILED;
}

static bool drop_stale_temp(void)
{
    if (!recover_pending()) {
        return false;
    }
    if (!s_temp_checked) {
        s_temp_checked = true;
        if (unlink(TEMP_FILE) == 0) {
            ESP_LOGW(TAG, "removed stale upload temp file");
        }
    }
    return true;
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool url_decode(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; in[i]; i++) {
        char c = in[i];
        if (c == '%') {
            int hi = hex_val(in[i + 1]);
            int lo = hi < 0 ? -1 : hex_val(in[i + 2]);
            if (hi < 0 || lo < 0) {
                return false;
            }
            c = (char)(hi * 16 + lo);
            i += 2;
            if (c == 0) {
                return false;
            }
        }
        if (o + 1 >= cap) {
            return false;
        }
        out[o++] = c;
    }
    out[o] = 0;
    return true;
}

static bool utf8_valid(const char *s, size_t n)
{
    const uint8_t *p = (const uint8_t *)s;
    size_t i = 0;
    while (i < n) {
        uint8_t c = p[i];
        size_t extra;
        uint32_t cp;
        uint32_t min;
        if (c < 0x80) { i++; continue; }
        else if ((c & 0xE0) == 0xC0) { extra = 1; cp = c & 0x1F; min = 0x80; }
        else if ((c & 0xF0) == 0xE0) { extra = 2; cp = c & 0x0F; min = 0x800; }
        else if ((c & 0xF8) == 0xF0) { extra = 3; cp = c & 0x07; min = 0x10000; }
        else return false;
        if (i + extra >= n) {
            return false;
        }
        for (size_t k = 1; k <= extra; k++) {
            if ((p[i + k] & 0xC0) != 0x80) {
                return false;
            }
            cp = (cp << 6) | (p[i + k] & 0x3F);
        }
        if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            return false;
        }
        i += extra + 1;
    }
    return true;
}

// A design path must end in a name with an extension; a folder path needn't.
static bool rel_path_is_valid(const char *p, bool need_ext)
{
    // The info file is the device's own: shown on the drive, but never listed, replaced or deleted here.
    if (device_info_is_path(p)) {
        return false;
    }
    size_t n = strlen(p);
    if (n < 1 || n > REL_MAX || !utf8_valid(p, n)) {
        return false;
    }
    int components = 0;
    const char *start = p;
    for (const char *c = p;; c++) {
        unsigned char ch = (unsigned char)*c;
        if (ch == '/' || ch == 0) {
            size_t cl = (size_t)(c - start);
            // A leading dot also rules out "." and ".."; dot-files are hidden from listings anyway.
            if (cl == 0 || start[0] == '.' || start[cl - 1] == '.' || start[cl - 1] == ' ') {
                return false;
            }
            if (++components > MAX_COMPONENTS) {
                return false;
            }
            if (ch == 0) {
                return !need_ext || memchr(start, '.', cl) != NULL;
            }
            start = c + 1;
            continue;
        }
        if (ch < 0x20 || ch == 0x7F || strchr("\\:*?\"<>|", ch)) {
            return false;
        }
    }
}

static bool path_is_valid(const char *p)
{
    return rel_path_is_valid(p, true);
}

static int count_components(const char *p)
{
    int n = 1;
    for (; *p; p++) {
        n += *p == '/';
    }
    return n;
}

// A folder a design can still go into.
static bool folder_is_valid(const char *p)
{
    return rel_path_is_valid(p, false) && count_components(p) < MAX_COMPONENTS;
}

static bool incoming_is_valid(const char *p)
{
    return !p[0] || (strlen(p) <= INCOMING_MAX && folder_is_valid(p));
}

static void load_incoming(void)
{
    nvs_handle_t h;
    if (nvs_open("http", NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t size = sizeof(s_incoming);
    if (nvs_get_str(h, "incoming", s_incoming, &size) != ESP_OK || !incoming_is_valid(s_incoming)) {
        s_incoming[0] = 0;
    }
    nvs_close(h);
}

static bool query_flag(const char *query, const char *key)
{
    char val[8];
    return httpd_query_key_value(query, key, val, sizeof(val)) == ESP_OK && strcmp(val, "1") == 0;
}

static bool parse_query(httpd_req_t *req, char *rel, size_t rel_cap, bool *replace, bool *exact)
{
    size_t qlen = httpd_req_get_url_query_len(req);
    if (qlen == 0 || qlen >= QUERY_BUF) {
        return false;
    }
    char query[QUERY_BUF];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        return false;
    }
    char enc[QUERY_BUF];
    if (httpd_query_key_value(query, "path", enc, sizeof(enc)) != ESP_OK) {
        return false;
    }
    if (!url_decode(enc, rel, rel_cap) || !path_is_valid(rel)) {
        return false;
    }
    if (replace) {
        *replace = query_flag(query, "replace");
    }
    if (exact) {
        *exact = query_flag(query, "exact");
    }
    return true;
}

static void drain_body(httpd_req_t *req, size_t already)
{
    char sink[DRAIN_CHUNK];
    int stalls = 0;
    size_t got = already;
    while (got < req->content_len) {
        size_t want = req->content_len - got;
        int r = httpd_req_recv(req, sink, want < sizeof(sink) ? want : sizeof(sink));
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++stalls <= MAX_STALLS) {
            continue;
        }
        if (r <= 0) {
            return;
        }
        stalls = 0;
        got += (size_t)r;
    }
}

static bool make_parents(char *full)
{
    for (char *c = full + strlen(STORAGE_MOUNT) + 1; *c; c++) {
        if (*c != '/') {
            continue;
        }
        *c = 0;
        int rc = mkdir(full, 0775);
        int err = errno;
        struct stat st;
        bool ok = rc == 0 || (err == EEXIST && stat(full, &st) == 0 && S_ISDIR(st.st_mode));
        *c = '/';
        if (!ok) {
            return false;
        }
    }
    return true;
}

// A buffer of want bytes, or of MIN_CHUNK when memory is short.
static uint8_t *alloc_chunk(size_t want, size_t *size)
{
    uint8_t *buf = malloc(want);
    *size = want;
    if (!buf) {
        buf = malloc(MIN_CHUNK);
        *size = MIN_CHUNK;
    }
    return buf;
}

// read() may return less than asked for without being at the end.
static size_t read_full(int fd, uint8_t *buf, size_t len)
{
    size_t got = 0;
    while (got < len) {
        ssize_t n = read(fd, buf + got, len - got);
        if (n <= 0) {
            break;
        }
        got += (size_t)n;
    }
    return got;
}

// Returns 201, or the status code for the failure.
static int write_full(int fd, const uint8_t *data, size_t len)
{
    while (len > 0) {
        errno = 0;
        ssize_t n = write(fd, data, len);
        if (n <= 0) {
            // FatFs reports a full volume as a write that comes up short, with no error.
            return errno == 0 || errno == ENOSPC ? 507 : 500;
        }
        data += n;
        len -= (size_t)n;
    }
    return 201;
}

static bool verify_file(const char *path, const uint8_t *expect, size_t len)
{
    uint8_t *chunk = malloc(VERIFY_CHUNK);
    int fd = chunk ? open(path, O_RDONLY) : -1;
    if (fd < 0) {
        free(chunk);
        return false;
    }
    size_t pos = 0;
    bool ok = true;
    while (ok && pos < len) {
        size_t want = len - pos < VERIFY_CHUNK ? len - pos : VERIFY_CHUNK;
        ok = read_full(fd, chunk, want) == want && memcmp(chunk, expect + pos, want) == 0;
        pos += want;
    }
    ok = ok && read(fd, chunk, 1) == 0;
    close(fd);
    free(chunk);
    return ok;
}

// Receives the body in whole chunks, so that each write covers whole flash pages or SD blocks.
static int stream_body(httpd_req_t *req, int fd, size_t len, upload_ctx_t *ctx)
{
    size_t cap;
    uint8_t *buf = alloc_chunk(STREAM_CHUNK, &cap);
    if (!buf) {
        return 500;
    }
    int code = 201, stalls = 0;
    size_t held = 0;
    while (code == 201 && ctx->received < len) {
        size_t left = len - ctx->received;
        int r = httpd_req_recv(req, (char *)buf + held, left < cap - held ? left : cap - held);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++stalls > MAX_STALLS) {
                ctx->socket_dead = true;
                code = 408;
            }
            continue;
        }
        if (r <= 0) {
            ctx->socket_dead = true;
            code = 400;
            break;
        }
        stalls = 0;
        ctx->received += (size_t)r;
        held += (size_t)r;
        display_transfer_progress(ctx->received);
        if (held == cap || ctx->received == len) {
            code = write_full(fd, buf, held);
            held = 0;
        }
    }
    free(buf);
    return code;
}

// ram != NULL: the whole body is already in memory and is written then read back to check.
// ram == NULL: the body is streamed from the socket straight into the file.
static int store_upload(httpd_req_t *req, const char *rel, bool replace, size_t len, const uint8_t *ram,
                        upload_ctx_t *ctx)
{
    if (!drop_stale_temp()) {
        return 500;
    }

    char full[PATH_BUF];
    snprintf(full, sizeof(full), "%s/%s", STORAGE_MOUNT, rel);

    struct stat st;
    bool exists = stat(full, &st) == 0;
    if (exists && (S_ISDIR(st.st_mode) || !replace)) {
        return 409;
    }

    uint64_t total = 0, avail = 0;
    if (storage_space(&total, &avail) != ESP_OK) {
        return 500;
    }
    if (avail < (uint64_t)len + SPARE_BYTES) {
        return 507;
    }
    if (!make_parents(full)) {
        return 500;
    }

    int fd = open(TEMP_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
        return 500;
    }

    int code = ram ? write_full(fd, ram, len) : stream_body(req, fd, len, ctx);

    if (code == 201 && fsync(fd) != 0) {
        code = errno == ENOSPC ? 507 : 500;
    }
    if (close(fd) != 0 && code == 201) {
        code = 500;
    }
    // The new copy has to be in flash before the old one is touched.
    if (code == 201 && storage_flush() != ESP_OK) {
        code = 500;
    }
    // FAT rename can't overwrite, so the old copy is set aside rather than deleted until the
    // new one is in place: a power cut at any step leaves at least one complete design.
    bool set_aside = false, noted = false;
    if (code == 201 && exists) {
        noted = replace_guard_begin(rel, NULL);
        remove(OLD_FILE);
        set_aside = rename(full, OLD_FILE) == 0;
        if (!set_aside) {
            code = 500;
        }
    }
    if (code == 201 && rename(TEMP_FILE, full) != 0) {
        code = 500;
    }
    bool placed = code == 201;
    // The read-back must compare with what is in flash, not with what is still waiting to go there.
    if (placed && storage_flush() != ESP_OK) {
        code = 500;
    }
    if (placed && code == 201) {
        bool good;
        if (ram) {
            good = verify_file(full, ram, len);
        } else {
            good = stat(full, &st) == 0 && (size_t)st.st_size == len;
        }
        if (!good) {
            ESP_LOGE(TAG, "readback of %s does not match", rel);
            code = 500;
        }
    }
    if (code != 201 && placed) {
        remove(full);
    }
    if (set_aside) {
        if (code == 201) {
            remove(OLD_FILE);
        } else {
            rename(OLD_FILE, full);
        }
    }
    // The design itself is safe by now if code is 201; the rest is only the clean-up.
    bool flushed = storage_flush() == ESP_OK;
    if (!flushed) {
        ESP_LOGW(TAG, "could not flush after storing %s", rel);
    }
    bool settled = true;
    if (noted) {
        // After a failure a rename may have stopped halfway, which recovery sorts out.
        if (code == 201 && flushed) {
            replace_guard_done();
        } else {
            settled = recover_pending();
        }
    }
    if (code != 201 && settled) {
        remove(TEMP_FILE);
        if (storage_flush() != ESP_OK) {
            ESP_LOGW(TAG, "could not flush after storing %s", rel);
        }
    }
    return code;
}

// Room for a whole file, or NULL when it has to go through in pieces.
static uint8_t *alloc_whole(size_t len)
{
    uint8_t *ram = heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
    if (!ram && len <= RAM_BUFFER_MAX &&
        heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) >= len + RAM_BUFFER_MARGIN) {
        ram = heap_caps_malloc(len, MALLOC_CAP_8BIT);
    }
    return ram;
}

// Returns 0 when the whole body is in *out, else the status code for the failure.
static int receive_body(httpd_req_t *req, size_t len, uint8_t **out, upload_ctx_t *ctx)
{
    uint8_t *ram = alloc_whole(len);
    if (!ram) {
        *out = NULL;
        return 0;
    }
    int stalls = 0;
    while (ctx->received < len) {
        int r = httpd_req_recv(req, (char *)ram + ctx->received, len - ctx->received);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++stalls > MAX_STALLS) {
                ctx->socket_dead = true;
                free(ram);
                return 408;
            }
            continue;
        }
        if (r <= 0) {
            ctx->socket_dead = true;
            free(ram);
            return 400;
        }
        stalls = 0;
        ctx->received += (size_t)r;
        display_transfer_progress(ctx->received);
    }
    *out = ram;
    return 0;
}

static esp_err_t upload_handler(httpd_req_t *req)
{
    if (!authorized(req)) {
        return reject_unauthorized(req);
    }

    size_t len = req->content_len;
    char rel[REL_MAX + 1];
    bool replace = false, exact = false;
    if (!parse_query(req, rel, sizeof(rel), &replace, &exact)) {
        if (len > 0 && len <= MAX_UPLOAD) {
            drain_body(req, 0);
            return send_error(req, "400 Bad Request", "invalid path");
        }
        return reject_and_close(req, "400 Bad Request", "invalid path");
    }
    if (len == 0) {
        return reject_and_close(req, "411 Length Required", "content length required");
    }
    if (len > MAX_UPLOAD) {
        return reject_and_close(req, "413 Payload Too Large", "file too large");
    }
    // A sender that names no folder gets the incoming one, unless it says the path is meant as it is.
    if (!exact && s_incoming[0] && !strchr(rel, '/')) {
        char joined[REL_MAX + 1];
        if (snprintf(joined, sizeof(joined), "%s/%s", s_incoming, rel) >= (int)sizeof(joined)) {
            drain_body(req, 0);
            return send_error(req, "400 Bad Request", "file name too long for the incoming folder");
        }
        strcpy(rel, joined);
    }

    if (!storage_ok()) {
        return reject_and_close(req, "503 Service Unavailable", "storage error");
    }

    upload_ctx_t ctx = {0};
    uint8_t *ram = NULL;
    status_led_set_receiving(true);
    display_transfer_begin(rel, len);
    int code = receive_body(req, len, &ram, &ctx);
    if (code == 0) {
        if (ram) {
            display_transfer_saving();
        }
        if (drive_take(true) == ESP_OK) {
            code = store_upload(req, rel, replace, len, ram, &ctx);
            // The preview renderer needs the memory.
            free(ram);
            drive_give(code == 201, rel);
        } else {
            free(ram);
            code = 503;
        }
    }
    status_led_set_receiving(false);
    if (code == 409) {
        display_transfer_cancel();
    } else {
        display_transfer_end(code == 201);
    }

    if (code == 201) {
        status_led_flash_result(true);
        char body[REL_MAX + 48];
        snprintf(body, sizeof(body), "{\"path\":\"%s\",\"size\":%u}", rel, (unsigned)len);
        ESP_LOGI(TAG, "stored %s (%u bytes)", rel, (unsigned)len);
        return send_json(req, "201 Created", body);
    }

    ESP_LOGW(TAG, "upload of %s failed with %d", rel, code);
    if (!ctx.socket_dead) {
        drain_body(req, ctx.received);
    }
    send_error(req, status_line(code), code_message(code));
    if (code != 409) {
        status_led_flash_result(false);
    }
    return ctx.socket_dead ? ESP_FAIL : ESP_OK;
}

static esp_err_t delete_handler(httpd_req_t *req)
{
    if (!authorized(req)) {
        return reject_unauthorized(req);
    }
    char rel[REL_MAX + 1];
    if (!parse_query(req, rel, sizeof(rel), NULL, NULL)) {
        return send_error(req, "400 Bad Request", "invalid path");
    }

    if (drive_take(true) != ESP_OK) {
        return send_drive_unavailable(req);
    }
    char full[PATH_BUF];
    snprintf(full, sizeof(full), "%s/%s", STORAGE_MOUNT, rel);
    struct stat st;
    int result;
    if (!recover_pending()) {
        result = 500;
    } else if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) {
        result = 404;
    } else if (unlink(full) != 0 || storage_flush() != ESP_OK) {
        result = 500;
    } else {
        result = 204;
    }
    // A failed flush still leaves the drive changed.
    drive_give(result == 204 || result == 500, NULL);
    if (result != 404) {
        status_led_flash_result(result == 204);
    }

    if (result == 404) {
        return send_error(req, "404 Not Found", "no such file");
    }
    if (result == 500) {
        return send_error(req, "500 Internal Server Error", "storage error");
    }
    return send_no_content(req);
}

static void set_download_headers(httpd_req_t *req)
{
    add_cors(req);
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
}

// Reading only, so the drive goes straight back to the machine without a USB reconnect. A file
// that fits in memory is read first, so a slow receiver doesn't keep the drive from the machine.
static esp_err_t download_handler(httpd_req_t *req)
{
    if (!authorized(req)) {
        return reject_unauthorized(req);
    }
    char rel[REL_MAX + 1];
    if (!parse_query(req, rel, sizeof(rel), NULL, NULL)) {
        return send_error(req, "400 Bad Request", "invalid path");
    }
    if (drive_take(false) != ESP_OK) {
        return send_drive_unavailable(req);
    }
    char full[PATH_BUF];
    snprintf(full, sizeof(full), "%s/%s", STORAGE_MOUNT, rel);
    int fd = open(full, O_RDONLY);
    if (fd < 0) {
        drive_give(false, NULL);
        return send_error(req, "404 Not Found", "no such file");
    }
    struct stat st;
    size_t len = fstat(fd, &st) == 0 ? (size_t)st.st_size : SIZE_MAX;
    uint8_t *whole = len > 0 && len != SIZE_MAX ? alloc_whole(len) : NULL;
    if (whole || len == 0) {
        bool complete = len == 0 || read_full(fd, whole, len) == len;
        close(fd);
        drive_give(false, NULL);
        esp_err_t sent;
        if (complete) {
            set_download_headers(req);
            sent = httpd_resp_send(req, len ? (const char *)whole : "", len);
        } else {
            sent = send_error(req, "500 Internal Server Error", "storage error");
        }
        free(whole);
        return sent;
    }
    size_t cap;
    uint8_t *buf = alloc_chunk(SEND_CHUNK, &cap);
    if (!buf) {
        close(fd);
        drive_give(false, NULL);
        return send_error(req, "500 Internal Server Error", "out of memory");
    }
    set_download_headers(req);
    esp_err_t err = ESP_OK;
    ssize_t n;
    while ((n = read(fd, buf, cap)) > 0) {
        if ((err = httpd_resp_send_chunk(req, (char *)buf, n)) != ESP_OK) {
            break;
        }
    }
    // A read error must not end the response properly, or a cut-off file would look complete.
    if (n < 0) {
        err = ESP_FAIL;
    }
    close(fd);
    free(buf);
    drive_give(false, NULL);
    if (err == ESP_OK) {
        err = httpd_resp_send_chunk(req, NULL, 0);
    }
    return err;
}

static bool list_reserve(listing_t *l, size_t extra)
{
    if (l->oom) {
        return false;
    }
    if (l->len + extra + 1 <= l->cap) {
        return true;
    }
    size_t cap = l->cap ? l->cap : 2048;
    while (cap < l->len + extra + 1) {
        cap *= 2;
    }
    if (cap > LIST_CAP_LIMIT) {
        l->oom = true;
        return false;
    }
    char *p = realloc(l->buf, cap);
    if (!p) {
        l->oom = true;
        return false;
    }
    l->buf = p;
    l->cap = cap;
    return true;
}

static void list_append(listing_t *l, const char *s)
{
    size_t n = strlen(s);
    if (list_reserve(l, n)) {
        memcpy(l->buf + l->len, s, n + 1);
        l->len += n;
    }
}

static void list_append_escaped(listing_t *l, const char *s)
{
    if (!list_reserve(l, strlen(s) * 6)) {
        return;
    }
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            l->buf[l->len++] = '\\';
            l->buf[l->len++] = (char)c;
        } else if (c < 0x20) {
            l->len += (size_t)sprintf(l->buf + l->len, "\\u%04x", c);
        } else {
            l->buf[l->len++] = (char)c;
        }
    }
    l->buf[l->len] = 0;
}

static void list_walk(listing_t *l, listing_t *folders, char *path, int depth)
{
    DIR *d = opendir(path);
    if (!d) {
        return;
    }
    size_t base = strlen(path);
    struct dirent *e;
    // Carries on when the files are full, as there may still be folders to find.
    while (!l->oom && !folders->oom && (l->count < MAX_LIST || folders->count < MAX_FOLDER_LIST) &&
           (e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.' || (depth == 0 && device_info_is_path(e->d_name))) {
            continue;
        }
        size_t n = strlen(e->d_name);
        if (base + 1 + n >= PATH_BUF) {
            continue;
        }
        path[base] = '/';
        memcpy(path + base + 1, e->d_name, n + 1);
        if (e->d_type == DT_DIR) {
            if (depth < MAX_DEPTH && strcasecmp(e->d_name, "System Volume Information") != 0) {
                if (folders->count >= MAX_FOLDER_LIST) {
                    folders->truncated = true;
                } else {
                    list_append(folders, folders->count++ ? ",\"" : "\"");
                    list_append_escaped(folders, path + strlen(STORAGE_MOUNT) + 1);
                    list_append(folders, "\"");
                }
                list_walk(l, folders, path, depth + 1);
            }
        } else if (l->count < MAX_LIST) {
            struct stat st;
            if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
                char size[40];
                snprintf(size, sizeof(size), "\",\"size\":%" PRIu32 "}", (uint32_t)st.st_size);
                if (l->count > 0) {
                    list_append(l, ",");
                }
                list_append(l, "{\"path\":\"");
                list_append_escaped(l, path + strlen(STORAGE_MOUNT) + 1);
                list_append(l, size);
                l->count++;
            }
        }
        path[base] = 0;
    }
    if (l->count >= MAX_LIST) {
        l->truncated = true;
    }
    closedir(d);
}

static esp_err_t files_handler(httpd_req_t *req)
{
    if (!authorized(req)) {
        return reject_unauthorized(req);
    }
    if (drive_take(false) != ESP_OK) {
        return send_drive_unavailable(req);
    }

    drop_stale_temp();
    listing_t l = {0}, folders = {0};
    uint64_t total = 0, avail = 0;
    bool ok = storage_space(&total, &avail) == ESP_OK;
    if (ok) {
        char head[96];
        snprintf(head, sizeof(head), "{\"total\":%" PRIu64 ",\"free\":%" PRIu64 ",\"files\":[", total, avail);
        list_append(&l, head);
        char path[PATH_BUF];
        snprintf(path, sizeof(path), "%s", STORAGE_MOUNT);
        list_walk(&l, &folders, path, 0);
        list_append(&l, l.truncated || folders.truncated ? "],\"truncated\":true" : "],\"truncated\":false");
        list_append(&l, ",\"folders\":[");
        if (folders.buf) {
            list_append(&l, folders.buf);
        }
        list_append(&l, "],\"incoming\":\"");
        list_append_escaped(&l, s_incoming);
        list_append(&l, "\"}");
    }
    drive_give(false, NULL);

    esp_err_t err;
    if (!ok || l.oom || folders.oom) {
        err = send_error(req, "500 Internal Server Error", "could not list files");
    } else {
        err = send_json(req, "200 OK", l.buf);
    }
    free(l.buf);
    free(folders.buf);
    return err;
}

// Answers {"<key>":"<value>"}.
static esp_err_t send_string(httpd_req_t *req, const char *status, const char *key, const char *value)
{
    listing_t body = {0};
    list_append(&body, "{\"");
    list_append(&body, key);
    list_append(&body, "\":\"");
    list_append_escaped(&body, value);
    list_append(&body, "\"}");
    esp_err_t err = body.oom ? send_error(req, "500 Internal Server Error", "out of memory")
                             : send_json(req, status, body.buf);
    free(body.buf);
    return err;
}

// Finds how far below `path` the deepest entry sits and how long its path is past `path`,
// so a folder is only moved where everything inside it stays within the path limits.
static void measure_tree(char *path, size_t base, int depth, int *max_depth, size_t *max_len)
{
    DIR *d = opendir(path);
    if (!d) {
        return;
    }
    size_t here = strlen(path);
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
            continue;
        }
        size_t n = strlen(e->d_name);
        if (here + 1 + n >= PATH_BUF) {
            *max_len = REL_MAX + 1;
            continue;
        }
        path[here] = '/';
        memcpy(path + here + 1, e->d_name, n + 1);
        if (depth + 1 > *max_depth) {
            *max_depth = depth + 1;
        }
        if (strlen(path) - base > *max_len) {
            *max_len = strlen(path) - base;
        }
        if (e->d_type == DT_DIR && depth + 1 <= MAX_COMPONENTS) {
            measure_tree(path, base, depth + 1, max_depth, max_len);
        }
        path[here] = 0;
    }
    closedir(d);
}

static bool query_path(const char *query, const char *key, char *out, size_t cap)
{
    char enc[QUERY_BUF];
    return httpd_query_key_value(query, key, enc, sizeof(enc)) == ESP_OK && url_decode(enc, out, cap) &&
           rel_path_is_valid(out, false);
}

// Kept out of move_handler's frame, so the query buffers are off the stack while it works.
static __attribute__((noinline)) bool parse_move_query(httpd_req_t *req, char *from, char *to, size_t cap,
                                                       bool *replace)
{
    size_t qlen = httpd_req_get_url_query_len(req);
    if (qlen == 0 || qlen >= MOVE_QUERY_BUF) {
        return false;
    }
    char query[MOVE_QUERY_BUF];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        !query_path(query, "from", from, cap) || !query_path(query, "to", to, cap)) {
        return false;
    }
    *replace = query_flag(query, "replace");
    return true;
}

// Moves the file src over the existing file dst. Returns false with both designs where they were.
static bool move_over_file(const char *src, const char *dst)
{
    if (!drop_stale_temp()) {
        return false;
    }
    // FAT rename can't overwrite, so the target is set aside rather than deleted until the
    // move is safely in flash: a power cut at any step leaves both designs complete.
    bool noted = replace_guard_begin(dst + strlen(STORAGE_MOUNT) + 1, src + strlen(STORAGE_MOUNT) + 1);
    remove(OLD_FILE);
    if (rename(dst, OLD_FILE) != 0) {
        if (noted) {
            recover_pending();
        }
        return false;
    }
    bool placed = rename(src, dst) == 0;
    bool good = placed && storage_flush() == ESP_OK;
    if (!good) {
        // The target can only go back once its name is free again.
        if ((!placed || rename(dst, src) == 0) && rename(OLD_FILE, dst) != 0) {
            ESP_LOGE(TAG, "could not restore %s", dst);
        }
    } else {
        remove(OLD_FILE);
    }
    // The outcome is settled by now; this is only the clean-up.
    bool flushed = storage_flush() == ESP_OK;
    if (!flushed) {
        ESP_LOGW(TAG, "could not flush after moving to %s", dst);
    }
    if (noted) {
        if (good && flushed) {
            replace_guard_done();
        } else {
            recover_pending();
        }
    }
    return good;
}

// Keeps the incoming folder on the folder it named when that one, or one above it, is moved.
static void follow_incoming(const char *from, const char *to)
{
    size_t n = strlen(from);
    if (strncasecmp(s_incoming, from, n) != 0 || (s_incoming[n] != 0 && s_incoming[n] != '/')) {
        return;
    }
    char moved[REL_MAX + INCOMING_MAX + 1];
    snprintf(moved, sizeof(moved), "%s%s", to, s_incoming + n);
    if (save_setting("incoming", incoming_is_valid(moved) ? moved : "", s_incoming, sizeof(s_incoming)) != ESP_OK) {
        ESP_LOGW(TAG, "could not save the moved incoming folder");
    }
}

// POST /api/move?from=<path>&to=<path>[&replace=1]: moves or renames a design or a folder. FAT
// renames in place, so the data is never copied: the item is either at its old path or its new
// one. Folders missing from `to` are made. An existing `to` is only overwritten with replace=1,
// and only when both it and `from` are files.
static esp_err_t move_handler(httpd_req_t *req)
{
    if (!authorized(req)) {
        return reject_unauthorized(req);
    }
    char from[REL_MAX + 1], to[REL_MAX + 1];
    bool replace = false;
    if (!parse_move_query(req, from, to, sizeof(from), &replace)) {
        return send_error(req, "400 Bad Request", "invalid path");
    }
    drain_body(req, 0);
    size_t from_len = strlen(from);
    if (strncasecmp(to, from, from_len) == 0 && to[from_len] == '/') {
        return send_error(req, "400 Bad Request", "cannot move a folder into itself");
    }
    // FAT ignores case, so "Heart.pes" to "heart.pes" is a rename of the same entry.
    bool same_entry = strcasecmp(from, to) == 0;

    if (drive_take(true) != ESP_OK) {
        return send_drive_unavailable(req);
    }
    char src[PATH_BUF], dst[PATH_BUF];
    snprintf(src, sizeof(src), "%s/%s", STORAGE_MOUNT, from);
    snprintf(dst, sizeof(dst), "%s/%s", STORAGE_MOUNT, to);
    struct stat src_st = {0}, dst_st;
    bool over_file = false;
    int result = 200;
    const char *msg = "storage error";
    if (!recover_pending()) {
        result = 500;
    } else if (stat(src, &src_st) != 0 || !(S_ISREG(src_st.st_mode) || S_ISDIR(src_st.st_mode))) {
        result = 404;
        msg = "no such file or folder";
    } else if (S_ISREG(src_st.st_mode) && !path_is_valid(to)) {
        result = 400;
        msg = "invalid path";
    } else if (!same_entry && stat(dst, &dst_st) == 0) {
        over_file = replace && S_ISREG(src_st.st_mode) && S_ISREG(dst_st.st_mode);
        if (!over_file) {
            result = 409;
            msg = "already exists";
        }
    } else if (S_ISDIR(src_st.st_mode)) {
        int depth = 0;
        size_t len = 0;
        measure_tree(src, strlen(src), 0, &depth, &len);
        if (count_components(to) + depth > MAX_COMPONENTS || strlen(to) + len > REL_MAX) {
            result = 400;
            msg = "too many folders deep";
        }
    }
    bool changed = false;
    if (result == 200 && strcmp(from, to) != 0) {
        // Even a failed move may have made folders.
        changed = true;
        bool moved = over_file ? move_over_file(src, dst) : make_parents(dst) && rename(src, dst) == 0;
        if (!moved) {
            ESP_LOGE(TAG, "move failed: errno %d", errno);
            result = 500;
        }
        if (!over_file && storage_flush() != ESP_OK) {
            result = 500;
        }
    }
    drive_give(changed, S_ISREG(src_st.st_mode) ? to : NULL);
    if (result == 200 || result == 500) {
        status_led_flash_result(result == 200);
    }
    if (result != 200) {
        return send_error(req, result == 404 ? "404 Not Found" : status_line(result), msg);
    }
    if (S_ISDIR(src_st.st_mode)) {
        follow_incoming(from, to);
        display_follow_folder(from, to);
    }
    return send_string(req, "200 OK", "path", to);
}

static bool parse_folder_query(httpd_req_t *req, char *rel)
{
    char query[QUERY_BUF];
    return httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
           query_path(query, "path", rel, REL_MAX + 1) && folder_is_valid(rel);
}

// POST /api/folder?path=<path>: makes an empty folder, and any folders missing above it.
static esp_err_t folder_create_handler(httpd_req_t *req)
{
    if (!authorized(req)) {
        return reject_unauthorized(req);
    }
    char rel[REL_MAX + 1];
    if (!parse_folder_query(req, rel)) {
        return send_error(req, "400 Bad Request", "invalid path");
    }
    drain_body(req, 0);
    if (drive_take(true) != ESP_OK) {
        return send_drive_unavailable(req);
    }
    char full[PATH_BUF];
    snprintf(full, sizeof(full), "%s/%s", STORAGE_MOUNT, rel);
    struct stat st;
    int result = 409;
    if (stat(full, &st) != 0) {
        bool made = make_parents(full) && mkdir(full, 0775) == 0;
        // Flushed even after a failure, which may have left some of the folders made.
        result = storage_flush() == ESP_OK && made ? 201 : 500;
    }
    drive_give(result != 409, NULL);
    if (result == 409) {
        return send_error(req, "409 Conflict", "already exists");
    }
    status_led_flash_result(result == 201);
    if (result != 201) {
        return send_error(req, "500 Internal Server Error", "storage error");
    }
    return send_string(req, "201 Created", "path", rel);
}

static bool folder_is_empty(const char *full)
{
    DIR *d = opendir(full);
    if (!d) {
        return false;
    }
    struct dirent *e;
    bool empty = true;
    while (empty && (e = readdir(d)) != NULL) {
        empty = strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0;
    }
    closedir(d);
    return empty;
}

// Counts the files anywhere inside `path`, leaving out what /api/files doesn't list either: hidden
// files and everything in hidden folders. Returns -1 when something in there can't be read or can't
// be reached.
static int count_files(char *path, int depth)
{
    DIR *d = depth <= MAX_COMPONENTS ? opendir(path) : NULL;
    if (!d) {
        return -1;
    }
    size_t here = strlen(path);
    struct dirent *e;
    int count = 0;
    while (count >= 0 && (e = readdir(d)) != NULL) {
        size_t n = strlen(e->d_name);
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
            continue;
        }
        if (here + 1 + n >= PATH_BUF) {
            count = -1;
        } else if (e->d_type == DT_DIR && e->d_name[0] != '.') {
            path[here] = '/';
            memcpy(path + here + 1, e->d_name, n + 1);
            int inside = count_files(path, depth + 1);
            count = inside < 0 ? -1 : count + inside;
            path[here] = 0;
        } else if (e->d_name[0] != '.') {
            count++;
        }
    }
    closedir(d);
    return count;
}

// Deletes a folder and everything in it. Stops at the first thing that can't be deleted.
static bool remove_tree(char *path)
{
    DIR *d = opendir(path);
    if (!d) {
        return false;
    }
    size_t here = strlen(path);
    struct dirent *e;
    bool ok = true;
    while (ok && (e = readdir(d)) != NULL) {
        size_t n = strlen(e->d_name);
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
            continue;
        }
        if (here + 1 + n >= PATH_BUF) {
            ok = false;
            break;
        }
        path[here] = '/';
        memcpy(path + here + 1, e->d_name, n + 1);
        ok = e->d_type == DT_DIR ? remove_tree(path) : unlink(path) == 0;
        path[here] = 0;
    }
    closedir(d);
    return ok && rmdir(path) == 0;
}

// Reads "files=<count>" into *files, or -1 when it isn't there. Returns false if it is no number.
static __attribute__((noinline)) bool parse_expected_files(httpd_req_t *req, int *files)
{
    char query[QUERY_BUF], val[8];
    *files = -1;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        return false;
    }
    esp_err_t err = httpd_query_key_value(query, "files", val, sizeof(val));
    if (err == ESP_ERR_NOT_FOUND) {
        return true;
    }
    if (err != ESP_OK || !val[0] || strspn(val, "0123456789") != strlen(val)) {
        return false;
    }
    *files = atoi(val);
    return true;
}

// DELETE /api/folder?path=<path>[&files=<count>]: removes an empty folder. With files=, also one
// that has things in it, but only if it holds exactly that many files: the caller says what the
// user agreed to lose, so nothing goes that was added since or that the list didn't show.
static esp_err_t folder_delete_handler(httpd_req_t *req)
{
    if (!authorized(req)) {
        return reject_unauthorized(req);
    }
    char rel[REL_MAX + 1];
    int expected;
    if (!parse_folder_query(req, rel)) {
        return send_error(req, "400 Bad Request", "invalid path");
    }
    if (!parse_expected_files(req, &expected)) {
        return send_error(req, "400 Bad Request", "invalid files count");
    }
    if (drive_take(true) != ESP_OK) {
        return send_drive_unavailable(req);
    }
    char full[PATH_BUF];
    snprintf(full, sizeof(full), "%s/%s", STORAGE_MOUNT, rel);
    struct stat st;
    int result;
    const char *conflict = "folder is not empty";
    // rmdir here is FatFs's unlink, which would delete a file too.
    if (!recover_pending()) {
        result = 500;
    } else if (stat(full, &st) != 0 || !S_ISDIR(st.st_mode)) {
        result = 404;
    } else if (expected < 0 && !folder_is_empty(full)) {
        result = 409;
    } else if (expected >= 0 && count_files(full, count_components(rel)) != expected) {
        result = 409;
        conflict = "folder holds other files than expected";
    } else {
        bool removed = expected < 0 ? rmdir(full) == 0 : remove_tree(full);
        // Flushed even after a failure, which may have deleted some of the files.
        result = storage_flush() == ESP_OK && removed ? 204 : 500;
    }
    bool changed = result == 204 || result == 500;
    drive_give(changed, NULL);
    if (changed) {
        status_led_flash_result(result == 204);
    }
    if (result == 404) {
        return send_error(req, "404 Not Found", "no such folder");
    }
    if (result == 409) {
        return send_error(req, "409 Conflict", conflict);
    }
    if (result == 500) {
        return send_error(req, "500 Internal Server Error", "storage error");
    }
    return send_no_content(req);
}

// POST /api/incoming?folder=<path>: where uploads that name no folder go. Empty clears it.
static esp_err_t incoming_handler(httpd_req_t *req)
{
    if (!authorized(req)) {
        return reject_unauthorized(req);
    }
    char query[QUERY_BUF], enc[QUERY_BUF], folder[REL_MAX + 1];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "folder", enc, sizeof(enc)) != ESP_OK ||
        !url_decode(enc, folder, sizeof(folder)) || !incoming_is_valid(folder)) {
        return send_error(req, "400 Bad Request", "invalid folder");
    }
    drain_body(req, 0);
    if (save_setting("incoming", folder, s_incoming, sizeof(s_incoming)) != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "could not save the folder");
    }
    return send_string(req, "200 OK", "incoming", s_incoming);
}

static esp_err_t rescan_handler(httpd_req_t *req)
{
    if (!authorized(req)) {
        return reject_unauthorized(req);
    }
    if (drive_take(true) != ESP_OK) {
        return send_drive_unavailable(req);
    }
    drive_give(true, NULL);
    return send_no_content(req);
}

// POST /api/hostname?name=<new name>: renames the device. An empty name restores the default.
static esp_err_t hostname_handler(httpd_req_t *req)
{
    if (!authorized(req)) {
        return reject_unauthorized(req);
    }
    char query[QUERY_BUF], name[64] = "";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "name", name, sizeof(name)) != ESP_OK) {
        return send_error(req, "400 Bad Request", "name required");
    }
    drain_body(req, 0);
    esp_err_t err = wifi_prov_set_hostname(name);
    if (err == ESP_ERR_INVALID_ARG) {
        return send_error(req, "400 Bad Request", "use 1-63 of a-z, 0-9 and -, not starting or ending with -");
    }
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "could not save the name");
    }
    char body[96];
    snprintf(body, sizeof(body), "{\"hostname\":\"%s\"}", wifi_prov_hostname());
    return send_json(req, "200 OK", body);
}

// Receives exactly len bytes, or fails.
static bool receive_all(httpd_req_t *req, char *buf, size_t len)
{
    int stalls = 0;
    for (size_t got = 0; got < len;) {
        int r = httpd_req_recv(req, buf + got, len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++stalls <= MAX_STALLS) {
            continue;
        }
        if (r <= 0) {
            return false;
        }
        stalls = 0;
        got += (size_t)r;
    }
    return true;
}

// The parameters of a display request: the address's query, then those in the body, which has room
// for a long text. NULL after having answered.
static char *display_params(httpd_req_t *req, esp_err_t *result)
{
    size_t query = httpd_req_get_url_query_len(req);
    char *params = req->content_len <= DISPLAY_BODY_MAX ? malloc(query + req->content_len + 2) : NULL;
    if (!params) {
        *result = req->content_len > DISPLAY_BODY_MAX
                      ? reject_and_close(req, "400 Bad Request", "too long")
                      : reject_and_close(req, "500 Internal Server Error", "out of memory");
        return NULL;
    }
    size_t n = 0;
    if (query > 0 && httpd_req_get_url_query_str(req, params, query + 1) == ESP_OK) {
        n = query;
        params[n++] = '&';
    }
    if (!receive_all(req, params + n, req->content_len)) {
        free(params);
        *result = ESP_FAIL;
        return NULL;
    }
    params[n + req->content_len] = 0;
    return params;
}

// Finds and decodes one parameter. False if it isn't there; *bad is set if it can't be right.
static bool display_param(const char *params, const char *key, char *value, size_t size, bool *bad)
{
    char encoded[3 * SHOW_TEXT_BUF];
    esp_err_t err = httpd_query_key_value(params, key, encoded, sizeof(encoded));
    if (err == ESP_ERR_NOT_FOUND) {
        return false;
    }
    if (err != ESP_OK || !url_decode(encoded, value, size) || !utf8_valid(value, strlen(value))) {
        *bad = true;
        return false;
    }
    return true;
}

// Applies every setting in the parameters. Returns the name of one with a wrong value, or NULL.
static const char *display_apply(const char *params, show_settings_t *settings, int *given)
{
    char value[SHOW_TEXT_BUF];
    for (const char *const *key = show_keys; *key; key++) {
        bool bad = false;
        if (display_param(params, *key, value, sizeof(value), &bad)) {
            bool folder = strcmp(*key, "from") == 0 && value[0] && strcmp(value, "*") != 0;
            bad = (folder && !folder_is_valid(value)) || !show_set(settings, *key, value);
            ++*given;
        }
        if (bad) {
            return *key;
        }
    }
    return NULL;
}

static esp_err_t send_wrong_setting(httpd_req_t *req, const char *key)
{
    char message[48];
    snprintf(message, sizeof(message), "invalid value for %s", key);
    return send_error(req, "400 Bad Request", message);
}

// The settings as JSON, and with `designs` also the paths the slideshow can choose from.
static esp_err_t send_display(httpd_req_t *req, bool designs)
{
    show_settings_t s;
    display_settings(&s);
    char pages[SHOW_LIST_BUF], details[SHOW_LIST_BUF], text[320];
    show_pages_text(&s, pages);
    show_details_text(&s, details);
    listing_t l = {0};
    snprintf(text, sizeof(text), "{\"rotation\":%d,\"pages\":\"%s\",\"inside\":%d,\"newest\":%d,\"order\":\"%s\"",
             display_rotation(), pages, s.inside, s.newest, show_order_name(&s));
    list_append(&l, text);
    snprintf(text, sizeof(text), ",\"fresh\":%d,\"details\":\"%s\",\"color\":\"%s\",\"slide\":%d,\"dim\":%d",
             s.fresh, details, show_color_name(&s), s.slide_s, s.dim_s);
    list_append(&l, text);
    list_append(&l, ",\"from\":\"");
    list_append_escaped(&l, s.whole_drive ? "*" : s.from);
    list_append(&l, "\",\"text\":\"");
    list_append_escaped(&l, s.text);
    list_append(&l, catalog_picture(false) ? "\",\"picture\":true" : "\",\"picture\":false");
    if (designs) {
        catalog_entry_t entry;
        list_append(&l, ",\"designs\":[");
        for (int i = 0; catalog_get(i, &entry); i++) {
            list_append(&l, i ? ",\"" : "\"");
            list_append_escaped(&l, entry.path);
            list_append(&l, "\"");
        }
        list_append(&l, "]");
    }
    list_append(&l, "}");
    esp_err_t err = l.oom ? send_error(req, "500 Internal Server Error", "out of memory") : send_json(req, "200 OK", l.buf);
    free(l.buf);
    return err;
}

static esp_err_t reject_no_screen(httpd_req_t *req)
{
    return reject_and_close(req, "404 Not Found", "this device has no screen");
}

// GET /api/display: what the screen shows.
static esp_err_t display_get_handler(httpd_req_t *req)
{
    if (!authorized(req)) {
        return reject_unauthorized(req);
    }
    return display_present() ? send_display(req, true) : reject_no_screen(req);
}

// POST /api/display?rotation=<0|90|180|270>&<setting>=<value>...: changes the settings that are
// given, which may also be in the body. Nothing changes unless all of them are right.
static esp_err_t display_handler(httpd_req_t *req)
{
    if (!authorized(req)) {
        return reject_unauthorized(req);
    }
    if (!display_present()) {
        return reject_no_screen(req);
    }
    esp_err_t result;
    char *params = display_params(req, &result);
    if (!params) {
        return result;
    }
    static const struct {
        const char *text;
        int degrees;
    } rotations[] = {{"0", 0}, {"90", 90}, {"180", 180}, {"270", 270}};
    char value[8] = "";
    int degrees = -1;
    bool bad = false;
    bool turn = display_param(params, "rotation", value, sizeof(value), &bad);
    for (size_t i = 0; turn && i < sizeof(rotations) / sizeof(rotations[0]); i++) {
        if (strcmp(value, rotations[i].text) == 0) {
            degrees = rotations[i].degrees;
        }
    }
    show_settings_t settings;
    display_settings(&settings);
    int given = 0;
    const char *wrong = display_apply(params, &settings, &given);
    free(params);
    if (wrong) {
        return send_wrong_setting(req, wrong);
    }
    if (degrees < 0 && (turn || bad || given == 0)) {
        return send_error(req, "400 Bad Request", "rotation must be 0, 90, 180 or 270");
    }
    if (given > 0 && display_set_settings(&settings) != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "could not save the settings");
    }
    if (degrees >= 0 && display_set_rotation(degrees) != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "could not save the rotation");
    }
    return send_display(req, false);
}

static esp_err_t send_strip(void *ctx, const uint16_t *px, size_t bytes)
{
    return httpd_resp_send_chunk(ctx, (const char *)px, bytes);
}

// POST /api/display/preview?page=<page>&upright=<0|1>: one page as pixels, drawn with the settings
// in the parameters but without saving them. A design needs its path, position and total.
static esp_err_t display_preview_handler(httpd_req_t *req)
{
    if (!authorized(req)) {
        return reject_unauthorized(req);
    }
    if (!display_present()) {
        return reject_no_screen(req);
    }
    esp_err_t result;
    char *params = display_params(req, &result);
    if (!params) {
        return result;
    }
    show_settings_t settings;
    display_settings(&settings);
    int given = 0, page = -1;
    char design[REL_MAX + 1] = "", value[12];
    bool bad = false;
    const char *wrong = display_apply(params, &settings, &given);
    if (display_param(params, "page", value, sizeof(value), &bad)) {
        page = show_page_by_name(value);
    }
    display_param(params, "design", design, sizeof(design), &bad);
    int position = display_param(params, "position", value, sizeof(value), &bad) ? atoi(value) : 0;
    int total = display_param(params, "total", value, sizeof(value), &bad) ? atoi(value) : 0;
    bool upright = query_flag(params, "upright");
    free(params);
    if (wrong || page < 0 || bad || position < 0 || total < 0 || position > CATALOG_MAX || total > CATALOG_MAX) {
        return send_wrong_setting(req, wrong ? wrong : page < 0 ? "page" : "design");
    }
    add_cors(req);
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = display_preview(&settings, page, design, position, total, upright, send_strip, req);
    if (err == ESP_ERR_NOT_FOUND) {
        return send_error(req, "404 Not Found", "design not found");
    }
    if (err == ESP_ERR_NO_MEM) {
        return send_error(req, "500 Internal Server Error", "out of memory");
    }
    return err == ESP_OK ? httpd_resp_send_chunk(req, NULL, 0) : ESP_FAIL;
}

// Reads "size=<bytes>" if there is one. False if it is not a plain decimal number.
static __attribute__((noinline)) bool parse_size(httpd_req_t *req, bool *given, uint32_t *size)
{
    char query[QUERY_BUF], val[11];
    *given = false;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        return false;
    }
    esp_err_t err = httpd_query_key_value(query, "size", val, sizeof(val));
    if (err == ESP_ERR_NOT_FOUND) {
        return true;
    }
    if (err != ESP_OK || !val[0] || strspn(val, "0123456789") != strlen(val)) {
        return false;
    }
    unsigned long long n = strtoull(val, NULL, 10);
    *given = true;
    *size = (uint32_t)n;
    return n <= UINT32_MAX;
}

// GET /api/display/thumb?path=<path>[&size=<bytes>]: a design's small preview as pixels. It is in the
// device's own memory, so unlike the file it can be read without taking the drive from the machine.
static esp_err_t display_thumb_handler(httpd_req_t *req)
{
    if (!authorized(req)) {
        return reject_unauthorized(req);
    }
    char path[REL_MAX + 1];
    if (!parse_query(req, path, sizeof(path), NULL, NULL)) {
        return send_error(req, "400 Bad Request", "invalid path");
    }
    bool sized;
    uint32_t size;
    if (!parse_size(req, &sized, &size)) {
        return send_error(req, "400 Bad Request", "invalid size");
    }
    catalog_entry_t entry;
    for (int i = 0; catalog_get(i, &entry); i++) {
        // A computer may have overwritten the design since the last look at the drive.
        if (strcasecmp(entry.path, path) == 0 && entry.preview && (!sized || entry.size == size)) {
            add_cors(req);
            httpd_resp_set_type(req, "application/octet-stream");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            return httpd_resp_send(req, (const char *)entry.preview, PREVIEW_SIZE * PREVIEW_SIZE * 2);
        }
    }
    return send_error(req, "404 Not Found", "no preview");
}

// POST /api/display/picture: the body is the picture, for both ways up; see catalog.h.
static esp_err_t display_picture_handler(httpd_req_t *req)
{
    if (!authorized(req)) {
        return reject_unauthorized(req);
    }
    if (!display_present()) {
        return reject_no_screen(req);
    }
    if (req->content_len != CATALOG_PICTURE_BYTES) {
        return reject_and_close(req, "400 Bad Request", "wrong picture size");
    }
    char *chunk = malloc(CATALOG_PICTURE_CHUNK);
    esp_err_t err = chunk ? catalog_picture_begin() : ESP_ERR_NO_MEM;
    if (err != ESP_OK) {
        free(chunk);
        return reject_and_close(req, "500 Internal Server Error", "no room for a picture");
    }
    bool received = true;
    for (size_t at = 0; at < CATALOG_PICTURE_BYTES && err == ESP_OK; at += CATALOG_PICTURE_CHUNK) {
        size_t left = CATALOG_PICTURE_BYTES - at;
        size_t want = left < CATALOG_PICTURE_CHUNK ? left : CATALOG_PICTURE_CHUNK;
        received = receive_all(req, chunk, want);
        err = received ? catalog_picture_write(at, chunk, want) : ESP_FAIL;
    }
    free(chunk);
    esp_err_t ended = catalog_picture_end(err == ESP_OK);
    if (!received) {
        return ESP_FAIL;
    }
    if (err != ESP_OK || ended != ESP_OK) {
        return reject_and_close(req, "500 Internal Server Error", "could not save the picture");
    }
    return send_no_content(req);
}

static esp_err_t display_picture_delete_handler(httpd_req_t *req)
{
    if (!authorized(req)) {
        return reject_unauthorized(req);
    }
    if (!display_present()) {
        return reject_no_screen(req);
    }
    if (catalog_picture_remove() != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "could not remove the picture");
    }
    return send_no_content(req);
}

// POST /api/machine?id=<id>: remembers which machine the device is plugged into. An empty id clears it.
static esp_err_t machine_handler(httpd_req_t *req)
{
    if (!authorized(req)) {
        return reject_unauthorized(req);
    }
    char query[QUERY_BUF], id[MACHINE_MAX + 2] = "";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "id", id, sizeof(id)) != ESP_OK || !machine_is_valid(id)) {
        return send_error(req, "400 Bad Request", "id must be up to 32 of a-z, 0-9 and -");
    }
    drain_body(req, 0);
    if (save_setting("machine", id, s_machine, sizeof(s_machine)) != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "could not save the machine");
    }
    char body[64];
    snprintf(body, sizeof(body), "{\"machine\":\"%s\"}", s_machine);
    return send_json(req, "200 OK", body);
}

// The confirm parameter, from the query or the body; an empty string if there is none.
static void read_confirm(httpd_req_t *req, char *val, size_t cap)
{
    char query[QUERY_BUF];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "confirm", val, cap) == ESP_OK) {
        drain_body(req, 0);
        return;
    }
    if (req->content_len > 0 && req->content_len < sizeof(query)) {
        int r = httpd_req_recv(req, query, req->content_len);
        if (r == (int)req->content_len) {
            query[r] = 0;
            if (httpd_query_key_value(query, "confirm", val, cap) == ESP_OK) {
                return;
            }
        }
    }
    val[0] = 0;
}

// An unreadable TF card, erased because the user typed that it should be.
static esp_err_t format_card(httpd_req_t *req)
{
    esp_err_t err = storage_format_card();
    if (err == ESP_ERR_INVALID_STATE) {
        return send_error(req, "400 Bad Request", "only an unreadable TF card can be formatted");
    }
    if (err == ESP_ERR_NOT_SUPPORTED) {
        return send_error(req, "400 Bad Request", "the card has read errors, not formatting it");
    }
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "format failed");
    }
    // The host has not seen the drive yet, so fill it before it does.
    catalog_clear();
    device_info_restore();
    if (drive_take(false) == ESP_OK) {
        catalog_refresh(PREVIEW_BUDGET_MS, NULL);
        storage_end_local(false);
    }
    if (storage_start_usb() != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "formatted, but USB did not start; restart the device");
    }
    ESP_LOGW(TAG, "card formatted on request");
    return send_json(req, "200 OK", "{\"ok\":true}");
}

static esp_err_t format_handler(httpd_req_t *req)
{
    if (!authorized(req)) {
        return reject_unauthorized(req);
    }
    char confirm[16];
    read_confirm(req, confirm, sizeof(confirm));
    // Its own word, so that no page or script that formats the internal drive can erase a card.
    if (strcmp(confirm, "erase-card") == 0) {
        return format_card(req);
    }
    if (strcmp(confirm, "yes") != 0) {
        return send_error(req, "400 Bad Request", "confirm=yes required");
    }
    esp_err_t err = storage_format();
    if (err == ESP_ERR_NOT_SUPPORTED) {
        return send_error(req, "400 Bad Request", "not supported on a TF card");
    }
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "format failed");
    }
    catalog_clear();
    ESP_LOGW(TAG, "drive formatted on request");
    return send_json(req, "200 OK", "{\"ok\":true}");
}

static void forget_wifi_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(1000));
    wifi_prov_forget_and_restart();
    vTaskDelete(NULL);
}

static esp_err_t forget_wifi_handler(httpd_req_t *req)
{
    if (!authorized(req)) {
        return reject_unauthorized(req);
    }
    // Delayed so the reply gets out before the Wi-Fi interface goes away.
    if (xTaskCreate(forget_wifi_task, "forget_wifi", 4096, NULL, 5, NULL) != pdPASS) {
        return send_error(req, "500 Internal Server Error", "out of memory");
    }
    return send_json(req, "202 Accepted", "{\"ok\":true}");
}

static const char *reset_reason_name(void)
{
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "power-on";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: return "watchdog";
    case ESP_RST_SW: return "software";
    default: return "other";
    }
}

// A web page from somewhere else: its browser names it in Origin. Pages from this device, native
// apps and scripts send none, and a page opened from disk sends "null".
static bool from_other_website(httpd_req_t *req)
{
    char origin[128], host[128];
    esp_err_t err = httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin));
    if (err != ESP_OK) {
        // One too long to read is not ours.
        return err == ESP_ERR_HTTPD_RESULT_TRUNC;
    }
    const char *named = strncasecmp(origin, "http://", 7) == 0    ? origin + 7
                        : strncasecmp(origin, "https://", 8) == 0 ? origin + 8
                                                                  : NULL;
    if (!named) {
        return false;
    }
    return httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK || strcasecmp(named, host) != 0;
}

static esp_err_t status_handler(httpd_req_t *req)
{
    net_state_t net = wifi_prov_state();
    char ip[40] = "";
    wifi_prov_ip(ip, sizeof(ip));
    bool pairing = http_api_pairing_open();
    char body[896];
    int n = snprintf(body, sizeof(body),
                     "{\"board\":\"%s\",\"storage\":\"%s\",\"ip\":\"%s\",\"name\":\"%s\",\"hostname\":\"%s\","
                     "\"usbHost\":%s,\"busy\":%s,\"storageOk\":%s,\"uptime\":%lld,\"reset\":\"%s\",\"net\":\"%s\",\"machine\":\"%s\"",
                     BOARD_NAME, storage_backend_name(), ip, CONFIG_EC_DISPLAY_NAME, wifi_prov_hostname(),
                     storage_usb_host_connected() ? "true" : "false",
                     storage_is_local() ? "true" : "false",
                     storage_ok() ? "true" : "false",
                     (long long)(esp_timer_get_time() / 1000000), reset_reason_name(),
                     net == NET_SETUP_AP ? "setup" : net == NET_CONNECTING ? "connecting" : "online", s_machine);
    if (n > 0 && (size_t)n < sizeof(body)) {
        n += snprintf(body + n, sizeof(body) - (size_t)n, ",\"pairing\":%s,\"fs\":\"%s\",\"formatRecommended\":%s",
                       pairing ? "true" : "false", storage_fat_type(), storage_format_recommended() ? "true" : "false");
    }
    if ((net == NET_SETUP_AP || pairing) && !from_other_website(req) && n > 0 && (size_t)n < sizeof(body)) {
        n += snprintf(body + n, sizeof(body) - (size_t)n, ",\"code\":\"%s\"", s_code);
    }
    if (display_present() && n > 0 && (size_t)n < sizeof(body)) {
        n += snprintf(body + n, sizeof(body) - (size_t)n, ",\"rotation\":%d", display_rotation());
    }
    storage_card_t card;
    if (storage_card_status(&card) && n > 0 && (size_t)n < sizeof(body)) {
        n += snprintf(body + n, sizeof(body) - (size_t)n, ",\"card\":{\"state\":\"%s\"", card.state);
        if (card.fs && n > 0 && (size_t)n < sizeof(body)) {
            n += snprintf(body + n, sizeof(body) - (size_t)n, ",\"fs\":\"%s\",\"size\":%" PRIu64, card.fs,
                          card.size);
        }
        if (n > 0 && (size_t)n < sizeof(body)) {
            n += snprintf(body + n, sizeof(body) - (size_t)n, "}");
        }
    }
    const char *wifi_error = wifi_prov_last_error();
    if (wifi_error && n > 0 && (size_t)n < sizeof(body)) {
        n += snprintf(body + n, sizeof(body) - (size_t)n, ",\"wifiError\":\"%s\"", wifi_error);
    }
    if (n > 0 && (size_t)n + 2 <= sizeof(body)) {
        body[n] = '}';
        body[n + 1] = 0;
    }
    return send_json(req, "200 OK", body);
}

// The browser keeps the page but asks each time whether it is still the one.
static bool page_unchanged(httpd_req_t *req)
{
    char seen[128];
    return httpd_req_get_hdr_value_str(req, "If-None-Match", seen, sizeof(seen)) == ESP_OK &&
           strstr(seen, s_page_etag) != NULL;
}

static esp_err_t index_handler(httpd_req_t *req)
{
    if (wifi_prov_state() == NET_SETUP_AP) {
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "/setup");
        // Once on the home network, this address has the page again.
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        return httpd_resp_send(req, NULL, 0);
    }
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(req, "ETag", s_page_etag);
    if (page_unchanged(req)) {
        httpd_resp_set_status(req, "304 Not Modified");
        return httpd_resp_send(req, NULL, 0);
    }
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    return httpd_resp_send(req, (const char *)index_gz_start, index_gz_end - index_gz_start);
}

static esp_err_t not_found_handler(httpd_req_t *req, httpd_err_code_t err)
{
    // Phones probe many vendor-specific URLs on a new network; redirecting all of them is what
    // makes the setup page pop up on its own.
    if (wifi_prov_state() == NET_SETUP_AP) {
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/setup");
        return httpd_resp_send(req, NULL, 0);
    }
    send_error(req, "404 Not Found", "not found");
    return ESP_OK;
}

static int socket_result(int n)
{
    if (n >= 0) {
        return n;
    }
    return errno == EAGAIN || errno == EINTR ? HTTPD_SOCK_ERR_TIMEOUT : HTTPD_SOCK_ERR_FAIL;
}

// The server's own receive and send, plus the note that Wi-Fi is wanted awake.
static int socket_recv(httpd_handle_t server, int fd, char *buf, size_t len, int flags)
{
    wifi_prov_stay_awake();
    return socket_result(recv(fd, buf, len, flags));
}

static int socket_send(httpd_handle_t server, int fd, const char *buf, size_t len, int flags)
{
    wifi_prov_stay_awake();
    return socket_result(send(fd, buf, len, flags));
}

static esp_err_t session_open(httpd_handle_t server, int fd)
{
    // A reply goes out as several small writes; Nagle would hold each until the last is acknowledged.
    int on = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
    httpd_sess_set_recv_override(server, fd, socket_recv);
    httpd_sess_set_send_override(server, fd, socket_send);
    return ESP_OK;
}

esp_err_t http_api_start(void)
{
    load_or_create_code();
    load_machine();
    load_incoming();
    snprintf(s_page_etag, sizeof(s_page_etag), "\"%08" PRIx32 "\"",
             esp_rom_crc32_le(0, index_gz_start, index_gz_end - index_gz_start));

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = 80;
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    cfg.max_uri_handlers = 40; // ours, the setup page's and the development routes
    cfg.lru_purge_enable = true;
    // With a weak signal a transfer can go quiet for longer than the default 5 s and still recover.
    cfg.send_wait_timeout = 15;
    cfg.stack_size = 8192;
    cfg.open_fn = session_open;

    httpd_handle_t server = NULL;
    esp_err_t err = httpd_start(&server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return err;
    }

    const httpd_uri_t routes[] = {
        {.uri = "/",                .method = HTTP_GET,    .handler = index_handler},
        {.uri = "/api/status",      .method = HTTP_GET,    .handler = status_handler},
        {.uri = "/api/files",       .method = HTTP_GET,    .handler = files_handler},
        {.uri = "/files",           .method = HTTP_GET,    .handler = download_handler},
        {.uri = "/files",           .method = HTTP_POST,   .handler = upload_handler},
        {.uri = "/files",           .method = HTTP_DELETE, .handler = delete_handler},
        {.uri = "/api/rescan",      .method = HTTP_POST,   .handler = rescan_handler},
        {.uri = "/api/format",      .method = HTTP_POST,   .handler = format_handler},
        {.uri = "/api/forget-wifi", .method = HTTP_POST,   .handler = forget_wifi_handler},
        {.uri = "/api/hostname",    .method = HTTP_POST,   .handler = hostname_handler},
        {.uri = "/api/move",        .method = HTTP_POST,   .handler = move_handler},
        {.uri = "/api/display",     .method = HTTP_GET,    .handler = display_get_handler},
        {.uri = "/api/display",     .method = HTTP_POST,   .handler = display_handler},
        {.uri = "/api/display/preview", .method = HTTP_POST,   .handler = display_preview_handler},
        {.uri = "/api/display/thumb",   .method = HTTP_GET,    .handler = display_thumb_handler},
        {.uri = "/api/display/picture", .method = HTTP_POST,   .handler = display_picture_handler},
        {.uri = "/api/display/picture", .method = HTTP_DELETE, .handler = display_picture_delete_handler},
        {.uri = "/api/machine",     .method = HTTP_POST,   .handler = machine_handler},
        {.uri = "/api/folder",      .method = HTTP_POST,   .handler = folder_create_handler},
        {.uri = "/api/folder",      .method = HTTP_DELETE, .handler = folder_delete_handler},
        {.uri = "/api/incoming",    .method = HTTP_POST,   .handler = incoming_handler},
        {.uri = "/api/*",           .method = HTTP_OPTIONS, .handler = preflight_handler},
        {.uri = "/files",           .method = HTTP_OPTIONS, .handler = preflight_handler},
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        err = httpd_register_uri_handler(server, &routes[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "register %s failed: %s", routes[i].uri, esp_err_to_name(err));
            httpd_stop(server);
            return err;
        }
    }
    httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, not_found_handler);

    wifi_prov_register_handlers(server);
#if CONFIG_EC_DEV_DOWNLOAD_ROUTE
    dev_routes_register(server, authorized);
#endif
    ESP_LOGI(TAG, "listening on port 80");
    return ESP_OK;
}
