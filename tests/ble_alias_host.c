#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../main/ble_crypto.h"
#include "../main/ble_sec.h"
#include "../main/identity.h"

/* Exercise the ESP storage branch with only the alias namespace available.
 * A failed commit here models a write which has not reached storage. */
#define ESP_PLATFORM 1
#define ESP_OK 0
#define ESP_ERR_NVS_NOT_FOUND 1
#define NVS_READWRITE 1
#define NVS_READONLY 0
#define xSemaphoreCreateMutex() 1
#define xSemaphoreTake(...) ((void)0)
#define xSemaphoreGive(...) ((void)0)
#define nvs_get_blob(...) (abort(), -1)
#define nvs_set_blob(...) (abort(), -1)
typedef int SemaphoreHandle_t, nvs_handle_t, esp_err_t;
char boot_model[EPASS_MODEL_MAX + 1] = EPASS_DEFAULT_MODEL;

enum fault { NONE, OPEN, SET, ERASE, COMMIT };
static enum fault fault;
static char saved[BLE_SEC_ALIAS_MAX + 1], pending[sizeof(saved)];
static int handles, writes, commits;

static int nvs_open(const char *name, int mode, int *h)
{
    if (strcmp(name, "ble_cfg")) {
        assert(mode == NVS_READONLY);
        return ESP_ERR_NVS_NOT_FOUND;
    }
    assert(!handles);
    if (mode == NVS_READWRITE && fault == OPEN) return -1;
    strcpy(pending, saved);
    *h = mode;
    ++handles;
    return ESP_OK;
}

static void nvs_close(int h)
{
    assert(handles == 1 && (h == NVS_READONLY || h == NVS_READWRITE));
    --handles;
}

static int nvs_get_str(int h, const char *key, char *value, size_t *size)
{
    assert(h == NVS_READONLY && !strcmp(key, "alias") && *size > strlen(saved));
    if (!*saved) return ESP_ERR_NVS_NOT_FOUND;
    *size = strlen(saved) + 1;
    strcpy(value, saved);
    return ESP_OK;
}

static int nvs_set_str(int h, const char *key, const char *value)
{
    assert(h == NVS_READWRITE && !strcmp(key, "alias") && *value && strlen(value) < sizeof(pending));
    ++writes;
    if (fault == SET) return -1;
    strcpy(pending, value);
    return ESP_OK;
}

static int nvs_erase_key(int h, const char *key)
{
    assert(h == NVS_READWRITE && !strcmp(key, "alias"));
    ++writes;
    if (fault == ERASE) return -1;
    if (!*saved) return ESP_ERR_NVS_NOT_FOUND;
    pending[0] = 0;
    return ESP_OK;
}

static int nvs_commit(int h)
{
    assert(h == NVS_READWRITE);
    ++commits;
    if (fault == COMMIT) return -1;
    strcpy(saved, pending);
    return ESP_OK;
}

int bmc_time_command(const char *cmd, char *out, size_t size)
{
    (void)cmd;
    (void)out;
    (void)size;
    abort();
}

#include "../main/ble_sec.c"

static void check_name(const char *name)
{
    char reply[192], expected[192], alias[sizeof(saved)], scan[30];
    bool complete;
    assert(!handles && !strcmp(saved, name));
    assert(ble_sec_command(false, 0, 0, "ble-name", reply, sizeof(reply), NULL) == 0);
    snprintf(expected, sizeof(expected),
             "{\"name\":\"%s\",\"default_name\":\"EPASS-0000\",\"id\":\"000000000000\"}", name);
    assert(!strcmp(reply, expected));
    assert(ble_sec_get_alias(alias) == !!*name && !strcmp(alias, name));
    assert(!!(ble_sec_adv_flags() & BLE_ADV_FLAG_HAS_ALIAS) == !!*name);
    ble_sec_scan_name(scan, &complete);
    assert(complete && !strcmp(scan, *name ? name : "EPASS-0000"));
}

static void change(const char *cmd, const char *name, enum fault error, bool ble)
{
    char reply[192], expected[192];
    bool disconnect = true;
    writes = commits = 0;
    fault = error;
    int rc = ble_sec_command(ble, ble ? 1 : 0, 0, cmd, reply, sizeof(reply), &disconnect);
    fault = NONE;
    assert(!disconnect && !handles);
    if (error) {
        assert(rc < 0 && !strcmp(reply, "name not saved"));
        assert(writes == (error != OPEN) && commits == (error == COMMIT));
    } else {
        snprintf(expected, sizeof(expected), "{\"name\":\"%s\",\"default_name\":\"EPASS-0000\"}", name);
        assert(!rc && !strcmp(reply, expected) && writes == 1 && commits == 1);
    }
    assert(ble_sec_take_adv_dirty() == (error == NONE));
    check_name(name);
    nvs_load_all();
    check_name(name);
}

int main(void)
{
    const uint8_t address[6] = {0};
    assert(ble_sec_init(address) && ble_sec_take_adv_dirty());
    for (int ble = 0; ble < 2; ++ble) {
        change("ble-name-set old", "old", NONE, ble);
        change("ble-name-set new", "old", COMMIT, ble);
        change("ble-name-set new", "old", OPEN, ble);
        change("ble-name-set new", "old", SET, ble);
        change("ble-name-set  new \t", "new", NONE, ble);
        change("ble-name-set", "new", OPEN, ble);
        change("ble-name-set", "new", ERASE, ble);
        change("ble-name-set", "new", COMMIT, ble);
        change("ble-name-set", "", NONE, ble);
        change("ble-name-set", "", NONE, ble);
        change("ble-name-set 首次", "", SET, ble);
        change("ble-name-set 首次", "首次", NONE, ble);
    }
    puts("alias: local and BLE commands, storage faults, scan name, retry and reload PASS");
}
