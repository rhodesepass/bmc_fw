#include "bmc_link.h"
#include "bmc_power.h"
#include "bmc_debug.h"
#include "app_ota.h"
#include "bmc_ota.h"
#include "boot_logo.h"
#include "bmc_files.h"
#include "bmc_pairing.h"
#ifdef ESP_PLATFORM
#include "bmc_net_http.h"
#include "bmc_tcp.h"
#include "bmc_pass.h"
#include "ble_debug.h"
#include "psa/crypto.h"
#include "esp_mac.h"
#include "esp_timer.h"
#endif
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "nvs.h"
#include "esp_rom_crc.h"
#include "esp_wifi.h"
#ifdef ESP_PLATFORM
#include "esp_coexist.h"
#endif
#include "lwip/sockets.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#ifndef CONFIG_BMC_WEB_ORIGINS
#define CONFIG_BMC_WEB_ORIGINS "https://epm.iccmc.cc,http://localhost:3000,http://127.0.0.1:3000"
#endif

static bool cors_origin(httpd_req_t *req, char *origin, size_t capacity)
{
    size_t length = httpd_req_get_hdr_value_len(req, "Origin");
    origin[0] = 0;
    if (!length) return true;
    if (length >= capacity || httpd_req_get_hdr_value_str(req, "Origin", origin, capacity) != ESP_OK)
        return false;
    const char *item = CONFIG_BMC_WEB_ORIGINS;
    while (*item) {
        const char *end = strchr(item, ',');
        size_t n = end ? (size_t)(end - item) : strlen(item);
        if (length == n && !memcmp(origin, item, n)) return true;
        if (!end) break;
        item = end + 1;
    }
    return false;
}

static bool cors_headers(httpd_req_t *req)
{
    /* esp_http_server retains header pointers until send; handlers run on one server task. */
    static char origin[128];
    if (!cors_origin(req, origin, sizeof(origin))) return false;
    if (*origin) {
        httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", origin);
        httpd_resp_set_hdr(req, "Vary", "Origin");
    }
    return true;
}

static portMUX_TYPE state_lock = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t commands;
static httpd_handle_t server;
static esp_netif_t *sta_netif, *ap_netif;
static bool initialized, netif_initialized, active, ready, ap_mode;
static char ssid[33], ip[16], token[33], ap_password[17];
static esp_err_t last_error;
static uint8_t sta_disconnect_reason;
static const char *sta_phase = "join";
static uint32_t generation = 1;
static uint32_t ap_owner, ap_owner_epoch;
static uint32_t borrower;
static bool owner_missing, local_owner;
static TickType_t owner_missing_since;
/* Protected by commands. A failed driver stop outlives the invalidated lease. */
static bool retry_stop;
static TickType_t stop_attempt;
static bmc_pairing_t pairing;
static char pair_identity[BMC_PAIR_ID_MAX + 1];
static bmc_link_channel_fn assets;
static esp_event_handler_instance_t wifi_events, ip_events;
static int scan_records = -1;
extern const uint8_t html_start[] asm("_binary_ota_html_start");
extern const uint8_t html_end[] asm("_binary_ota_html_end");
extern const uint8_t js_start[] asm("_binary_ota_js_start");
extern const uint8_t js_end[] asm("_binary_ota_js_end");

static uint64_t pairing_time(void)
{
#ifdef ESP_PLATFORM
    return (uint64_t)esp_timer_get_time() / 1000;
#else
    return xTaskGetTickCount();
#endif
}

void bmc_link_invalidate(void)
{
    portENTER_CRITICAL(&state_lock);
    uint32_t old = generation;
    active = ready = false;
    ap_owner = 0;
    borrower = 0;
    local_owner = false;
    owner_missing = false;
    if (!++generation) ++generation;
    pairing = (bmc_pairing_t){0};
    memset(token, 0, sizeof(token));
    memset(ap_password, 0, sizeof(ap_password));
    ip[0] = 0;
    portEXIT_CRITICAL(&state_lock);
    bmc_files_cancel_link(old);
}

bool bmc_link_ap_active(void)
{
    portENTER_CRITICAL(&state_lock);
    bool enabled = active && ap_mode;
    portEXIT_CRITICAL(&state_lock);
    return enabled;
}

bool bmc_link_active(void)
{
    portENTER_CRITICAL(&state_lock);
    bool enabled = active;
    portEXIT_CRITICAL(&state_lock);
    return enabled;
}

static esp_err_t connect_sta(void *arg)
{
    (void)arg;
    portENTER_CRITICAL(&state_lock);
    bool connect = active && !ap_mode;
    portEXIT_CRITICAL(&state_lock);
    return connect ? esp_wifi_connect() : ESP_OK;
}

static void publish_address(const char *address, bool ap)
{
    uint32_t old = 0;
    portENTER_CRITICAL(&state_lock);
    if (active && ap_mode == ap) {
        if (ready && strcmp(ip, address)) {
            old = generation;
            if (!++generation) ++generation;
            pairing = (bmc_pairing_t){0};
        }
        strcpy(ip, address);
        if (!ap) sta_phase = "online";
        ready = true;
        last_error = ESP_OK;
    }
    portEXIT_CRITICAL(&state_lock);
    if (old) bmc_files_cancel_link(old);
}

static void event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        portENTER_CRITICAL(&state_lock);
        bool connect = active && !ap_mode;
        portEXIT_CRITICAL(&state_lock);
        /* A scan-only STA starts while the caller owns the power lock. */
        if (connect) bmc_wifi_apply(connect_sta, NULL);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        const wifi_event_sta_scan_done_t *scan = data;
        portENTER_CRITICAL(&state_lock);
        scan_records = scan->status == 0 ? scan->number : 0;
        portEXIT_CRITICAL(&state_lock);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_START) {
        esp_netif_ip_info_t info;
        if (esp_netif_get_ip_info(ap_netif, &info) == ESP_OK && info.ip.addr) {
            char address[16];
            snprintf(address, sizeof(address), IPSTR, IP2STR(&info.ip));
            publish_address(address, true);
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        portENTER_CRITICAL(&state_lock);
        if (active && !ap_mode) sta_phase = "dhcp";
        portEXIT_CRITICAL(&state_lock);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *lost = data;
        const char *phase = NULL;
        uint32_t old = 0;
        portENTER_CRITICAL(&state_lock);
        if (active && !ap_mode) {
            sta_disconnect_reason = lost->reason;
            phase = sta_phase;
            old = generation;
            ready = false;
            ip[0] = 0;
            last_error = ESP_FAIL;
            if (!++generation) ++generation;
            pairing = (bmc_pairing_t){0};
        }
        portEXIT_CRITICAL(&state_lock);
        if (old) bmc_files_cancel_link(old);
        if (phase) ESP_LOGW("bmc_wifi", "STA disconnect: phase=%s reason=%u rssi=%d",
                            phase, (unsigned)lost->reason, (int)lost->rssi);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *got = data;
        if (!got->ip_info.ip.addr) return;
        char address[16];
        snprintf(address, sizeof(address), IPSTR, IP2STR(&got->ip_info.ip));
        publish_address(address, false);
    }
}

static esp_err_t error_reply(httpd_req_t *req, const char *status, const char *message)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, message);
}

typedef enum { WIFI_DENIED, WIFI_PAIRED, WIFI_ADMIN } wifi_access_t;

static wifi_access_t authorized(httpd_req_t *req, uint32_t *epoch)
{
    char auth[40];
    size_t length = httpd_req_get_hdr_value_len(req, "Authorization");
    if ((length != 39 && length != 7 + BMC_PAIR_SECRET_SIZE - 1) ||
        httpd_req_get_hdr_value_str(req, "Authorization", auth, sizeof(auth)) != ESP_OK ||
        memcmp(auth, "Bearer ", 7)) return WIFI_DENIED;
    uint64_t now = pairing_time();
    wifi_access_t access = WIFI_DENIED;
    portENTER_CRITICAL(&state_lock);
    *epoch = generation;
    if (active && ready) {
        if (length == 39) {
            unsigned difference = 0;
            for (unsigned i = 0; i < 32; ++i) difference |= (unsigned char)auth[i + 7] ^ (unsigned char)token[i];
            if (!difference) access = WIFI_ADMIN;
        } else if (bmc_pair_authorized(&pairing, now, auth + 7)) {
            access = WIFI_PAIRED;
        }
    }
    portEXIT_CRITICAL(&state_lock);
    return access;
}

uint32_t bmc_link_ready_epoch(void)
{
    portENTER_CRITICAL(&state_lock);
    uint32_t epoch = active && ready ? generation : 0;
    portEXIT_CRITICAL(&state_lock);
    return epoch;
}

bool bmc_link_session_valid(uint32_t epoch)
{
    portENTER_CRITICAL(&state_lock);
    bool valid = active && ready && generation == epoch;
    portEXIT_CRITICAL(&state_lock);
    return valid;
}

typedef struct { const uint8_t *frame; uint32_t epoch; } submit_args_t;
static esp_err_t submit_under_power(void *opaque)
{
    submit_args_t *args = opaque;
    if (!bmc_link_session_valid(args->epoch)) return ESP_ERR_INVALID_STATE;
    return app_ota_submit_frame(args->frame, APP_OTA_SIZE);
}

#define FILE_HTTP_HEAD 352
#define FILE_HTTP_BURST_SIZE 7168u
#define FILE_HTTP_MIN_BURST BMC_FILES_BURST_CHUNK
#define FILE_HTTP_WINDOW(size) (BMC_FILES_HEADROOM + (size) + BMC_FILES_TAILROOM)
#define FILE_HTTP_INLINE_LIST 1024u
#define FILE_HTTP_STALL_TICKS pdMS_TO_TICKS(20000)
#define FILE_HTTP_BATCH_TICKS pdMS_TO_TICKS(45000)
static uint8_t *file_window;
static size_t file_burst_size;
static struct file_failure {
    uint32_t count;
    const char *stage;
    int code, socket_errno;
    size_t remaining;
} file_failure = {.stage = "none"};
_Static_assert(BMC_FILES_HEADROOM >= FILE_HTTP_HEAD + 2 && BMC_FILES_TAILROOM >= 7,
               "file reply framing room");
_Static_assert(FILE_HTTP_INLINE_LIST >= FILE_HTTP_HEAD + 16 * 34 + 7 &&
               FILE_HTTP_WINDOW(FILE_HTTP_MIN_BURST) >= 4096 &&
               FILE_HTTP_WINDOW(FILE_HTTP_MIN_BURST) >= 2 * (BMC_FILES_SIZE + 2) &&
               FILE_HTTP_BURST_SIZE <= BMC_FILES_BURST_SIZE,
               "file response and request work areas");

static void file_failed(const char *stage, int code, int socket_errno, size_t remaining)
{
    portENTER_CRITICAL(&state_lock);
    ++file_failure.count;
    file_failure.stage = stage;
    file_failure.code = code;
    file_failure.socket_errno = socket_errno;
    file_failure.remaining = remaining;
    portEXIT_CRITICAL(&state_lock);
}

static void file_call_failed(uint32_t epoch, unsigned op, unsigned expected, esp_err_t err, size_t remaining)
{
    if (!bmc_link_session_valid(epoch)) file_failed("session", ESP_ERR_INVALID_STATE, 0, remaining);
    else if (op != expected) file_failed("op", ESP_ERR_INVALID_ARG, 0, remaining);
    else file_failed("spi", err == ESP_OK ? ESP_ERR_INVALID_SIZE : err, 0, remaining);
}

static bool receive_body(httpd_req_t *req, uint8_t *out, size_t size, size_t *remaining,
                         uint32_t epoch, const char *stage)
{
    TickType_t last_progress = xTaskGetTickCount();
    while (size) {
        int n = httpd_req_recv(req, (char *)out, size);
        int socket_error = n < 0 ? errno : 0;
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (!bmc_link_session_valid(epoch)) {
                file_failed("session", ESP_ERR_INVALID_STATE, 0, *remaining);
                return false;
            }
            if (xTaskGetTickCount() - last_progress < FILE_HTTP_STALL_TICKS) continue;
        }
        if (n <= 0 || (size_t)n > size) {
            file_failed(stage, n, socket_error, *remaining);
            return false;
        }
        out += n;
        size -= n;
        *remaining -= n;
        if (size && !bmc_link_session_valid(epoch)) {
            file_failed("session", ESP_ERR_INVALID_STATE, 0, *remaining);
            return false;
        }
        last_progress = xTaskGetTickCount();
    }
    return true;
}

static esp_err_t file_send(httpd_req_t *req, const uint8_t *data, size_t size)
{
    esp_err_t err = httpd_resp_send(req, (const char *)data, size);
    if (err != ESP_OK) file_failed("send", err, errno, size);
    return err;
}

