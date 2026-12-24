#include "bmc_net_http.h"
#include "bmc_files.h"
#include "bmc_link.h"
#include "esp_http_client.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { BODY_LIMIT = 4096, READ_CHUNK = 384, TIMEOUT_MS = 8000 };

struct http_request {
    uint32_t epoch;
    bool pending, abandoned;
    int status, error;
    size_t length;
    char url[193];
    uint8_t body[BODY_LIMIT + 1];
};

static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static struct http_request *job;
/* Leave room for one replacement without an unbounded stack/body backlog. */
static unsigned draining;

static bool request_cancelled(struct http_request *request)
{
    portENTER_CRITICAL(&lock);
    bool cancelled = request->abandoned;
    portEXIT_CRITICAL(&lock);
    return cancelled || !bmc_link_session_valid(request->epoch);
}

static int get_response(struct http_request *request)
{
    if (request_cancelled(request)) return ECANCELED;
    const esp_http_client_config_t config = {
        .url = request->url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = 3500,
        .buffer_size = 1024,
        .disable_auto_redirect = true,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return ENOMEM;
    int error = EIO;
    int64_t deadline = esp_timer_get_time() + TIMEOUT_MS * 1000;
    if (esp_http_client_open(client, 0) != ESP_OK) goto done;
    if (request_cancelled(request)) { error = ECANCELED; goto done; }
    int64_t headers = esp_http_client_fetch_headers(client);
    if (headers < 0) {
        if (headers == -ESP_ERR_HTTP_EAGAIN) error = ETIMEDOUT;
        goto done;
    }
    request->status = esp_http_client_get_status_code(client);
    while (request->length < sizeof(request->body)) {
        if (request_cancelled(request)) { error = ECANCELED; goto done; }
        if (esp_timer_get_time() >= deadline) { error = ETIMEDOUT; goto done; }
        int n = esp_http_client_read(client, (char *)request->body + request->length,
                                     sizeof(request->body) - request->length);
        if (n == -ESP_ERR_HTTP_EAGAIN) continue;
        if (n < 0) goto done;
        if (!n) {
            if (esp_http_client_is_complete_data_received(client)) error = 0;
            goto done;
        }
        request->length += n;
    }
    error = 0;
done:
    if (error == EIO) {
        int transport_error = esp_http_client_get_errno(client);
        if (transport_error > 0 && transport_error <= 4095) error = transport_error;
    }
    esp_http_client_cleanup(client);
    return error;
}

static void request_task(void *opaque)
{
    struct http_request *request = opaque;
    request->error = get_response(request);
    portENTER_CRITICAL(&lock);
    request->pending = false;
    bool abandoned = request->abandoned;
    if (abandoned) --draining;
    portEXIT_CRITICAL(&lock);
    if (abandoned) free(request);
    vTaskDelete(NULL);
}

static int start_request(const char *url, bool connected, uint32_t epoch)
{
    if (!connected) return ENETDOWN;
    if (bmc_files_stream_session()) return EBUSY;
    if (strncmp(url, "http://", 7) || !url[7] || strlen(url) >= sizeof(job->url) ||
        strpbrk(url, " \t\r\n")) return EINVAL;
    portENTER_CRITICAL(&lock);
    struct http_request *previous = job;
    bool busy = (previous && previous->pending) || draining >= 2;
    if (!busy) job = NULL;
    portEXIT_CRITICAL(&lock);
    if (busy) return EBUSY;
    free(previous);

    struct http_request *request = calloc(1, sizeof(*request));
    if (!request) return ENOMEM;
    request->pending = true;
    request->epoch = epoch;
    strcpy(request->url, url);
    portENTER_CRITICAL(&lock);
    job = request;
    portEXIT_CRITICAL(&lock);
    if (xTaskCreate(request_task, "net_http", 4096, request, 4, NULL) == pdPASS) return 0;
    portENTER_CRITICAL(&lock);
    job = NULL;
    portEXIT_CRITICAL(&lock);
    free(request);
    return ENOMEM;
}

static void release_request(void)
{
    portENTER_CRITICAL(&lock);
    struct http_request *request = job;
    job = NULL;
    if (request && request->pending) {
        request->abandoned = true;
        ++draining;
        request = NULL; /* The detached task owns this allocation now. */
    }
    portEXIT_CRITICAL(&lock);
    free(request);
}

void bmc_net_http_command(const char *cmd, char *reply, size_t capacity,
                          bool connected, uint32_t epoch)
{
    int error = 0;
    if (!strncmp(cmd, "net-get ", 8)) {
        error = start_request(cmd + 8, connected, epoch);
    } else if (!strcmp(cmd, "net-release")) {
        release_request();
    } else if (!strcmp(cmd, "net-result") || !strncmp(cmd, "net-read ", 9)) {
        portENTER_CRITICAL(&lock);
        struct http_request *request = job;
        if (!request || request->abandoned) error = ENOENT;
        else if (request->epoch != epoch || !connected) error = ENETDOWN;
        else if (request->pending) error = EAGAIN;
        else if (request->error) error = request->error;
        else if (!strcmp(cmd, "net-result")) {
            snprintf(reply, capacity, "http %d %u %u", request->status,
                     (unsigned)(request->length > BODY_LIMIT ? BODY_LIMIT : request->length),
                     request->length > BODY_LIMIT);
        } else {
            char *end;
            unsigned long offset = strtoul(cmd + 9, &end, 10);
            if (!cmd[9] || *end || offset >= BODY_LIMIT || offset >= request->length) {
                error = EINVAL;
            } else {
                static const char digits[] = "0123456789abcdef";
                size_t limit = request->length < BODY_LIMIT ? request->length : BODY_LIMIT;
                size_t count = limit - offset;
                if (count > READ_CHUNK) count = READ_CHUNK;
                if (2 * count + 1 > capacity) error = ENOBUFS;
                else {
                    for (size_t i = 0; i < count; ++i) {
                        uint8_t byte = request->body[offset + i];
                        reply[2 * i] = digits[byte >> 4];
                        reply[2 * i + 1] = digits[byte & 15];
                    }
                    reply[2 * count] = 0;
                }
            }
        }
        portEXIT_CRITICAL(&lock);
        if (!error) return;
    } else {
        error = EINVAL;
    }
    if (error) snprintf(reply, capacity, "error %d", error);
    else snprintf(reply, capacity, "ok");
}
