#pragma once
#include "esp_idf_stub.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef int nvs_handle_t;
typedef struct { const char *version, *idf_ver; } esp_app_desc_t;
enum { ESP_FAIL = 8, ESP_ERR_NVS_NOT_FOUND,
       NVS_READONLY, NVS_READWRITE, ESP_MAC_BT, ESP_MAC_WIFI_STA };

static char saved[2];
static char saved_model[64];
static char saved_extra[161];
static unsigned nvs_opens;
static esp_err_t nvs_open_error;
static esp_err_t nvs_open(const char *name, int mode, nvs_handle_t *handle)
{
    assert(!strcmp(name, "bootinfo") && (mode == NVS_READONLY || mode == NVS_READWRITE));
    ++nvs_opens;
    if (nvs_open_error) return nvs_open_error;
    *handle = 1;
    return ESP_OK;
}
static esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *size)
{
    assert(h == 1);
    if (!strcmp(key, "extracmd")) {
        if (!*saved_extra) return ESP_ERR_NVS_NOT_FOUND;
        assert(*size > strlen(saved_extra));
        strcpy(out, saved_extra);
        return ESP_OK;
    }
    if (!strcmp(key, "model")) {
        if (!*saved_model) return ESP_ERR_NVS_NOT_FOUND;
        if (*size <= strlen(saved_model)) return ESP_ERR_INVALID_SIZE;
        strcpy(out, saved_model);
        return ESP_OK;
    }
    if (strcmp(key, "verbose") || !saved[0]) return ESP_ERR_NVS_NOT_FOUND;
    assert(*size >= sizeof(saved));
    memcpy(out, saved, sizeof(saved));
    return ESP_OK;
}
static esp_err_t nvs_set_str(nvs_handle_t h, const char *key, const char *value)
{
    if (!strcmp(key, "model")) {
        assert(h == 1 && strlen(value) <= 48);
        strcpy(saved_model,value);
        return ESP_OK;
    }
    assert(h == 1 && !strcmp(key, "verbose") && strlen(value) == 1);
    strcpy(saved, value);
    return ESP_OK;
}
static esp_err_t nvs_erase_key(nvs_handle_t h, const char *key)
{
    assert(h == 1 && !strcmp(key, "verbose"));
    saved[0] = 0;
    return ESP_OK;
}
static esp_err_t nvs_commit(nvs_handle_t h) { assert(h == 1); return ESP_OK; }
static void nvs_close(nvs_handle_t h) { assert(h == 1); }
static esp_err_t esp_read_mac(uint8_t *out, int kind)
{
    memset(out, kind, 6);
    return ESP_OK;
}
static const esp_app_desc_t *esp_app_get_description(void)
{
    static const esp_app_desc_t app = {"host-test", "test"};
    return &app;
}