static esp_err_t files_send_window(httpd_req_t *req, uint32_t epoch, TickType_t batch_start,
                                   uint8_t *body, size_t length,
                                   bool first, bool last)
{
    char header[FILE_HTTP_HEAD];
    char origin[128], cors[192] = "";
    if (!cors_origin(req, origin, sizeof(origin))) return ESP_FAIL;
    if (*origin) snprintf(cors, sizeof(cors), "Access-Control-Allow-Origin: %s\r\nVary: Origin\r\n", origin);
    int size = snprintf(header, sizeof(header), "%s%s%s%x\r\n",
        first ? "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
                "Cache-Control: no-store\r\nTransfer-Encoding: chunked\r\n" : "",
        first ? cors : "", first ? "\r\n" : "",
        (unsigned)length);
    if (size < 0 || (size_t)size >= sizeof(header)) return ESP_FAIL;
    /* Keep framing and payload in one write without another full-size buffer. */
    uint8_t *packet = body - size;
    memcpy(packet, header, size);
    size_t tail = last && length ? 7 : 2;
    memcpy(body + length, last && length ? "\r\n0\r\n\r\n" : "\r\n", tail);
    size_t total = size + length + tail;
    TickType_t last_progress = xTaskGetTickCount();
    for (size_t sent = 0; sent < total;) {
        size_t remaining = total - sent;
        if (!bmc_link_session_valid(epoch)) {
            file_failed("session", ESP_ERR_INVALID_STATE, 0, remaining);
            return ESP_FAIL;
        }
        if (xTaskGetTickCount() - batch_start >= FILE_HTTP_BATCH_TICKS) {
            file_failed("send", HTTPD_SOCK_ERR_TIMEOUT, ETIMEDOUT, remaining);
            return ESP_FAIL;
        }
        int n = httpd_send(req, (const char *)packet + sent, remaining);
        int socket_error = n < 0 ? errno : 0;
        if (n == HTTPD_SOCK_ERR_TIMEOUT && xTaskGetTickCount() - last_progress < FILE_HTTP_STALL_TICKS)
            continue;
        if (n <= 0 || (size_t)n > remaining) {
            file_failed("send", n, socket_error, remaining);
            return ESP_FAIL;
        }
        sent += n;
        last_progress = xTaskGetTickCount();
    }
    return ESP_OK;
}

static size_t batch_frame_length(const uint8_t *table, unsigned i)
{
    return table[2 + i * 2] | (size_t)table[3 + i * 2] << 8;
}

static uint8_t *compact_read_list(uint8_t *packet, size_t capacity, const uint8_t *input,
                                  const uint8_t *table, unsigned frames)
{
    const size_t header_size = 32;
    size_t stride = batch_frame_length(table, 0);
    if (stride + (frames - 1) * header_size > capacity) return NULL;
    uint8_t *headers = packet + stride;
    for (unsigned i = 1; i < frames; ++i) {
        if (batch_frame_length(table, i) != stride) return NULL;
        const uint8_t *next = input + i * stride;
        if (memcmp(input + header_size, next + header_size, stride - header_size)) return NULL;
        memcpy(headers + (i - 1) * header_size, next, header_size);
    }
    /* Sequential reads share a path; retain one full packet and each subsequent EFS1 header. */
    memcpy(packet, input, stride);
    return headers;
}

struct burst_pipe {
    uint32_t epoch;
    const uint8_t *request;
    size_t request_length;
    uint8_t *reply;
    size_t capacity;
    esp_err_t err;
    bool active;
#ifdef ESP_PLATFORM
    SemaphoreHandle_t start, done;
    bool stop;
#endif
};

#ifdef ESP_PLATFORM
static void burst_pipe_worker(void *arg)
{
    struct burst_pipe *pipe = arg;
    for (;;) {
        xSemaphoreTake(pipe->start, portMAX_DELAY);
        if (pipe->stop) {
            xSemaphoreGive(pipe->done);
            vTaskDelete(NULL);
            return;
        }
        pipe->err = bmc_files_link_burst(pipe->epoch, pipe->request, pipe->request_length, pipe->reply, &pipe->capacity);
        xSemaphoreGive(pipe->done);
    }
}
#endif

static uint8_t *burst_pipe_open(struct burst_pipe *pipe, uint32_t epoch, size_t window_size)
{
    *pipe = (struct burst_pipe){.epoch = epoch};
#ifdef ESP_PLATFORM
    if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < window_size + 18432u)
        return NULL;
#endif
    uint8_t *second = heap_caps_malloc(window_size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!second) return NULL;
#ifdef ESP_PLATFORM
    pipe->start = xSemaphoreCreateBinary();
    pipe->done = xSemaphoreCreateBinary();
    if (!pipe->start || !pipe->done ||
        xTaskCreate(burst_pipe_worker, "file_spi", 2560, pipe, 6, NULL) != pdPASS) {
        if (pipe->start) vSemaphoreDelete(pipe->start);
        if (pipe->done) vSemaphoreDelete(pipe->done);
        heap_caps_free(second);
        *pipe = (struct burst_pipe){0};
        return NULL;
    }
#endif
    return second;
}

static void burst_pipe_submit(struct burst_pipe *pipe, const uint8_t *request, size_t request_length,
                              uint8_t *reply, size_t capacity)
{
    pipe->request = request;
    pipe->request_length = request_length;
    pipe->reply = reply;
    pipe->capacity = capacity;
    pipe->active = true;
#ifdef ESP_PLATFORM
    xSemaphoreGive(pipe->start);
#endif
}

static esp_err_t burst_pipe_wait(struct burst_pipe *pipe, size_t *length)
{
#ifdef ESP_PLATFORM
    xSemaphoreTake(pipe->done, portMAX_DELAY);
#else
    pipe->err = bmc_files_link_burst(pipe->epoch, pipe->request, pipe->request_length, pipe->reply, &pipe->capacity);
#endif
    pipe->active = false;
    *length = pipe->capacity;
    return pipe->err;
}

static void burst_pipe_close(struct burst_pipe *pipe, uint8_t *second)
{
    if (!second) return;
    if (pipe->active) {
        size_t ignored = 0;
        burst_pipe_wait(pipe, &ignored);
    }
#ifdef ESP_PLATFORM
    pipe->stop = true;
    xSemaphoreGive(pipe->start);
    xSemaphoreTake(pipe->done, portMAX_DELAY);
    vSemaphoreDelete(pipe->start);
    vSemaphoreDelete(pipe->done);
#endif
    heap_caps_free(second);
}

static void finish_burst_write(uint32_t epoch, unsigned index, unsigned op, unsigned operation,
                               size_t request_length, size_t remaining, esp_err_t err,
                               const uint8_t *reply, size_t length, uint8_t *output,
                               size_t *used, bool *failed)
{
    (void)index;
    (void)request_length;
    if (err != ESP_OK || length != 32 || !bmc_link_session_valid(epoch)) {
        ESP_LOGW("bmc_files", "batch[%u] op=%u err=%d request=%u reply=%u",
                 index, op, (int)err, (unsigned)request_length, (unsigned)length);
        file_call_failed(epoch, op, operation, err, remaining);
        output[(*used)++] = 0;
        output[(*used)++] = 0;
        *failed = true;
        return;
    }
    output[(*used)++] = 32;
    output[(*used)++] = 0;
    memcpy(output + *used, reply, 32);
    *used += 32;
    *failed = reply[12] || reply[13] || reply[14] || reply[15];
}

