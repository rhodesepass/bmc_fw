#include "bmc_time.h"

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include "esp_attr.h"
#include "esp_random.h"
#include "esp_system.h"
#include "nvs.h"

enum { MIN_OFFSET = -720, MAX_OFFSET = 840, DEFAULT_OFFSET = 480 };
static const int64_t first_time = INT64_C(1577836800) - MAX_OFFSET * 60;
static const int64_t end_time = INT64_C(4102444800) - MIN_OFFSET * 60;
static RTC_NOINIT_ATTR struct {
    uint32_t revision;
    uint32_t inverse;
    int offset;
} retained_clock;
static bool automatic, automatic_saved;

void bmc_time_init(void)
{
    esp_reset_reason_t reason = esp_reset_reason();
    if (reason == ESP_RST_POWERON || reason == ESP_RST_BROWNOUT || reason == ESP_RST_PWR_GLITCH ||
        reason == ESP_RST_UNKNOWN)
        memset(&retained_clock, 0, sizeof(retained_clock));

    automatic = true;
    automatic_saved = false;
    nvs_handle_t nvs;
    if (nvs_open("bmc_time", NVS_READONLY, &nvs) == ESP_OK) {
        uint8_t value;
        if (nvs_get_u8(nvs, "automatic", &value) == ESP_OK && value <= 1) {
            automatic = value == 1;
            automatic_saved = true;
        }
        nvs_close(nvs);
    }
}

static esp_err_t set_automatic(bool enabled)
{
    if (automatic_saved && automatic == enabled) return ESP_OK;
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("bmc_time", NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(nvs, "automatic", enabled);
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    automatic_saved = err == ESP_OK;
    if (automatic_saved) automatic = enabled;
    return err;
}

static esp_err_t set_clock(const char *argument)
{
    if (*argument < '0' || *argument > '9') return ESP_ERR_INVALID_ARG;
    char *end;
    errno = 0;
    int64_t epoch = strtoll(argument, &end, 10);
    if (errno || *end != ' ' || epoch < first_time || epoch >= end_time)
        return ESP_ERR_INVALID_ARG;
    argument = end + 1;
    if ((*argument < '0' || *argument > '9') &&
        !(*argument == '-' && argument[1] >= '0' && argument[1] <= '9')) return ESP_ERR_INVALID_ARG;
    long offset = strtol(argument, &end, 10);
    if (errno || *end || offset < MIN_OFFSET || offset > MAX_OFFSET) return ESP_ERR_INVALID_ARG;

    struct timeval value = {.tv_sec = epoch};
    if (settimeofday(&value, NULL)) return ESP_FAIL;
    uint32_t next = esp_random();
    if (!next || next == retained_clock.revision) next = retained_clock.revision ^ UINT32_C(0x80000000);
    if (!next) next = 1;
    retained_clock.offset = offset;
    retained_clock.revision = next;
    retained_clock.inverse = ~next;
    return ESP_OK;
}

esp_err_t bmc_time_command(const char *request, char *response, size_t capacity)
{
    esp_err_t err = ESP_OK;
    if (!strcmp(request, "time-status")) {
        int64_t now = time(NULL);
        uint32_t revision = retained_clock.revision;
        bool valid = revision && retained_clock.inverse == ~revision &&
                     retained_clock.offset >= MIN_OFFSET && retained_clock.offset <= MAX_OFFSET &&
                     now >= first_time && now < end_time;
        snprintf(response, capacity, "%d %d %d %" PRIu32 " %" PRId64, valid, automatic,
                 valid ? retained_clock.offset : DEFAULT_OFFSET, valid ? revision : 0, valid ? now : 0);
        return ESP_OK;
    }
    if (!strcmp(request, "time-policy toggle")) {
        err = set_automatic(!automatic);
    } else if (!strcmp(request, "time-policy 0") || !strcmp(request, "time-policy 1")) {
        err = set_automatic(request[12] == '1');
    } else if (!strncmp(request, "time ", 5) || !strncmp(request, "date ", 5)) {
        bool is_auto = request[0] == 't';
        if (is_auto && !automatic) {
            snprintf(response, capacity, "disabled");
            return ESP_OK;
        }
        err = set_clock(request + 5);
    } else {
        err = ESP_ERR_INVALID_ARG;
    }
    snprintf(response, capacity, "%s", err == ESP_OK ? "applied" : esp_err_to_name(err));
    return err;
}
