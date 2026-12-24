#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "../main/ble_sec.h"
#include "../main/ble_crypto.h"
#include "../main/identity.h"

#define ESP_PLATFORM 1
#define ESP_OK 0
#define ESP_ERR_NVS_NOT_FOUND 1
#define NVS_READWRITE 1
#define NVS_READONLY 0
#define xSemaphoreCreateMutex() 1
#define xSemaphoreTake(...) ((void)0)
#define xSemaphoreGive(...) ((void)0)
#define nvs_set_str(...) (abort(), -1)
#define nvs_get_str(h, key, dest, size) ((void)(size), abort(), -1)
#define nvs_set_blob(...) (abort(), -1)
typedef int SemaphoreHandle_t, nvs_handle_t, esp_err_t;
char boot_model[EPASS_MODEL_MAX + 1] = EPASS_DEFAULT_MODEL;
static int nvs_open(const char *, int, int *);
static int nvs_get_blob(int, const char *, void *, size_t *);
static int nvs_erase_key(int, const char *);
static int nvs_commit(int);
static void nvs_close(int);
int bmc_time_command(const char *cmd, char *out, size_t size)
{
    (void)cmd; (void)out; (void)size;
    abort();
}
#include "../main/ble_sec.c"

static ble_bond_record_t stored[BLE_SEC_MAX_BONDS];
static int fail_erase, pending, handles;
static bool fail_open, fail_commit;

static int slot(const char *key)
{
    assert(key[0] == 'b' && key[1] >= '0' && key[1] < '0' + BLE_SEC_MAX_BONDS && !key[2]);
    return key[1] - '0';
}

static int nvs_open(const char *name, int mode, int *h)
{
    assert(!handles);
    if (!strcmp(name, "ble_cfg")) return ESP_ERR_NVS_NOT_FOUND;
    assert(!strcmp(name, "ble_bonds"));
    if (mode == NVS_READWRITE && fail_open) return -1;
    *h = mode;
    pending = -1;
    ++handles;
    return ESP_OK;
}

static int nvs_get_blob(int h, const char *key, void *dest, size_t *size)
{
    int i = slot(key);
    assert(handles && h == NVS_READONLY && *size == sizeof(stored[i]));
    if (!stored[i].ver) return ESP_ERR_NVS_NOT_FOUND;
    memcpy(dest, &stored[i], *size);
    return ESP_OK;
}

static int nvs_erase_key(int h, const char *key)
{
    int i = slot(key);
    assert(handles && h == NVS_READWRITE);
    if (i == fail_erase) return -1;
    if (!stored[i].ver) return ESP_ERR_NVS_NOT_FOUND;
    pending = i;
    return ESP_OK;
}

static int nvs_commit(int h)
{
    assert(handles && h == NVS_READWRITE);
    /* Also exercise a backend that reports failure before publishing the change. */
    if (fail_commit) return -1;
    if (pending >= 0) memset(&stored[pending], 0, sizeof(stored[pending]));
    return ESP_OK;
}

static void nvs_close(int h)
{
    assert(handles == 1 && (h == NVS_READONLY || h == NVS_READWRITE));
    --handles;
}

static void check_slots(bool a, bool b)
{
    assert(!handles && bonds[0].valid == a && bonds[1].valid == b);
    nvs_load_all();
    assert(!handles && bonds[0].valid == a && bonds[1].valid == b);
}

int main(void)
{
    char reply[128];
    bool disconnect;
    const char *one = "ble-unpair 0100000000000000";
    const char *all = "ble-unpair all";
#define command(s) ble_sec_command(false, 0, 0, s, reply, sizeof(reply), &disconnect)
    assert(ble_sec_init((uint8_t[6]){0}));
    for (int active = 0; active < 2; ++active) {
        for (int i = 0; i < 2; ++i)
            stored[i] = (ble_bond_record_t){ .ver = 1, .bond_id = {i + 1} };
        nvs_load_all();
        cur_authenticated = true;
        cur_bond_slot = active;
        fail_open = true;
        assert(command(all) && !disconnect && !strcmp(reply, "{\"remaining\":2}"));
        check_slots(true, true);
        fail_open = false;
        fail_erase = -1;
        fail_commit = true;
        assert(command(one) && !disconnect && !strcmp(reply, "bond not removed"));
        check_slots(true, true);
        fail_commit = false;
        fail_erase = 0;
        assert(command(one) && !disconnect);
        check_slots(true, true);
        assert(command(all) && disconnect == (active == 1) && !strcmp(reply, "{\"remaining\":1}"));
        check_slots(true, false);
        fail_erase = -1;
        assert(!command(active ? all : one) && disconnect == (active == 0));
        check_slots(false, false);
        assert(!command(all) && !disconnect && !strcmp(reply, "{\"unpaired\":\"all\"}"));
    }
    stored[0] = (ble_bond_record_t){ .ver = 1, .bond_id = {1} };
    nvs_load_all();
    stored[0].ver = 0;
    assert(!command(one));
    check_slots(false, false);
    puts("unpair: persistent state, partial failure, active connection and retry OK");
}