static esp_err_t files_batch_http(httpd_req_t *req, uint32_t epoch)
{
    if (bmc_files_stream_session())
        return error_reply(req, "409 Conflict", "{\"error\":\"stream_busy\"}");
    if (req->content_len < 36 || req->content_len > 16u * (file_burst_size + 2) + 2)
        return error_reply(req, "400 Bad Request", "{\"error\":\"batch_size\"}");
    uint8_t table[34], header[32], scratch[FILE_HTTP_INLINE_LIST];
    /* A short upload can jump directly to done with the previous SPI job
     * still writing its reply. Keep it alive until burst_pipe_close joins. */
    uint8_t write_reply[32];
    TickType_t batch_start = xTaskGetTickCount();
    size_t remaining = req->content_len;
    if (!receive_body(req, table, 2, &remaining, epoch, "recv")) return ESP_FAIL;
    unsigned frames = table[0] | (unsigned)table[1] << 8;
    if (!frames || frames > 16 || req->content_len < 2u + frames * 2 ||
        !receive_body(req, table + 2, frames * 2, &remaining, epoch, "recv")) return ESP_FAIL;
    size_t expected = 2 + frames * 2, largest = 0;
    for (unsigned i = 0; i < frames; ++i) {
        size_t length = batch_frame_length(table, i);
        if (length < 32 || length > file_burst_size) {
            error_reply(req, "400 Bad Request", "{\"error\":\"batch_frame\"}");
            return ESP_FAIL;
        }
        expected += length;
        if (length > largest) largest = length;
    }
    if (expected != req->content_len) {
        error_reply(req, "400 Bad Request", "{\"error\":\"batch_frame\"}");
        return ESP_FAIL;
    }
    if (!receive_body(req, header, sizeof(header), &remaining, epoch, "recv")) return ESP_FAIL;
    unsigned operation = header[6] | (unsigned)header[7] << 8;
    bool writing = operation == 3;
    if ((operation != 2 && operation != 3) || (!writing && expected > 4096)) {
        error_reply(req, "400 Bad Request", "{\"error\":\"batch_operation\"}");
        return ESP_FAIL;
    }
    size_t input_size = writing ? largest : expected - 2 - frames * 2;
    uint8_t *input = !writing && input_size <= sizeof(scratch) ? scratch : file_window;
    uint8_t *long_list = NULL, *second_window = NULL;
    struct burst_pipe pipe = {0};
    esp_err_t result = ESP_FAIL;
    memcpy(input, header, sizeof(header));
    if (!writing && !receive_body(req, input + sizeof(header), input_size - sizeof(header),
                                  &remaining, epoch, "recv")) goto done;
    size_t max_read = 0;
    if (!writing) {
        size_t position = 0;
        for (unsigned i = 0; i < frames; ++i) {
            uint32_t count;
            memcpy(&count, input + position + 24, sizeof(count));
            if (count > file_burst_size - 32) {
                error_reply(req, "400 Bad Request", "{\"error\":\"read_size\"}");
                goto done;
            }
            if (count > max_read) max_read = count;
            position += batch_frame_length(table, i);
        }
    }
    bool burst = largest > BMC_FILES_SIZE || max_read > BMC_FILES_SIZE - 32;
    bool streaming = !writing && (frames > 2 || burst);
    uint8_t *saved_headers = NULL;
    if (!writing && input == file_window && (!streaming || burst)) {
        saved_headers = compact_read_list(scratch, sizeof(scratch), input, table, frames);
        if (saved_headers) {
            input = scratch;
        } else {
            long_list = malloc(input_size);
            if (!long_list) {
                file_failed("mem", ESP_ERR_NO_MEM, 0, remaining);
                return error_reply(req, "503 Service Unavailable", "{\"error\":\"memory\"}");
            }
            memcpy(long_list, input, input_size);
            input = long_list;
        }
    }
    uint8_t *output = writing ? scratch + FILE_HTTP_HEAD : file_window;
    size_t position = 0, used = 0;
    bool failed = false, header_sent = false;
    if (burst && frames > 1) {
        size_t window_bytes = writing ? largest : FILE_HTTP_WINDOW(32 + max_read);
        second_window = burst_pipe_open(&pipe, epoch, window_bytes);
    }
    if (second_window && writing) {
        unsigned prev_idx = 0, prev_op = 0;
        size_t prev_req_len = 0, prev_rem = 0;
        for (unsigned i = 0; i < frames; ++i) {
            size_t request_length = batch_frame_length(table, i);
            uint8_t *slot = (i & 1) ? second_window : file_window;
            if (!i) memcpy(slot, header, sizeof(header));
            size_t prefix = i ? 0 : sizeof(header);
            if (!receive_body(req, slot + prefix, request_length - prefix, &remaining, epoch, "recv"))
                goto done;
            if (pipe.active) {
                size_t reply_len = 0;
                esp_err_t err = burst_pipe_wait(&pipe, &reply_len);
                finish_burst_write(epoch, prev_idx, prev_op, operation, prev_req_len, prev_rem,
                                   err, write_reply, reply_len, output, &used, &failed);
            }
            if (failed) continue;
            unsigned op = slot[6] | (unsigned)slot[7] << 8;
            if (op != operation || !bmc_link_session_valid(epoch)) {
                finish_burst_write(epoch, i, op, operation, request_length, remaining,
                                   ESP_FAIL, write_reply, 0, output, &used, &failed);
                continue;
            }
            prev_idx = i;
            prev_op = op;
            prev_req_len = request_length;
            prev_rem = remaining;
            burst_pipe_submit(&pipe, slot, request_length, write_reply, sizeof(write_reply));
        }
        if (pipe.active) {
            size_t reply_len = 0;
            esp_err_t err = burst_pipe_wait(&pipe, &reply_len);
            finish_burst_write(epoch, prev_idx, prev_op, operation, prev_req_len, prev_rem,
                               err, write_reply, reply_len, output, &used, &failed);
        }
        httpd_resp_set_type(req, "application/octet-stream");
        result = files_send_window(req, epoch, xTaskGetTickCount(), output, used, true, true);
        goto done;
    }
    if (second_window && streaming) {
        size_t req_len = batch_frame_length(table, 0);
        unsigned op = input[6] | (unsigned)input[7] << 8;
        bool valid = op == operation && bmc_link_session_valid(epoch);
        if (valid)
            burst_pipe_submit(&pipe, input, req_len, file_window + BMC_FILES_HEADROOM, 32 + max_read);
        position = req_len;
        for (unsigned i = 0; i < frames; ++i) {
            uint8_t *win = (i & 1) ? second_window : file_window;
            uint8_t *view = win + BMC_FILES_HEADROOM;
            size_t length = 0;
            esp_err_t err = pipe.active ? burst_pipe_wait(&pipe, &length) : ESP_FAIL;
            if (!valid || err != ESP_OK || length < 32 || length > 32 + max_read ||
                !bmc_link_session_valid(epoch)) {
                ESP_LOGW("bmc_files", "read batch[%u] err=%d request=%u reply=%u",
                         i, (int)err, (unsigned)req_len, (unsigned)length);
                file_call_failed(epoch, op, operation, err, remaining);
                uint8_t unknown[FILE_HTTP_HEAD + 2 + 7] = {0};
                result = files_send_window(req, epoch, batch_start, unknown + FILE_HTTP_HEAD, 2, !header_sent, true);
                goto done;
            }
            bool error = view[12] || view[13] || view[14] || view[15];
            size_t next_len = 0;
            unsigned next_op = 0;
            if (!error && i + 1 < frames) {
                next_len = batch_frame_length(table, i + 1);
                if (saved_headers)
                    memcpy(input, saved_headers + i * sizeof(header), sizeof(header));
                const uint8_t *next_pkt = input + (saved_headers ? 0 : position);
                position += next_len;
                next_op = next_pkt[6] | (unsigned)next_pkt[7] << 8;
                valid = next_op == operation && bmc_link_session_valid(epoch);
                if (valid) {
                    uint8_t *next_win = ((i + 1) & 1) ? second_window : file_window;
                    burst_pipe_submit(&pipe, next_pkt, next_len,
                                      next_win + BMC_FILES_HEADROOM, 32 + max_read);
                }
            }
            view[-2] = length;
            view[-1] = length >> 8;
            result = files_send_window(req, epoch, batch_start, view - 2, length + 2, !header_sent,
                                       error || i + 1 == frames);
            if (result != ESP_OK || error) goto done;
            header_sent = true;
            req_len = next_len;
            op = next_op;
        }
        goto done;
    }
    for (unsigned i = 0; i < frames; ++i) {
        size_t request_length = batch_frame_length(table, i);
        if (saved_headers && i)
            memcpy(input, saved_headers + (i - 1) * sizeof(header), sizeof(header));
        const uint8_t *packet = input + (writing || saved_headers ? 0 : position);
        if (writing) {
            size_t prefix = i ? 0 : sizeof(header);
            if (!receive_body(req, input + prefix, request_length - prefix, &remaining, epoch, "recv")) goto done;
        }
        position += request_length;
        if (failed) continue;
        unsigned op = packet[6] | (unsigned)packet[7] << 8;
        bool valid = op == operation && bmc_link_session_valid(epoch);
        if (streaming) {
            uint8_t *view = NULL;
            size_t length = 0;
            esp_err_t err = ESP_FAIL;
            if (valid && burst) {
                view = file_window + BMC_FILES_HEADROOM;
                length = 32 + max_read;
                err = bmc_files_link_burst(epoch, packet, request_length, view, &length);
            } else if (valid) {
                err = bmc_files_link_acquire(epoch, packet, request_length, &view, &length);
            }
            if (err != ESP_OK || length < 32 || length > (burst ? 32 + max_read : BMC_FILES_SIZE) ||
                !bmc_link_session_valid(epoch)) {
                ESP_LOGW("bmc_files", "read batch[%u] err=%d request=%u reply=%u",
                         i, (int)err, (unsigned)request_length, (unsigned)length);
                file_call_failed(epoch, op, operation, err, remaining);
                if (err == ESP_OK && !burst) bmc_files_release();
                uint8_t unknown[FILE_HTTP_HEAD + 2 + 7] = {0};
                result = files_send_window(req, epoch, batch_start, unknown + FILE_HTTP_HEAD, 2, !header_sent, true);
                goto done;
            }
            view[-2] = length; view[-1] = length >> 8;
            bool error = view[12] || view[13] || view[14] || view[15];
            result = files_send_window(req, epoch, batch_start, view - 2, length + 2, !header_sent, error || i + 1 == frames);
            if (!burst) bmc_files_release();
            if (result != ESP_OK || error) goto done;
            header_sent = true;
            continue;
        }
        size_t length = writing ? 32 : BMC_FILES_SIZE;
        esp_err_t err = ESP_FAIL;
        if (valid)
            err = burst ? bmc_files_link_burst(epoch, packet, request_length, output + used + 2, &length) :
                bmc_files_link_call(epoch, packet, request_length, output + used + 2, &length);
        if (err != ESP_OK || length < 32 || length > (writing ? 32 : BMC_FILES_SIZE) ||
            !bmc_link_session_valid(epoch)) {
            ESP_LOGW("bmc_files", "batch[%u] op=%u err=%d request=%u reply=%u",
                     i, op, (int)err, (unsigned)request_length, (unsigned)length);
            file_call_failed(epoch, op, operation, err, remaining);
            output[used++] = 0; output[used++] = 0;
            failed = true;
            continue;
        }
        output[used++] = length; output[used++] = length >> 8;
        used += length;
        failed = output[used - length + 12] || output[used - length + 13] ||
            output[used - length + 14] || output[used - length + 15];
    }
    /* Finish receiving before replying so neither direction pins lwIP buffers needed by the other. */
    httpd_resp_set_type(req, "application/octet-stream");
    if (writing && burst) result = files_send_window(req, epoch, xTaskGetTickCount(), output, used, true, true);
    else if (!streaming) result = file_send(req, output, used);
done:
    burst_pipe_close(&pipe, second_window);
    free(long_list);
    return result;
}

static esp_err_t files_http(httpd_req_t *req, uint32_t epoch)
{
    if (!strcmp(req->uri, "/v1/files")) {
        if (bmc_files_stream_session())
            return error_reply(req, "409 Conflict", "{\"error\":\"stream_busy\"}");
        if (req->content_len < 32 || req->content_len > BMC_FILES_SIZE)
            return error_reply(req, "400 Bad Request", "{\"error\":\"frame_size\"}");
        uint8_t *frame = file_window;
        size_t remaining = req->content_len;
        if (!receive_body(req, frame, req->content_len, &remaining, epoch, "recv")) return ESP_FAIL;
        uint32_t count;
        memcpy(&count, frame + 24, sizeof(count));
        if (!frame[7] && (frame[6] == 2 || frame[6] == 4) && count > BMC_FILES_SIZE - 32) {
            return error_reply(req, "400 Bad Request", "{\"error\":\"read_size\"}");
        }
        if (!bmc_link_session_valid(epoch)) {
            file_failed("session", ESP_ERR_INVALID_STATE, 0, remaining);
            return error_reply(req, "401 Unauthorized", "{\"error\":\"expired\"}");
        }
        size_t length = BMC_FILES_SIZE;
        esp_err_t err = bmc_files_link_call(epoch, frame, req->content_len, frame + BMC_FILES_SIZE, &length);
        esp_err_t sent;
        if (!bmc_link_session_valid(epoch)) {
            file_failed("session", ESP_ERR_INVALID_STATE, 0, remaining);
            sent = error_reply(req, "401 Unauthorized", "{\"error\":\"expired\"}");
        } else if (err != ESP_OK) {
            file_failed("spi", err, 0, remaining);
            sent = error_reply(req, "504 Gateway Timeout", "{\"error\":\"file_result_unknown\"}");
        } else {
            httpd_resp_set_type(req, "application/octet-stream");
            sent = file_send(req, frame + BMC_FILES_SIZE, length);
        }
        return sent;
    }
    return ESP_FAIL;
}

static uint32_t stm_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void stm_put32(uint8_t *p, uint32_t v)
{
    p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24;
}

static void stm_pack(uint8_t *buf, uint16_t op, uint32_t d1s_session, uint32_t stream_id, uint32_t len)
{
    stm_put32(buf, BMC_STM_MAGIC);
    buf[4] = 1; buf[5] = 0;
    buf[6] = op; buf[7] = op >> 8;
    stm_put32(buf + 8, d1s_session);
    stm_put32(buf + 12, stream_id);
    stm_put32(buf + 16, len);
    memset(buf + 20, 0, 12);
}

static bool stm_check_reply(const uint8_t *reply, size_t len, uint16_t op, uint32_t *flags, uint32_t *ack)
{
    if (len != BMC_STM_HEADER_SIZE || stm_le32(reply) != BMC_STM_MAGIC) return false;
    uint16_t ver = reply[4] | ((uint16_t)reply[5] << 8);
    uint16_t got_op = reply[6] | ((uint16_t)reply[7] << 8);
    if (ver != 1 || got_op != op || stm_le32(reply + 8) != 0) return false;
    *flags = stm_le32(reply + 12);
    *ack = stm_le32(reply + 16);
    return true;
}

#ifdef ESP_PLATFORM
static int stream_sock_open(httpd_req_t *req)
{
    int fd = httpd_req_to_sockfd(req);
    if (fd < 0) return -1;
    struct timeval tv = {.tv_sec = 1, .tv_usec = 0};
    const int nodelay = 1;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    return fd;
}

static int stream_sock_recv(httpd_req_t *req, int fd, uint8_t *out, size_t limit,
                            uint32_t epoch, uint32_t d1s_session, bool *saw_eof)
{
    (void)req;
    for (unsigned idle = 0; idle < 15;) {
        if (!bmc_link_session_valid(epoch) || bmc_files_stream_session() != d1s_session || app_ota_pending())
            return -1;
        int n = recv(fd, out, limit, 0);
        if (n == 0) {
            *saw_eof = true;
            return 0;
        }
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) { ++idle; continue; }
            /* lwIP deallocates recvmbox on FIN and returns ENOTCONN on later reads. */
            if (errno == ENOTCONN) { *saw_eof = true; return 0; }
            return -1;
        }
        while ((size_t)n < limit) {
            int more = recv(fd, out + n, limit - (size_t)n, MSG_DONTWAIT);
            if (more == 0) {
                *saw_eof = true;
                break;
            }
            if (more < 0) {
                if (errno == ENOTCONN) *saw_eof = true;
                break;
            }
            n += more;
        }
        return n;
    }
    return -1;
}

