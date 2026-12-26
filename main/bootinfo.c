#include "bootinfo.h"
#include "esp_app_desc.h"
#ifdef EPASS_SRGN_VERSION
#include "esp_ota_ops.h"
#include "bmc_layout.h"
#endif
#include "esp_mac.h"
#include "nvs.h"
#include "sdkconfig.h"
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

char bootinfo_text[BOOTINFO_SIZE];
uint32_t bootinfo_sum;
char boot_model[EPASS_MODEL_MAX + 1] = EPASS_DEFAULT_MODEL;

static bool valid_model(const char *s)
{
    size_t len = strlen(s);
    if (!len || len > EPASS_MODEL_MAX || *s == ' ' || s[len - 1] == ' ') return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p)
        if (*p < 32 || *p > 126) return false;
    return true;
}

static esp_err_t read_setting(nvs_handle_t handle, const char *key, char *value, size_t size)
{
    esp_err_t err = nvs_get_str(handle, key, value, &size);
    return err == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : err;
}

static uint32_t BootinfoSum(const char *text)
{
    uint32_t sum = 0;
    for (size_t i = 0; i < BOOTINFO_SIZE; ++i)
        sum += (uint32_t)(uint8_t)text[i] << (8 * (i % 4));
    return sum;
}

esp_err_t BootinfoBuildCharge(char text[BOOTINFO_SIZE], uint32_t *sum)
{
    static const char marker[] = "charge=1\n";
    const char *nul = memchr(bootinfo_text, 0, BOOTINFO_SIZE);
    if (!nul) return ESP_ERR_INVALID_SIZE;
    size_t n = nul - bootinfo_text;
    if (!n) return ESP_ERR_INVALID_ARG;
    bool separator = bootinfo_text[n - 1] != '\n';
    if (n + separator + sizeof(marker) > BOOTINFO_SIZE) return ESP_ERR_INVALID_SIZE;

    /* Only the transient first page carries this field. Preserve extracmd verbatim. */
    memset(text, 0, BOOTINFO_SIZE);
    memcpy(text, bootinfo_text, n);
    if (separator) text[n++] = '\n';
    memcpy(text + n, marker, sizeof(marker));
    *sum = BootinfoSum(text);
    return ESP_OK;
}

esp_err_t bootinfo_init(void)
{
    char model[sizeof(boot_model)] = "", extra[161] = "", verbose[2] = "1";
    nvs_handle_t handle;
    esp_err_t err = nvs_open("bootinfo", NVS_READONLY, &handle);
    if (err == ESP_OK) {
        /* A missing or damaged display name must not prevent an APP boot. */
        if (read_setting(handle, "model", model, sizeof(model)) != ESP_OK) model[0] = 0;
        err = read_setting(handle, "extracmd", extra, sizeof(extra));
        if (err == ESP_OK) err = read_setting(handle, "verbose", verbose, sizeof(verbose));
        nvs_close(handle);
    } else if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }
    if (err != ESP_OK) return err;
    strcpy(boot_model, valid_model(model) ? model : EPASS_DEFAULT_MODEL);
    memset(bootinfo_text, 0, sizeof(bootinfo_text));
    uint8_t bt[6], sta[6];
    err = esp_read_mac(bt, ESP_MAC_BT);
    if (err == ESP_OK) err = esp_read_mac(sta, ESP_MAC_WIFI_STA);
    if (err != ESP_OK) return err;
    const esp_app_desc_t *app = esp_app_get_description();
    int n = snprintf(bootinfo_text, sizeof(bootinfo_text),
        "platform=" EPASS_PLATFORM "\nmodel=%s\nverbose=%s\nextracmd=%s\nbmc_chip=esp32c3\n"
        "bmc_ble_mac=%02x:%02x:%02x:%02x:%02x:%02x\n"
        "bmc_sta_mac=%02x:%02x:%02x:%02x:%02x:%02x\n"
        "bmc_version=%s\nbmc_idf_version=%s\n",
        boot_model, verbose, extra,
        bt[0], bt[1], bt[2], bt[3], bt[4], bt[5],
        sta[0], sta[1], sta[2], sta[3], sta[4], sta[5], app->version, app->idf_ver);
    if (n < 0 || (size_t)n >= sizeof(bootinfo_text)) return ESP_ERR_INVALID_SIZE;
#ifdef EPASS_SRGN_VERSION
    const esp_partition_t *slot = esp_ota_get_running_partition();
    int extra_len = snprintf(bootinfo_text + n, sizeof(bootinfo_text) - n,
        "srgnboot_version=%s\nbmc_slot=%s\nbmc_slot_size=%lu\nbmc_layout=%u\nbmc_build=%02x%02x%02x%02x%02x%02x%02x%02x\n",
        EPASS_SRGN_VERSION, slot ? slot->label : "unknown", slot ? (unsigned long)slot->size : 0UL,
        bmc_layout_id(), app->app_elf_sha256[0],
        app->app_elf_sha256[1], app->app_elf_sha256[2], app->app_elf_sha256[3],
        app->app_elf_sha256[4], app->app_elf_sha256[5], app->app_elf_sha256[6], app->app_elf_sha256[7]);
    if (extra_len < 0 || (size_t)extra_len >= sizeof(bootinfo_text) - n) return ESP_ERR_INVALID_SIZE;
#endif
    bootinfo_sum = BootinfoSum(bootinfo_text);
    return ESP_OK;
}

esp_err_t bootinfo_set(const char *setting, char *response, size_t capacity)
{
    const char *eq = strchr(setting, '=');
    bool model = !strncmp(setting, "model=", 6);
    bool verbose = !strncmp(setting, "verbose=", 8);
    if (!eq || (!model && !verbose && strncmp(setting, "extracmd=", 9))) return ESP_ERR_INVALID_ARG;
    const char *value = eq + 1;
    if (verbose && *value && (value[1] || *value < '0' || *value > '2'))
        return ESP_ERR_INVALID_ARG;
    if (strlen(value) > (model ? EPASS_MODEL_MAX : 160u)) return ESP_ERR_INVALID_SIZE;
    if (model && !valid_model(value)) return ESP_ERR_INVALID_ARG;
    for (const unsigned char *p = (const unsigned char *)value; *p; ++p) {
        if (*p < 32 || *p > 126) return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t handle;
    esp_err_t err = nvs_open("bootinfo", NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    const char *key = model ? "model" : verbose ? "verbose" : "extracmd";
    err = *value ? nvs_set_str(handle, key, value) : nvs_erase_key(handle, key);
    if (err == ESP_ERR_NVS_NOT_FOUND && !*value) err = ESP_OK;
    if (err == ESP_OK) err = nvs_commit(handle);
    if (err == ESP_OK && model) {
        char actual[sizeof(boot_model)];
        size_t size = sizeof(actual);
        err = nvs_get_str(handle, key, actual, &size);
        if (err == ESP_OK && strcmp(value, actual)) err = ESP_FAIL;
    }
    nvs_close(handle);
    if (err == ESP_OK) snprintf(response, capacity, "saved; applies on BMC restart");
    return err;
}