static bool stream_sock_send(httpd_req_t *req, int fd, const uint8_t *data, size_t len)
{
    (void)req;
    for (size_t pos = 0; pos < len;) {
        int n = send(fd, data + pos, len - pos, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        pos += (size_t)n;
    }
    return true;
}
#endif

static uint32_t display_owner;

static uint32_t managed_epoch_locked(void)
{
    return active && ready && ap_mode && ap_owner && ap_owner_epoch == generation ? generation : 0;
}

uint32_t bmc_link_managed_epoch(uint32_t owner)
{
    portENTER_CRITICAL(&state_lock);
    uint32_t epoch = owner == ap_owner ? managed_epoch_locked() : 0;
    portEXIT_CRITICAL(&state_lock);
    return epoch;
}

bool bmc_link_move_ap_owner(uint32_t previous, uint32_t next, bool require_stream)
{
    portENTER_CRITICAL(&state_lock);
    bool match = previous && next && active && ap_mode && ap_owner_epoch == generation &&
                 ap_owner == previous && (!require_stream || display_owner == previous);
    if (match) {
        ap_owner = next;
        if (display_owner == previous) display_owner = next;
        owner_missing = false;
    }
    portEXIT_CRITICAL(&state_lock);
    return match;
}

uint32_t bmc_link_display_owner(void)
{
    portENTER_CRITICAL(&state_lock);
    uint32_t owner = active && ap_mode && ap_owner_epoch == generation &&
                     display_owner == ap_owner ? display_owner : 0;
    portEXIT_CRITICAL(&state_lock);
    return owner;
}

static esp_err_t stream_http(httpd_req_t *req, uint32_t epoch, bool managed)
{
    if (req->content_len != 0)
        return error_reply(req, "400 Bad Request", "{\"error\":\"stream_body\"}");
    uint32_t d1s_session = bmc_files_stream_session();
    if (!d1s_session || app_ota_pending())
        return error_reply(req, "409 Conflict", "{\"error\":\"display_not_open\"}");

    static bool stream_busy;
    static uint32_t next_stream_id;
    uint32_t stream_id = 0;
    portENTER_CRITICAL(&state_lock);
    bool already_busy = stream_busy;
    if (!already_busy) {
        stream_busy = true;
        if (!++next_stream_id) ++next_stream_id;
        stream_id = next_stream_id;
    }
    portEXIT_CRITICAL(&state_lock);
    if (already_busy)
        return error_reply(req, "409 Conflict", "{\"error\":\"stream_busy\"}");

    uint8_t stm_reply[BMC_STM_HEADER_SIZE];
    size_t reply_len = sizeof(stm_reply);
    uint32_t flags = 0, ack = 0;
    stm_pack(file_window, BMC_STM_BEGIN, d1s_session, stream_id, 0);
    if (bmc_files_link_burst(epoch, file_window, BMC_STM_HEADER_SIZE, stm_reply, &reply_len) != ESP_OK ||
        !stm_check_reply(stm_reply, reply_len, BMC_STM_BEGIN, &flags, &ack) ||
        !bmc_link_session_valid(epoch)) {
        portENTER_CRITICAL(&state_lock);
        stream_busy = false;
        portEXIT_CRITICAL(&state_lock);
        return error_reply(req, "409 Conflict", "{\"error\":\"display_not_ready\"}");
    }

    bool clean_eof = false, failed = false;
    int fd = -1;
    static const char upgrade[] =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: epass-display/1\r\n"
        "Connection: Upgrade\r\n\r\n";
    for (size_t pos = 0; pos < sizeof(upgrade) - 1;) {
        int n = httpd_send(req, upgrade + pos, sizeof(upgrade) - 1 - pos);
        if (n <= 0) goto out_end;
        pos += (size_t)n;
    }

    fd = stream_sock_open(req);
    if (fd < 0) goto out_end;
    portENTER_CRITICAL(&state_lock);
    display_owner = managed && epoch == generation ? ap_owner : 0;
    portEXIT_CRITICAL(&state_lock);

    size_t chunk_max = file_burst_size;
    struct burst_pipe pipe = {0};
    uint8_t *second_window = burst_pipe_open(&pipe, epoch, BMC_STM_HEADER_SIZE + chunk_max);
    for (unsigned idx = 0;;) {
        uint8_t *slot = (second_window && (idx & 1)) ? second_window : file_window;
        bool saw_eof = false;
        int got = stream_sock_recv(req, fd, slot + BMC_STM_HEADER_SIZE, chunk_max, epoch, d1s_session, &saw_eof);
        if (got <= 0) {
            clean_eof = got == 0 || saw_eof;
            if (got < 0) failed = true;
            break;
        }
        if (pipe.active) {
            size_t n = 0;
            esp_err_t err = burst_pipe_wait(&pipe, &n);
            if (err != ESP_OK || !stm_check_reply(stm_reply, n, BMC_STM_DATA, &flags, &ack)) {
                failed = true;
                break;
            }
        }
        stm_pack(slot, BMC_STM_DATA, d1s_session, stream_id, (uint32_t)got);
        if (second_window) {
            burst_pipe_submit(&pipe, slot, BMC_STM_HEADER_SIZE + (size_t)got, stm_reply, sizeof(stm_reply));
        } else {
            reply_len = sizeof(stm_reply);
            if (bmc_files_link_burst(epoch, slot, BMC_STM_HEADER_SIZE + (size_t)got, stm_reply, &reply_len) != ESP_OK ||
                !stm_check_reply(stm_reply, reply_len, BMC_STM_DATA, &flags, &ack)) {
                failed = true;
                break;
            }
        }
        ++idx;
        if (saw_eof) {
            clean_eof = true;
            break;
        }
    }
    if (pipe.active) {
        size_t n = 0;
        esp_err_t err = burst_pipe_wait(&pipe, &n);
        if (err != ESP_OK || !stm_check_reply(stm_reply, n, BMC_STM_DATA, &flags, &ack))
            failed = true;
    }
    burst_pipe_close(&pipe, second_window);

out_end:
    if (bmc_link_session_valid(epoch) && bmc_files_stream_session() == d1s_session) {
        reply_len = sizeof(stm_reply);
        stm_pack(file_window, BMC_STM_END, d1s_session, stream_id, 0);
        if (bmc_files_link_burst(epoch, file_window, BMC_STM_HEADER_SIZE, stm_reply, &reply_len) == ESP_OK &&
            stm_check_reply(stm_reply, reply_len, BMC_STM_END, &flags, &ack) &&
            clean_eof && !failed) {
            for (unsigned tries = 0;
                 !(flags & (BMC_STM_FLAG_ACK | BMC_STM_FLAG_NO_ACK)) && tries < 100;
                 ++tries) {
                if (!bmc_link_session_valid(epoch) || bmc_files_stream_session() != d1s_session)
                    break;
                vTaskDelay(pdMS_TO_TICKS(10));
                reply_len = sizeof(stm_reply);
                stm_pack(file_window, BMC_STM_POLL_ACK, d1s_session, stream_id, 0);
                if (bmc_files_link_burst(epoch, file_window, BMC_STM_HEADER_SIZE, stm_reply, &reply_len) != ESP_OK ||
                    !stm_check_reply(stm_reply, reply_len, BMC_STM_POLL_ACK, &flags, &ack))
                    break;
            }
            if ((flags & BMC_STM_FLAG_ACK) && fd >= 0) {
                uint8_t ack_bytes[4];
                stm_put32(ack_bytes, ack);
                stream_sock_send(req, fd, ack_bytes, sizeof(ack_bytes));
            }
        }
    }

    portENTER_CRITICAL(&state_lock);
    display_owner = 0;
    stream_busy = false;
    portEXIT_CRITICAL(&state_lock);
    /* Returning ESP_FAIL closes the hijacked TCP socket instead of resuming HTTP keep-alive. */
    return ESP_FAIL;
}

static esp_err_t page(httpd_req_t *req)
{
    bool js = !strcmp(req->uri, "/ota.js");
    httpd_resp_set_type(req, js ? "application/javascript" : "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Referrer-Policy", "no-referrer");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    return httpd_resp_send(req, (const char *)(js ? js_start : html_start),
                           (js ? js_end - js_start : html_end - html_start));
}

static esp_err_t benchmark(httpd_req_t *req, uint32_t epoch)
{
    if (!req->content_len || req->content_len > 256u * 1024u)
        return error_reply(req, "413 Payload Too Large", "{\"error\":\"benchmark_size\"}");
    uint8_t scratch[1024];
    size_t received = 0;
    size_t remaining = req->content_len;
    uint32_t crc = 0;
    while (received < req->content_len) {
        size_t count = req->content_len - received;
        if (count > sizeof(scratch)) count = sizeof(scratch);
        if (!bmc_link_session_valid(epoch)) return error_reply(req, "401 Unauthorized", "{\"error\":\"expired\"}");
        if (!receive_body(req, scratch, count, &remaining, epoch, "bench_rx")) {
            if (!bmc_link_session_valid(epoch))
                return error_reply(req, "401 Unauthorized", "{\"error\":\"expired\"}");
            return error_reply(req, "400 Bad Request", "{\"error\":\"body_truncated\"}");
        }
        if (!bmc_link_session_valid(epoch)) return error_reply(req, "401 Unauthorized", "{\"error\":\"expired\"}");
        crc = esp_rom_crc32_le(crc, scratch, count);
        received += count;
    }
    char response[80];
    snprintf(response, sizeof(response), "{\"bytes\":%lu,\"crc32\":%lu}",
             (unsigned long)received, (unsigned long)crc);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, response);
}

#define OTA_HTTP_FAST_BATCH 128u

static esp_err_t ota_fast_data(httpd_req_t *req, uint32_t epoch,
                               app_ota_frame_t *frames, size_t capacity)
{
    app_ota_status_t status = {0};
    size_t remaining = req->content_len - APP_OTA_SIZE;
    size_t loaded = 1;
    do {
        size_t count = loaded + remaining / APP_OTA_SIZE;
        if (count > capacity) count = capacity;
        if (!receive_body(req, (uint8_t *)(frames + loaded), (count - loaded) * APP_OTA_SIZE,
                          &remaining, epoch, "ota_rx"))
            return error_reply(req, "400 Bad Request", "{\"error\":\"body_truncated\"}");
        if (!bmc_link_session_valid(epoch))
            return error_reply(req, "401 Unauthorized", "{\"error\":\"expired\"}");
        esp_err_t err = app_ota_fast_submit(frames, count, &status);
        if (err == ESP_ERR_TIMEOUT)
            return error_reply(req, "504 Gateway Timeout", "{\"error\":\"device_ack_timeout\"}");
        if (err == ESP_FAIL && status.error)
            return error_reply(req, "502 Bad Gateway", "{\"error\":\"device_nack\"}");
        if (err != ESP_OK)
            return error_reply(req, "409 Conflict", "{\"error\":\"frame_rejected\"}");
        loaded = 0;
    } while (remaining);
    httpd_resp_set_hdr(req, "X-Epass-OTA-Transport", "burst");
    httpd_resp_set_type(req, "application/octet-stream");
    return httpd_resp_send(req, (const char *)&status, sizeof(status));
}

static esp_err_t ota_stream(httpd_req_t *req, uint32_t epoch)
{
    bool fast = app_ota_fast_available();
    size_t limit = fast ? OTA_HTTP_FAST_BATCH : 16u;
    if (!req->content_len || req->content_len % APP_OTA_SIZE || req->content_len > limit * APP_OTA_SIZE)
        return error_reply(req, "413 Payload Too Large", "{\"error\":\"frame_size\"}");
    app_ota_frame_t *frame;
    if (app_ota_http_acquire(&frame) != ESP_OK)
        return error_reply(req, "409 Conflict", "{\"error\":\"upload_busy\"}");
    size_t prefetched = 0;
    if (fast) {
        /* The HTTP server handles one request at a time; its file workspace
         * can hold complete DATA frames for the duration of each SPI burst. */
        size_t capacity = FILE_HTTP_WINDOW(file_burst_size) / APP_OTA_SIZE;
        if (capacity > APP_OTA_FAST_MAX) capacity = APP_OTA_FAST_MAX;
        size_t remaining = req->content_len;
        if (!receive_body(req, file_window, APP_OTA_SIZE, &remaining, epoch, "ota_rx")) {
            app_ota_http_release();
            return error_reply(req, "400 Bad Request", "{\"error\":\"body_truncated\"}");
        }
        app_ota_frame_t *first = (app_ota_frame_t *)file_window;
        if (first->op == 11) {
            esp_err_t err = ota_fast_data(req, epoch, first, capacity);
            app_ota_http_release();
            return err;
        }
        if (req->content_len > 16u * APP_OTA_SIZE) {
            app_ota_http_release();
            return error_reply(req, "400 Bad Request", "{\"error\":\"frame_sequence\"}");
        }
        memcpy(frame, first, APP_OTA_SIZE);
        prefetched = APP_OTA_SIZE;
    }
    app_ota_status_t status;
    uint32_t session = 0, previous_seq = 0;
    const char *failure_status = NULL, *failure_body = NULL;
    for (size_t offset = 0; offset < req->content_len; offset += APP_OTA_SIZE) {
        size_t remaining = req->content_len - offset - prefetched;
        if (!receive_body(req, (uint8_t *)frame + prefetched, APP_OTA_SIZE - prefetched,
                          &remaining, epoch, "ota_rx")) {
            failure_status = "400 Bad Request"; failure_body = "{\"error\":\"body_truncated\"}"; break;
        }
        prefetched = 0;
        if (!bmc_link_session_valid(epoch)) {
            failure_status = "401 Unauthorized"; failure_body = "{\"error\":\"expired\"}"; break;
        }
        if (offset && (frame->session != session || previous_seq == UINT32_MAX || frame->seq != previous_seq + 1)) {
            failure_status = "409 Conflict"; failure_body = "{\"error\":\"frame_sequence\"}"; break;
        }
        session = frame->session;
        previous_seq = frame->seq;
        submit_args_t submission = {.frame = (const uint8_t *)frame, .epoch = epoch};
        if (bmc_wifi_apply(submit_under_power, &submission) != ESP_OK) {
            failure_status = "409 Conflict"; failure_body = "{\"error\":\"frame_rejected\"}"; break;
        }
        TickType_t started = xTaskGetTickCount();
        bool truncated = false;
        for (;;) {
            if (!bmc_link_session_valid(epoch)) {
                failure_status = "401 Unauthorized"; failure_body = "{\"error\":\"expired\"}"; break;
            }
            app_ota_get_status(&status);
            if (status.error || status.state == 5) {
                failure_status = "502 Bad Gateway"; failure_body = "{\"error\":\"device_nack\"}"; break;
            }
            if (status.session == session && status.acknowledged_seq == previous_seq && (status.state == 3 || status.state == 4)) {
                break;
            }
            if (xTaskGetTickCount() - started >= pdMS_TO_TICKS(30000)) {
                failure_status = "504 Gateway Timeout"; failure_body = "{\"error\":\"device_ack_timeout\"}"; break;
            }
            /* The submitted frame now lives in an outgoing slot. Only its ACK can
             * release credit to publish the next frame, even if HTTP has filled it. */
            if (remaining && prefetched < APP_OTA_SIZE && !truncated) {
                size_t want = APP_OTA_SIZE - prefetched;
                int n = httpd_req_recv(req, (char *)frame + prefetched, want);
                if (n > 0 && (size_t)n <= want) {
                    prefetched += n;
                } else if (n != HTTPD_SOCK_ERR_TIMEOUT) {
                    file_failed("ota_rx", n, n < 0 ? errno : 0, remaining - prefetched);
                    truncated = true;
                }
            } else {
                app_ota_wait_status(100);
            }
        }
        if (failure_status) break;
        if (truncated) {
            failure_status = "400 Bad Request"; failure_body = "{\"error\":\"body_truncated\"}"; break;
        }
    }
    app_ota_http_release();
    if (failure_status) return error_reply(req, failure_status, failure_body);
    httpd_resp_set_type(req, "application/octet-stream");
    return httpd_resp_send(req, (const char *)&status, sizeof(status));
}

struct logo_upload {
    httpd_req_t *req;
    uint32_t epoch;
};

static bool receive_logo(void *ctx, uint8_t *data, size_t size)
{
    struct logo_upload *upload = ctx;
    while (size && bmc_link_session_valid(upload->epoch)) {
        int n = httpd_req_recv(upload->req, (char *)data, size);
        if (n <= 0 || (size_t)n > size) return false;
        data += n;
        size -= n;
    }
    return !size && bmc_link_session_valid(upload->epoch);
}

static esp_err_t logo_http(httpd_req_t *req, uint32_t epoch)
{
    esp_err_t err = ESP_OK;
    struct logo_upload upload = {.req = req, .epoch = epoch};
    if (req->method == HTTP_PUT) {
        if (!req->content_len || req->content_len > BOOT_LOGO_MAX)
            return error_reply(req, "400 Bad Request", "{\"error\":\"logo_size\"}");
        err = boot_logo_set(req->content_len, receive_logo, &upload);
    } else if (req->method == HTTP_DELETE) {
        if (req->content_len) return error_reply(req, "400 Bad Request", "{\"error\":\"unexpected_body\"}");
        err = boot_logo_set(0, receive_logo, &upload);
    }
    if (!bmc_link_session_valid(epoch)) return error_reply(req, "401 Unauthorized", "{\"error\":\"expired\"}");
    if (err == ESP_ERR_INVALID_SIZE || err == ESP_ERR_INVALID_ARG || err == ESP_ERR_INVALID_CRC)
        return error_reply(req, "400 Bad Request", "{\"error\":\"invalid_logo\"}");
    boot_logo_info_t info;
    if (err != ESP_OK || boot_logo_get(&info) != ESP_OK)
        return error_reply(req, "409 Conflict", "{\"error\":\"logo_store_unavailable\"}");
    char json[200];
    snprintf(json, sizeof(json), "{\"source\":\"%s\",\"gzip_len\":%u,\"gzip_crc32\":%u,"
             "\"egon_len\":%u,\"egon_checksum\":%u,\"capacity\":%u}",
             info.gzip_len ? "custom" : "default", (unsigned)info.gzip_len, (unsigned)info.gzip_crc32,
             (unsigned)info.egon_len, (unsigned)info.egon_checksum, (unsigned)info.capacity);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

static esp_err_t pair_http(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (!cors_headers(req)) return error_reply(req, "403 Forbidden", "{\"error\":\"origin_not_allowed\"}");
    char body[192], type[48];
    static const char json[] = "application/json";
    if (!req->content_len || req->content_len >= sizeof(body) ||
        httpd_req_get_hdr_value_str(req, "Content-Type", type, sizeof(type)) != ESP_OK ||
        strncasecmp(type, json, sizeof(json) - 1) ||
        (type[sizeof(json) - 1] && type[sizeof(json) - 1] != ';'))
        return error_reply(req, "400 Bad Request", "{\"error\":\"invalid_request\"}");

    portENTER_CRITICAL(&state_lock);
    uint32_t epoch = generation;
    portEXIT_CRITICAL(&state_lock);
    uint64_t deadline = pairing_time() + 5000;
    for (size_t got = 0; got < req->content_len;) {
        if (!bmc_link_session_valid(epoch)) return ESP_FAIL;
        int n = httpd_req_recv(req, body + got, req->content_len - got);
        if (n <= 0 || pairing_time() >= deadline) return ESP_FAIL;
        got += n;
    }
    body[req->content_len] = 0;
    bmc_pair_request_t request;
    if (memchr(body, 0, req->content_len) || !bmc_pair_parse(body, &request))
        return error_reply(req, "400 Bad Request", "{\"error\":\"invalid_request\"}");

    uint8_t random[BMC_PAIR_RANDOM_BYTES];
    char access[BMC_PAIR_SECRET_SIZE];
    esp_fill_random(random, sizeof(random));
    uint64_t now = pairing_time();
    portENTER_CRITICAL(&state_lock);
    bmc_pair_result_t result = BMC_PAIR_INVALID;
    if (active && ready && epoch == generation && *pair_identity)
        result = bmc_pair_redeem(&pairing, now, pair_identity, &request, random, access);
    portEXIT_CRITICAL(&state_lock);
    switch (result) {
    case BMC_PAIR_WRONG_DEVICE:
        return error_reply(req, "409 Conflict", "{\"error\":\"device_mismatch\"}");
    case BMC_PAIR_EXPIRED:
        return error_reply(req, "410 Gone", "{\"error\":\"ticket_expired\"}");
    case BMC_PAIR_USED:
        return error_reply(req, "410 Gone", "{\"error\":\"ticket_used\"}");
    case BMC_PAIR_INVALID:
        return error_reply(req, "403 Forbidden", "{\"error\":\"invalid_ticket\"}");
    case BMC_PAIR_OK:
        break;
    }
    char response[192];
    snprintf(response, sizeof(response), "{\"id\":\"%s\",\"access_token\":\"%s\","
             "\"expires_in\":%u,\"scopes\":[\"info\",\"display\"]}",
             request.id, access, BMC_PAIR_ACCESS_SECONDS);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, response);
}

#ifdef ESP_PLATFORM
static esp_err_t hotspot_proof(httpd_req_t *req)
{
    char challenge[33], input[64];
    if (httpd_req_get_hdr_value_str(req, "X-Epass-Challenge", challenge, sizeof(challenge)) != ESP_OK ||
        strlen(challenge) != 32 || strspn(challenge, "0123456789abcdef") != 32)
        return error_reply(req, "400 Bad Request", "{}");
    portENTER_CRITICAL(&state_lock);
    bool available = active && ready && strlen(token) == 32;
    memcpy(input, token, 32);
    portEXIT_CRITICAL(&state_lock);
    if (!available) return error_reply(req, "409 Conflict", "{}");
    memcpy(input + 32, challenge, 32);
    uint8_t digest[32];
    size_t length;
    if (psa_crypto_init() != PSA_SUCCESS || psa_hash_compute(PSA_ALG_SHA_256,
            (const uint8_t *)input, sizeof(input), digest, sizeof(digest), &length) != PSA_SUCCESS ||
        length != sizeof(digest)) return ESP_FAIL;
    char hex[65];
    for (unsigned i = 0; i < sizeof(digest); ++i) snprintf(hex + i * 2, 3, "%02x", digest[i]);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, hex);
}
#endif

static esp_err_t api(httpd_req_t *req)
{
    if (!cors_headers(req)) return error_reply(req, "403 Forbidden", "{\"error\":\"origin_not_allowed\"}");
    uint32_t epoch;
    wifi_access_t access = authorized(req, &epoch);
    if (access == WIFI_DENIED) return error_reply(req, "401 Unauthorized", "{\"error\":\"unauthorized\"}");
    if (access == WIFI_PAIRED && strcmp(req->uri, "/v1/status") && strcmp(req->uri, "/v1/stream/display"))
        return error_reply(req, "403 Forbidden", "{\"error\":\"insufficient_scope\"}");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (!strcmp(req->uri, "/v1/boot-logo")) return logo_http(req, epoch);
    /* HTTPD serializes handlers. Reuse the file window so RX and flash I/O
     * do not compete for an additional 4 KiB of contiguous internal RAM. */
    if (!strcmp(req->uri, "/v1/bmc/firmware")) return bmc_ota_http(req, epoch, file_window);
    if (!strcmp(req->uri, "/v1/capabilities")) {
        portENTER_CRITICAL(&state_lock);
        bool have_assets = assets != NULL;
        portEXIT_CRITICAL(&state_lock);
        char caps[240];
        snprintf(caps, sizeof(caps), "{\"protocol\":1,\"files\":true,\"files_batch\":16,\"files_burst_size\":%u,"
                 "\"display_stream\":true,\"devinfo\":true,\"reload_assets\":true,\"bmc_ota\":true,"
                 "\"ota_fast_batch\":%u,\"channels\":{\"ota\":true,\"assets\":%s}}",
                 (unsigned)file_burst_size, app_ota_fast_available() ? OTA_HTTP_FAST_BATCH : 16u,
                 have_assets ? "true" : "false");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, caps);
    }
    if (!strcmp(req->uri, "/v1/status")) {
        app_ota_status_t status;
        app_ota_get_status(&status);
        httpd_resp_set_type(req, "application/octet-stream");
        return httpd_resp_send(req, (const char *)&status, sizeof(status));
    }
    if (!strcmp(req->uri, "/v1/control")) {
        char command[88], response[256];
        if (!req->content_len || req->content_len >= sizeof(command))
            return error_reply(req, "400 Bad Request", "{\"error\":\"command_size\"}");
        size_t remaining = req->content_len;
        if (!receive_body(req, (uint8_t *)command, req->content_len, &remaining, epoch, "ctrl_rx")) return ESP_FAIL;
        command[req->content_len] = 0;
        bool combine = req->content_len == 87 && !strncmp(command, "ota-combine ", 12);
        if (strlen(command) != req->content_len || (!combine && req->content_len >= 32) ||
            (!combine && strcmp(command, "ota") && strcmp(command, "ota-finish") &&
            strcmp(command, "ota-bmc") && strcmp(command, "ota-reboot") && strcmp(command, "ota-status") &&
            strcmp(command, "ota-abort") && strcmp(command, "boot") && strcmp(command, "charger-status") &&
            strcmp(command, "charger-input 500") && strcmp(command, "charger-input 1000") &&
            strcmp(command, "time-status") && strncmp(command, "time ", 5) && strncmp(command, "date ", 5)))
            return error_reply(req, "400 Bad Request", "{\"error\":\"command_not_allowed\"}");
        if (!bmc_link_session_valid(epoch)) return error_reply(req, "401 Unauthorized", "{\"error\":\"expired\"}");
        esp_err_t err = bmc_debug_link_command(command, response, sizeof(response), epoch);
        if (err != ESP_OK) return error_reply(req, "409 Conflict", "{\"error\":\"control_failed\"}");
        char confirmed[sizeof(response) + 4];
        snprintf(confirmed, sizeof(confirmed), "OK %s", response);
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        return httpd_resp_sendstr(req, confirmed);
    }
    if (!strcmp(req->uri, "/v1/benchmark")) return benchmark(req, epoch);
    if (!strcmp(req->uri, "/v1/files")) return files_http(req, epoch);
    if (!strcmp(req->uri, "/v1/files/batch")) return files_batch_http(req, epoch);
    if (!strcmp(req->uri, "/v1/stream/display")) return stream_http(req, epoch, access == WIFI_ADMIN);
    if (!strcmp(req->uri, "/v1/channels/ota")) return ota_stream(req, epoch);
    portENTER_CRITICAL(&state_lock);
    bmc_link_channel_fn receiver = assets;
    portEXIT_CRITICAL(&state_lock);
    if (!receiver) return error_reply(req, "501 Not Implemented", "{\"error\":\"assets_unavailable\"}");
    if (!req->content_len || req->content_len > APP_OTA_SIZE)
        return error_reply(req, "413 Payload Too Large", "{\"error\":\"frame_size\"}");
    uint8_t *frame = malloc(APP_OTA_SIZE);
    if (!frame) return error_reply(req, "503 Service Unavailable", "{\"error\":\"memory\"}");
    size_t remaining = req->content_len;
    if (!receive_body(req, frame, req->content_len, &remaining, epoch, "asset_rx")) { free(frame); return ESP_FAIL; }
    if (!bmc_link_session_valid(epoch)) { free(frame); return error_reply(req, "401 Unauthorized", "{\"error\":\"expired\"}"); }
    uint8_t reply[256]; size_t length = sizeof(reply);
    esp_err_t err = receiver(frame, req->content_len, reply, &length);
    free(frame);
    if (err != ESP_OK || length > sizeof(reply)) return error_reply(req, "409 Conflict", "{\"error\":\"channel_failed\"}");
    httpd_resp_set_type(req, "application/octet-stream");
    return httpd_resp_send(req, (const char *)reply, length);
}

esp_err_t bmc_link_register_channel(const char *name, bmc_link_channel_fn receive)
{
    if (!name || strcmp(name, "assets")) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&state_lock);
    assets = receive;
    portEXIT_CRITICAL(&state_lock);
    return ESP_OK;
}

static esp_err_t options(httpd_req_t *req)
{
    if (!httpd_req_get_hdr_value_len(req, "Origin") || !cors_headers(req))
        return error_reply(req, "403 Forbidden", "{\"error\":\"origin_not_allowed\"}");
    char method[16];
    const char *expected = !strcmp(req->uri, "/v1/capabilities") ? "GET" : "POST";
    if (httpd_req_get_hdr_value_str(req, "Access-Control-Request-Method", method, sizeof(method)) != ESP_OK ||
        strcmp(method, expected))
        return error_reply(req, "405 Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", expected);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Authorization, Content-Type");
    httpd_resp_set_hdr(req, "Access-Control-Max-Age", "600");
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_sendstr(req, "");
}

static esp_err_t open_socket(httpd_handle_t server_handle, int socket_fd)
{
    (void)server_handle;
    const int nodelay = 0;
    return setsockopt(socket_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay)) == 0 ? ESP_OK : ESP_FAIL;
}

esp_err_t bmc_link_init(void)
{
    if (initialized) return ESP_OK;
    if (!commands) commands = xSemaphoreCreateMutex();
    if (!commands) return ESP_ERR_NO_MEM;
#ifdef ESP_PLATFORM
    if (!*pair_identity) {
        uint8_t mac[6];
        esp_err_t identity_error = esp_read_mac(mac, ESP_MAC_BT);
        if (identity_error != ESP_OK) return identity_error;
        snprintf(pair_identity, sizeof(pair_identity), "%02x%02x%02x%02x%02x%02x",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }
#endif
    esp_err_t err = ESP_OK;
    if (!netif_initialized) {
        err = esp_netif_init();
        if (err != ESP_OK) return err;
        netif_initialized = true;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
    if (!sta_netif) sta_netif = esp_netif_create_default_wifi_sta();
    if (!ap_netif) ap_netif = esp_netif_create_default_wifi_ap();
    if (!sta_netif || !ap_netif) { err = ESP_ERR_NO_MEM; goto fail_netif; }
    wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&config);
    if (err != ESP_OK) goto fail_netif;
    err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (err != ESP_OK) goto fail_wifi;
    err = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, event, NULL, &wifi_events);
    if (err != ESP_OK) goto fail_wifi;
    err = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, event, NULL, &ip_events);
    if (err != ESP_OK) goto fail_events;
    /* The larger window is worthwhile only in RTC RAM: internal DRAM is shared with Wi-Fi buffers. */
    file_burst_size = FILE_HTTP_BURST_SIZE;
    file_window = heap_caps_malloc(FILE_HTTP_WINDOW(file_burst_size), MALLOC_CAP_RTCRAM | MALLOC_CAP_8BIT);
    if (!file_window) {
        file_burst_size = FILE_HTTP_MIN_BURST;
        file_window = heap_caps_malloc_prefer(FILE_HTTP_WINDOW(file_burst_size), 2,
                                              MALLOC_CAP_RTCRAM | MALLOC_CAP_8BIT,
                                              MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (!file_window) {
        err = ESP_ERR_NO_MEM;
        file_failed("reserve", err, 0, FILE_HTTP_WINDOW(file_burst_size));
        goto fail_ip;
    }
    httpd_config_t http = HTTPD_DEFAULT_CONFIG();
    http.stack_size = 6144;
    http.max_open_sockets = 2;
    http.max_uri_handlers = 22;
    http.lru_purge_enable = true;
    http.recv_wait_timeout = 5;
    http.send_wait_timeout = 5;
    http.open_fn = open_socket;
    err = httpd_start(&server, &http);
    if (err != ESP_OK) goto fail_ip;
    const httpd_uri_t routes[] = {
#ifdef ESP_PLATFORM
        {.uri="/v1/hotspot-proof", .method=HTTP_GET, .handler=hotspot_proof},
#endif
        {.uri="/v1/boot-logo", .method=HTTP_GET, .handler=api},
        {.uri="/v1/boot-logo", .method=HTTP_PUT, .handler=api},
        {.uri="/v1/boot-logo", .method=HTTP_DELETE, .handler=api},
        {.uri="/", .method=HTTP_GET, .handler=page},
        {.uri="/ota.js", .method=HTTP_GET, .handler=page},
        {.uri="/v1/capabilities", .method=HTTP_GET, .handler=api},
        {.uri="/v1/benchmark", .method=HTTP_POST, .handler=api},
        {.uri="/v1/status", .method=HTTP_GET, .handler=api},
        {.uri="/v1/pair", .method=HTTP_POST, .handler=pair_http},
        {.uri="/v1/control", .method=HTTP_POST, .handler=api},
        {.uri="/v1/channels/ota", .method=HTTP_POST, .handler=api},
        {.uri="/v1/channels/assets", .method=HTTP_POST, .handler=api},
        {.uri="/v1/files", .method=HTTP_POST, .handler=api},
        {.uri="/v1/files/batch", .method=HTTP_POST, .handler=api},
        {.uri="/v1/stream/display", .method=HTTP_POST, .handler=api},
        {.uri="/v1/capabilities", .method=HTTP_OPTIONS, .handler=options},
        {.uri="/v1/files", .method=HTTP_OPTIONS, .handler=options},
        {.uri="/v1/files/batch", .method=HTTP_OPTIONS, .handler=options},
        {.uri="/v1/stream/display", .method=HTTP_OPTIONS, .handler=options},
        {.uri="/v1/bmc/firmware", .method=HTTP_GET, .handler=api},
        {.uri="/v1/bmc/firmware", .method=HTTP_POST, .handler=api},
    };
    for (unsigned i = 0; i < sizeof(routes)/sizeof(routes[0]); ++i) {
        err = httpd_register_uri_handler(server, &routes[i]);
        if (err != ESP_OK) { httpd_stop(server); server = NULL; goto fail_ip; }
    }
    initialized = true;
    return ESP_OK;
fail_ip:
    heap_caps_free(file_window);
    file_window = NULL;
    esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, ip_events);
fail_events:
    esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_events);
fail_wifi:
    esp_wifi_deinit();
fail_netif:
    if (sta_netif) esp_netif_destroy_default_wifi(sta_netif);
    if (ap_netif) esp_netif_destroy_default_wifi(ap_netif);
    sta_netif = ap_netif = NULL;
    return err;
}

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool utf8_valid(const uint8_t *text, size_t length)
{
    for (size_t i = 0; i < length;) {
        uint8_t lead = text[i++];
        if (lead < 0x80) continue;
        unsigned count;
        uint32_t value, minimum;
        if (lead >= 0xc2 && lead <= 0xdf) { count = 1; value = lead & 0x1f; minimum = 0x80; }
        else if (lead >= 0xe0 && lead <= 0xef) { count = 2; value = lead & 0x0f; minimum = 0x800; }
        else if (lead >= 0xf0 && lead <= 0xf4) { count = 3; value = lead & 7; minimum = 0x10000; }
        else return false;
        if (count > length - i) return false;
        while (count--) {
            uint8_t next = text[i++];
            if ((next & 0xc0) != 0x80) return false;
            value = (value << 6) | (next & 0x3f);
        }
        if (value < minimum || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff)) return false;
    }
    return true;
}

static int decode(const char *text, uint8_t *out, size_t capacity)
{
    size_t n = strlen(text);
    if (!n || n % 2 || n / 2 > capacity) return -1;
    for (size_t i = 0; i < n / 2; ++i) {
        int a = hex_digit(text[i * 2]), b = hex_digit(text[i * 2 + 1]);
        if (a < 0 || b < 0 || !(a || b)) return -1;
        out[i] = (uint8_t)((a << 4) | b);
    }
    return utf8_valid(out, n / 2) ? (int)(n / 2) : -1;
}

static void random_hex(char *out, size_t bytes)
{
    uint8_t value[16];
    esp_fill_random(value, bytes);
    for (size_t i = 0; i < bytes; ++i) sprintf(out + i * 2, "%02x", value[i]);
}

typedef struct { bool ap; wifi_config_t config; char session_token[33]; } start_args_t;

static esp_err_t owned_ap_credentials(wifi_config_t *config)
{
    uint8_t mac[6];
    esp_err_t err = esp_read_mac(mac, ESP_MAC_BT);
    if (err != ESP_OK) return err;
    snprintf((char *)config->ap.ssid, sizeof(config->ap.ssid), "ePass-%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    config->ap.ssid_len = strlen((char *)config->ap.ssid);
    nvs_handle_t store;
    err = nvs_open("bmc_wifi", NVS_READWRITE, &store);
    if (err != ESP_OK) return err;
    char *password = (char *)config->ap.password;
    size_t length = 17;
    err = nvs_get_str(store, "owned_ap_key", password, &length);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        random_hex(password, 8);
        err = nvs_set_str(store, "owned_ap_key", password);
        if (err == ESP_OK) err = nvs_commit(store);
    } else if (err == ESP_OK && (length != 17 || strspn(password, "0123456789abcdef") != 16)) {
        err = ESP_ERR_INVALID_STATE;
    }
    nvs_close(store);
    return err;
}

static void score_channel(unsigned scores[3], int channel, unsigned weight)
{
    if (channel < 1 || channel > 14) return;
    for (unsigned i = 0; i < 3; ++i) {
        int distance = abs(channel - (1 + (int)i * 5));
        if (distance < 5) scores[i] += weight * (5 - distance);
    }
}

static int active_scan(void)
{
    const wifi_scan_config_t scan = {.scan_type = WIFI_SCAN_TYPE_ACTIVE, .show_hidden = true,
                                     .scan_time = {.active = {.min = 15, .max = 35}, .passive = 35}};
    portENTER_CRITICAL(&state_lock);
    scan_records = -1;
    portEXIT_CRITICAL(&state_lock);
    if (esp_wifi_scan_start(&scan, false) != ESP_OK) return -1;

    TickType_t started = xTaskGetTickCount();
    int count;
    do {
        portENTER_CRITICAL(&state_lock);
        count = scan_records;
        portEXIT_CRITICAL(&state_lock);
        if (count >= 0) break;
        vTaskDelay(1);
    } while (xTaskGetTickCount() - started < pdMS_TO_TICKS(900));

    if (count < 0) esp_wifi_scan_stop();
    return count;
}

static esp_err_t scan_ap_channel(void *opaque)
{
    uint8_t *channel = opaque;
    int count = active_scan();
    if (count < 0) return ESP_FAIL;
    unsigned scores[3] = {0};
    for (int i = 0; i < count; ++i) {
        wifi_ap_record_t ap;
        if (esp_wifi_scan_get_ap_record(&ap) != ESP_OK) {
            count = 0;
            break;
        }
        /* Every visible BSS contributes. Strong signals and overlapping HT40 channels carry more weight. */
        int level = ((int)ap.rssi + 95) / 6;
        unsigned weight = 1u << (level < 0 ? 0 : level > 7 ? 7 : level);
        score_channel(scores, ap.primary, weight);
        if (ap.second == WIFI_SECOND_CHAN_ABOVE) score_channel(scores, ap.primary + 4, weight);
        if (ap.second == WIFI_SECOND_CHAN_BELOW) score_channel(scores, ap.primary - 4, weight);
    }
    esp_wifi_clear_ap_list();
    unsigned best = 0;
    if (count > 0)
        for (unsigned i = 1; i < 3; ++i)
            if (scores[i] < scores[best]) best = i;
    *channel = 1 + best * 5;
    return ESP_OK;
}

static esp_err_t scan_with_temporary_sta(esp_err_t (*scan)(void *), void *arg);

static uint8_t auto_ap_channel(void)
{
    static uint8_t cached;
    static TickType_t sampled;
    if (cached && xTaskGetTickCount() - sampled < pdMS_TO_TICKS(60000)) return cached;
    uint8_t channel = 1;
    scan_with_temporary_sta(scan_ap_channel, &channel);
    cached = channel;
    sampled = xTaskGetTickCount();
    return channel;
}

static esp_err_t scan_with_temporary_sta(esp_err_t (*scan)(void *), void *arg)
{
    esp_err_t error = esp_wifi_set_mode(WIFI_MODE_STA);
    if (error == ESP_OK) error = esp_wifi_start();
    if (error != ESP_OK) return error;
    error = scan(arg);
    esp_err_t stopped = esp_wifi_stop();
    return error != ESP_OK ? error : stopped;
}

static esp_err_t start_link(void *opaque)
{
    start_args_t *args = opaque;
    if (args->ap && !args->config.ap.channel) args->config.ap.channel = auto_ap_channel();
    esp_err_t err = esp_wifi_set_mode(args->ap ? WIFI_MODE_AP : WIFI_MODE_STA);
    if (err == ESP_OK) err = esp_wifi_set_config(args->ap ? WIFI_IF_AP : WIFI_IF_STA, &args->config);
    if (err == ESP_OK && args->ap) err = esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW20);
    if (err == ESP_OK && args->ap) err = esp_wifi_config_11b_rate(WIFI_IF_AP, true);
    if (err != ESP_OK) return err;
    portENTER_CRITICAL(&state_lock);
    ap_mode = args->ap;
    sta_phase = "join";
    sta_disconnect_reason = 0;
    active = true; ready = false; last_error = ESP_OK;
    memcpy(token, args->session_token, sizeof(token));
    memset(ssid, 0, sizeof(ssid));
    memcpy(ssid, args->ap ? args->config.ap.ssid : args->config.sta.ssid, 32);
    if (args->ap) memcpy(ap_password, args->config.ap.password, sizeof(ap_password));
    portEXIT_CRITICAL(&state_lock);
    err = esp_wifi_start();
    if (err != ESP_OK) { bmc_link_invalidate(); return err; }
    esp_wifi_set_ps(WIFI_PS_NONE);
#ifdef ESP_PLATFORM
    esp_coex_preference_set(ESP_COEX_PREFER_WIFI);
#endif
    return err;
}

static void status_json(char *response, size_t capacity)
{
    char escaped[193], name[33], address[16], secret[33], password[17];
    bool enabled, usable, ap, local;
    esp_err_t error;
    portENTER_CRITICAL(&state_lock);
    enabled = active; usable = ready; ap = ap_mode; error = last_error;
    local = active && local_owner;
    uint32_t managed_epoch = managed_epoch_locked();
    const char *phase = sta_phase;
    unsigned reason = sta_disconnect_reason;
    struct file_failure files = file_failure;
    memcpy(name, ssid, sizeof(name)); memcpy(address, ip, sizeof(address));
    memcpy(secret, token, sizeof(secret)); memcpy(password, ap_password, sizeof(password));
    portEXIT_CRITICAL(&state_lock);
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)name; *p; ++p) {
        if (*p < 32 || *p == '"' || *p == '\\') n += snprintf(escaped+n, sizeof(escaped)-n, "\\u%04x", *p);
        else escaped[n++] = *p;
    }
    escaped[n] = 0;
    char sta_diag[64] = "";
    if (enabled && !ap && !usable)
        snprintf(sta_diag, sizeof(sta_diag), ",\"sta_phase\":\"%s\",\"disconnect_reason\":%u", phase, reason);
    int used = snprintf(response, capacity,
        "{\"mode\":\"%s\",\"state\":\"%s\",\"ssid\":\"%s\",\"ip\":\"%s\",\"url\":\"%s%s\",\"token\":\"%s\",\"ap_password\":\"%s\",\"error\":%d,\"local\":%s,\"managed_epoch\":\"%08lx\"%s,\"heap_free\":%lu,\"heap_largest\":%lu,\"file_io\":[%lu,\"%s\",%d,%d,%u]}",
        enabled ? (ap ? "ap" : "sta") : "off", !enabled ? "off" : usable ? "ready" : error ? "error" : "connecting",
        escaped, usable ? address : "", usable ? "http://" : "", usable ? address : "",
        usable ? secret : "", enabled && ap ? password : "", (int)error, local ? "true" : "false", (unsigned long)managed_epoch, sta_diag,
        (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
        (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
        (unsigned long)files.count, files.stage, files.code, files.socket_errno, (unsigned)files.remaining);
    if (used < 0 || (size_t)used >= capacity) {
        snprintf(response, capacity,
            "{\"mode\":\"%s\",\"state\":\"%s\",\"ssid\":\"%s\",\"ip\":\"%s\",\"url\":\"%s%s\",\"token\":\"%s\",\"ap_password\":\"%s\",\"error\":%d,\"local\":%s,\"managed_epoch\":\"%08lx\"}",
            enabled ? (ap ? "ap" : "sta") : "off", !enabled ? "off" : usable ? "ready" : error ? "error" : "connecting",
            escaped, usable ? address : "", usable ? "http://" : "", usable ? address : "",
            usable ? secret : "", enabled && ap ? password : "", (int)error, local ? "true" : "false", (unsigned long)managed_epoch);
    }
}

static esp_err_t stop_link(void)
{
    bmc_link_invalidate();
    esp_err_t err = initialized ? bmc_wifi_stop() : ESP_OK;
    retry_stop = err != ESP_OK;
    stop_attempt = xTaskGetTickCount();
    if (retry_stop) {
        portENTER_CRITICAL(&state_lock);
        last_error = err;
        portEXIT_CRITICAL(&state_lock);
    }
#ifdef ESP_PLATFORM
    esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
#endif
    return err;
}

void bmc_link_poll_owner(uint32_t connected)
{
    TickType_t now = xTaskGetTickCount();
    portENTER_CRITICAL(&state_lock);
    if (borrower != connected) borrower = 0;
    bool matches = ap_owner && active && ap_mode && ap_owner_epoch == generation;
    if (!matches || connected == ap_owner) {
        owner_missing = false;
    } else if (!owner_missing) {
        owner_missing = true;
        owner_missing_since = now;
    }
    uint32_t candidate = ap_owner;
    uint32_t epoch = generation;
    bool expired = owner_missing && now - owner_missing_since >= pdMS_TO_TICKS(20000);
    portEXIT_CRITICAL(&state_lock);
    if (!commands || xSemaphoreTake(commands, 0) != pdTRUE) return;
    bool retry = retry_stop && xTaskGetTickCount() - stop_attempt >= pdMS_TO_TICKS(1000);
    /* A user or a new BLE owner may have replaced the AP while this task was acquiring commands. */
    portENTER_CRITICAL(&state_lock);
    bool stop = (retry && !active) || (expired && owner_missing && active && ap_mode &&
                ap_owner == candidate && ap_owner_epoch == epoch && generation == epoch);
    portEXIT_CRITICAL(&state_lock);
    if (stop) {
        esp_err_t err = stop_link();
        if (err != ESP_OK) ESP_LOGW("bmc_wifi", "orphan AP stop failed: %s", esp_err_to_name(err));
    }
    xSemaphoreGive(commands);
}

esp_err_t bmc_link_ble_command(uint32_t owner, const char *cmd, char *response, size_t capacity)
{
    /* Encrypted BLE leaves 487 bytes after its reply prefix. */
    if (!cmd || !response || capacity < 448) return ESP_ERR_INVALID_ARG;
    uint8_t preferred_channel = 0;
    if (!strncmp(cmd, "wifi-ap-owned ", 14)) {
        const char *channel = cmd + 14;
        if (channel[0] >= '1' && channel[0] <= '9' && !channel[1])
            preferred_channel = channel[0] - '0';
        else if (!strcmp(channel, "10")) preferred_channel = 10;
        else if (!strcmp(channel, "11")) preferred_channel = 11;
        else return ESP_ERR_INVALID_ARG;
    }
    bool takeover = !strncmp(cmd, "wifi-ap-take ", 13);
    bool acquire = preferred_channel || !strcmp(cmd, "wifi-ap-owned") || takeover;
    bool release = !strcmp(cmd, "wifi-stop-owned");
    if ((acquire || release) && !owner) return ESP_ERR_INVALID_ARG;
    if (!commands) commands = xSemaphoreCreateMutex();
    if (!commands) return ESP_ERR_NO_MEM;
    xSemaphoreTake(commands, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    bool local = !strcmp(cmd, "net-ap") || !strncmp(cmd, "net-sta ", 8);
    if (!strcmp(cmd, "wifi-status")) goto done;
    if (owner && (!strncmp(cmd, "wifi-use ", 9) || !strcmp(cmd, "wifi-return"))) {
        portENTER_CRITICAL(&state_lock);
        if (!strcmp(cmd, "wifi-return")) {
            if (borrower == owner) borrower = 0;
        } else if (active && ready && local_owner && !strcmp(token, cmd + 9) &&
                   (!borrower || borrower == owner)) {
            borrower = owner;
        } else err = ESP_ERR_INVALID_STATE;
        portEXIT_CRITICAL(&state_lock);
        goto done;
    }
    if (takeover) {
        portENTER_CRITICAL(&state_lock);
        bool matches = active && local_owner && !strcmp(token, cmd + 13) &&
                       (!borrower || borrower == owner);
        portEXIT_CRITICAL(&state_lock);
        if (!matches || bmc_files_stream_session()) { err = ESP_ERR_INVALID_STATE; goto done; }
        err = stop_link();
        if (err != ESP_OK) goto done;
    }
    if (!strncmp(cmd, "net-drop ", 9)) {
        portENTER_CRITICAL(&state_lock);
        bool mine = active && local_owner && !strcmp(token, cmd + 9);
        bool in_use = mine && borrower && ready;
        portEXIT_CRITICAL(&state_lock);
        if (in_use) {
            snprintf(response, capacity, "error %d", EBUSY);
            xSemaphoreGive(commands);
            return ESP_ERR_INVALID_STATE;
        }
        if (mine) err = stop_link();
        if (err == ESP_OK) snprintf(response, capacity, "ok");
        else snprintf(response, capacity, "error %d", EIO);
        xSemaphoreGive(commands);
        return err;
    }
    if (release || !strcmp(cmd, "wifi-stop")) {
        portENTER_CRITICAL(&state_lock);
        bool mine = active && ap_mode && ap_owner == owner && ap_owner_epoch == generation;
        portEXIT_CRITICAL(&state_lock);
        if (!release || mine) err = stop_link();
        goto done;
    }
    portENTER_CRITICAL(&state_lock);
    bool busy = active && (local || local_owner);
    portEXIT_CRITICAL(&state_lock);
    int blocked = busy ? EBUSY : 0;
#ifdef ESP_PLATFORM
    if (bmc_flight_mode()) blocked = EPERM;
#endif
    if (blocked) {
        if (local) snprintf(response, capacity, "error %d", blocked);
        else status_json(response, capacity);
        xSemaphoreGive(commands);
        return ESP_ERR_INVALID_STATE;
    }
    if (acquire) {
        portENTER_CRITICAL(&state_lock);
        bool reuse = active && ap_mode && (ready || (ap_owner == owner && ap_owner_epoch == generation));
        if (reuse) {
            ap_owner = owner;
            ap_owner_epoch = generation;
            owner_missing = false;
        }
        portEXIT_CRITICAL(&state_lock);
        if (reuse) goto done;
        cmd = "wifi-ap";
    }
    start_args_t args = {0};
    args.ap = !strcmp(cmd, "net-ap") || !strcmp(cmd, "wifi-ap") || !strncmp(cmd, "wifi-ap ", 8);
    if (args.ap) {
        if (!local && cmd[7]) {
            if (!strcmp(cmd + 8, "1")) args.config.ap.channel = 1;
            else if (!strcmp(cmd + 8, "6")) args.config.ap.channel = 6;
            else if (!strcmp(cmd + 8, "11")) args.config.ap.channel = 11;
            else { err = ESP_ERR_INVALID_ARG; goto done; }
        }
        if (acquire) {
            args.config.ap.channel = preferred_channel;
            err = owned_ap_credentials(&args.config);
            if (err != ESP_OK) goto done;
        } else {
            char suffix[9]; random_hex(suffix, 4);
            snprintf((char *)args.config.ap.ssid, sizeof(args.config.ap.ssid), "ePass-%s", suffix);
            random_hex((char *)args.config.ap.password, 8);
            args.config.ap.ssid_len = strlen((char *)args.config.ap.ssid);
        }
        args.config.ap.authmode = WIFI_AUTH_WPA2_PSK;
        /* 本地服务可同时接电脑和手机，BLE 管理专用热点仍限一台终端。 */
        args.config.ap.max_connection = local ? 2 : 1;
    } else if (local || !strncmp(cmd, "wifi-sta ", 9)) {
        char network[65], password[127], extra;
        if (sscanf(cmd + (local ? 8 : 9), "%64s %126s %c", network, password, &extra) != 2 ||
            decode(network, args.config.sta.ssid, 32) < 1 ||
            (strcmp(password, "-") && decode(password, args.config.sta.password, 63) < 0)) {
            err = ESP_ERR_INVALID_ARG; goto done;
        }
        if (strcmp(password, "-") && strlen((char *)args.config.sta.password) < 8) {
            err = ESP_ERR_INVALID_ARG; goto done;
        }
        args.config.sta.threshold.authmode = WIFI_AUTH_OPEN;
        // 同名 AP 的首个扫描结果可能很弱；让驱动比较候选并在尝试下一项前重发。
        args.config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
        args.config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
        args.config.sta.failure_retry_cnt = 2;
    } else { err = ESP_ERR_INVALID_ARG; goto done; }
    if (!bmc_mainsys_enabled()) { err = ESP_ERR_INVALID_STATE; goto done; }
    err = bmc_link_init();
    if (err == ESP_OK) {
        err = bmc_wifi_stop();
        retry_stop = err != ESP_OK;
        stop_attempt = xTaskGetTickCount();
    }
    if (err == ESP_OK) {
        random_hex(args.session_token, 16);
        err = bmc_wifi_apply(start_link, &args);
        if (err == ESP_OK && acquire) {
            portENTER_CRITICAL(&state_lock);
            if (active && ap_mode) {
                ap_owner = owner;
                ap_owner_epoch = generation;
                owner_missing = false;
            } else err = ESP_ERR_INVALID_STATE;
            portEXIT_CRITICAL(&state_lock);
        }
    }
    if (local && err == ESP_OK) {
        portENTER_CRITICAL(&state_lock);
        local_owner = active && !strcmp(token, args.session_token);
        if (!local_owner) err = ESP_ERR_INVALID_STATE;
        portEXIT_CRITICAL(&state_lock);
        if (err == ESP_OK) snprintf(response, capacity, "lease %s", args.session_token);
    }
    memset(&args, 0, sizeof(args));
done:
    if (err != ESP_OK) { portENTER_CRITICAL(&state_lock); last_error = err; portEXIT_CRITICAL(&state_lock); }
    if (!local) status_json(response, capacity);
    else if (err != ESP_OK) snprintf(response, capacity, "error %d", EIO);
    xSemaphoreGive(commands);
    return err;
}

esp_err_t bmc_link_command(const char *cmd, char *response, size_t capacity)
{
    return bmc_link_ble_command(0, cmd, response, capacity);
}

#ifdef ESP_PLATFORM
static void encode_hex(const uint8_t *bytes, size_t length, char *out)
{
    const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < length; ++i) {
        out[2 * i] = digits[bytes[i] >> 4];
        out[2 * i + 1] = digits[bytes[i] & 15];
    }
    out[2 * length] = 0;
}

static void network_info(char *response, size_t capacity)
{
    char name[65], address[23], secret[33], password[17];
    portENTER_CRITICAL(&state_lock);
    unsigned mode = active ? ap_mode ? 1 : 2 : 0;
    unsigned state = active ? ready ? 2 : last_error ? 3 : 1 : 0;
    int error = last_error;
    unsigned epoch = generation;
    encode_hex((const uint8_t *)ssid, mode ? strlen(ssid) : 0, name);
    snprintf(address, sizeof(address), "%s%s", ready ? "http://" : "", ready ? ip : "-");
    memcpy(secret, token, sizeof(secret));
    memcpy(password, ap_password, sizeof(password));
    portEXIT_CRITICAL(&state_lock);
    snprintf(response, capacity, "wifi %u %u %d %s %s %s %s %u", mode, state, error,
             *name ? name : "-", address, state == 2 ? secret : "-",
             mode == 1 ? password : "-", epoch);
}

static bool private_address(const char *address)
{
    unsigned a, b, c, d;
    char tail;
    if (sscanf(address, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) != 4 ||
        a > 255 || b > 255 || c > 255 || d > 255) return false;
    return a == 10 || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168);
}

static void network_pair(char *response, size_t capacity)
{
    uint8_t random[BMC_PAIR_RANDOM_BYTES];
    char name[33], address[16], ticket[BMC_PAIR_SECRET_SIZE], password[17];
    esp_fill_random(random, sizeof(random));
    uint64_t now = pairing_time();
    portENTER_CRITICAL(&state_lock);
    bool connected = active && ready && *pair_identity;
    bool ap = ap_mode;
    memcpy(address, ip, sizeof(address));
    memcpy(name, ssid, sizeof(name));
    memcpy(password, ap_password, sizeof(password));
    uint32_t epoch = generation;
    portEXIT_CRITICAL(&state_lock);
    int error = connected ? (private_address(address) ? 0 : EADDRNOTAVAIL) : ENETDOWN;
    if (!error) {
        portENTER_CRITICAL(&state_lock);
        if (active && ready && generation == epoch) {
            bmc_pair_issue(&pairing, now, random);
            memcpy(ticket, pairing.ticket.secret, sizeof(ticket));
        } else error = ENETDOWN;
        portEXIT_CRITICAL(&state_lock);
    }
    if (error) {
        snprintf(response, capacity, "error %d", error);
        return;
    }
    char escaped[65];
    encode_hex((const uint8_t *)name, strlen(name), escaped);
    snprintf(response, capacity, "pair %s %s http://%s %s %s %s", ap ? "ap" : "sta",
             pair_identity, address, ticket, *escaped ? escaped : "-", ap ? password : "-");
}

struct network_scan {
    char *response;
    size_t capacity;
    bool temporary;
};

static esp_err_t network_scan(void *opaque)
{
    struct network_scan *scan = opaque;
    const wifi_scan_config_t config = {
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time = {.active = {.min = 25, .max = 90}, .passive = 90},
        .home_chan_dwell_time = 30,
    };
    esp_err_t rc = esp_wifi_scan_start(&config, true);
    if (rc != ESP_OK) return rc;
    uint16_t count = 0;
    rc = esp_wifi_scan_get_ap_num(&count);
    if (rc != ESP_OK) {
        esp_wifi_clear_ap_list();
        return rc;
    }
    size_t used = snprintf(scan->response, scan->capacity, "scan");
    for (int i = 0, added = 0; i < count && added < 12; ++i) {
        wifi_ap_record_t ap;
        if (esp_wifi_scan_get_ap_record(&ap) != ESP_OK) break;
        size_t length = strnlen((const char *)ap.ssid, 32);
        if (!length || !utf8_valid(ap.ssid, length)) continue;
        char name[65];
        encode_hex(ap.ssid, length, name);
        int written = snprintf(scan->response + used, scan->capacity - used,
                               "\n%d %d %s", (int)ap.rssi, ap.authmode != WIFI_AUTH_OPEN, name);
        if (written < 0 || (size_t)written >= scan->capacity - used) {
            esp_wifi_clear_ap_list();
            return ESP_ERR_NO_MEM;
        }
        used += written;
        ++added;
    }
    esp_wifi_clear_ap_list();
    return ESP_OK;
}

static esp_err_t scan_under_power(void *opaque)
{
    const struct network_scan *scan = opaque;
    return scan->temporary ? scan_with_temporary_sta(network_scan, opaque) : network_scan(opaque);
}

esp_err_t bmc_link_network_command(const char *cmd, char *response, size_t capacity)
{
    bool reserved = bmc_debug_network_reserved() || bmc_files_stream_session();
    if (!strcmp(cmd, "net-session")) {
        portENTER_CRITICAL(&state_lock);
        unsigned mode = !active ? 0 : ap_mode ? 1 : 2;
        unsigned state = !active ? 0 : ready ? 2 : last_error ? 3 : 1;
        unsigned flags = (local_owner ? 1u : 0) | (borrower ? 2u : 0);
        unsigned epoch = generation;
        portEXIT_CRITICAL(&state_lock);
        if (bmc_flight_mode()) flags |= 4;
        if (reserved) flags |= 8;
        snprintf(response, capacity, "session %u %u %u %u", mode, state, flags, epoch);
        return ESP_OK;
    }
    if (!strcmp(cmd, "net-radio")) {
        unsigned flags = ble_debug_radio_flags();
        char local[33] = "";
        portENTER_CRITICAL(&state_lock);
        if (active) flags |= ap_mode ? 4u : 8u;
        if (active && local_owner) memcpy(local, token, sizeof(local));
        portEXIT_CRITICAL(&state_lock);
        if (bmc_flight_mode()) flags |= 16u;
        snprintf(response, capacity, "radio %u %s", flags, *local ? local : "-");
        return ESP_OK;
    }
    if (reserved && (!strcmp(cmd, "net-ap") || !strncmp(cmd, "net-sta ", 8) ||
                     !strcmp(cmd, "net-scan") || !strncmp(cmd, "net-get ", 8))) {
        snprintf(response, capacity, "error %d", EBUSY);
        return ESP_OK;
    }
    if (!strcmp(cmd, "net-ap") || !strncmp(cmd, "net-sta ", 8) || !strncmp(cmd, "net-drop ", 9)) {
        esp_err_t err = bmc_link_command(cmd, response, capacity);
        return err == ESP_OK || !strncmp(response, "error ", 6) ? ESP_OK : err;
    }
    if (!strcmp(cmd, "net-info")) {
        network_info(response, capacity);
        return ESP_OK;
    }
    if (!strcmp(cmd, "net-pair")) {
        network_pair(response, capacity);
        return ESP_OK;
    }
    if (!commands) commands = xSemaphoreCreateMutex();
    if (!commands) return ESP_ERR_NO_MEM;
    xSemaphoreTake(commands, portMAX_DELAY);
    portENTER_CRITICAL(&state_lock);
    bool on = active, ap = ap_mode, connected = ready;
    char lease[33] = {0};
    char local_ip[sizeof(ip)];
    memcpy(local_ip, ip, sizeof(ip));
    if (active && ready && local_owner) memcpy(lease, token, sizeof(lease));
    uint32_t epoch = generation;
    portEXIT_CRITICAL(&state_lock);
    if (!strcmp(cmd, "net-flight 1") || !strcmp(cmd, "net-flight 0")) {
        bool enable = cmd[11] == '1';
        esp_err_t err = bmc_set_flight_mode(enable);
        if (err == ESP_OK && enable) {
            ble_debug_disconnect_current();
            err = stop_link();
        }
        if (err == ESP_OK) snprintf(response, capacity, "ok");
        else snprintf(response, capacity, "error %d", EIO);
    } else if (bmc_flight_mode()) {
        snprintf(response, capacity, "error %d", EPERM);
    } else if (!strncmp(cmd, "net-tcp ", 8)) {
        if (reserved && !(strlen(cmd) == 22 && !strcmp(cmd + 16, " close")))
            snprintf(response, capacity, "error %d", EBUSY);
        else bmc_tcp_command(cmd + 8, response, capacity, epoch, lease, local_ip);
    } else if (!strcmp(cmd, "net-scan")) {
        struct network_scan request = {response, capacity, !on};
        if ((on && (ap || !connected)) || bmc_files_stream_session())
            snprintf(response, capacity, "error %d", EBUSY);
        else if (bmc_link_init() != ESP_OK || bmc_wifi_apply(scan_under_power, &request) != ESP_OK)
            snprintf(response, capacity, "error %d", EIO);
    } else {
        bmc_net_http_command(cmd, response, capacity, connected, epoch);
    }
    xSemaphoreGive(commands);
    return ESP_OK;
}
#endif
