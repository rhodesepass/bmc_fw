#include <stdbool.h>
#include <stdint.h>
#include <assert.h>
#include <string.h>
#include <stdlib.h>
#include "../main/ble_crypto.h"
#include "../main/identity.h"
char boot_model[EPASS_MODEL_MAX + 1] = EPASS_DEFAULT_MODEL;
typedef int SemaphoreHandle_t, nvs_handle_t, esp_err_t;
#define ESP_PLATFORM 1
#define ESP_OK 0
#define ESP_ERR_NVS_NOT_FOUND 1
#define xSemaphoreCreateMutex() 1
#define xSemaphoreTake(...) ((void)0)
#define xSemaphoreGive(...) ((void)0)
#define NVS_READWRITE 1
#define NVS_READONLY 0
static uint8_t slots[9][80], staged[80];
static int which, fail = -1;
static int keyslot(const char *key) { return key[0] == 'b' ? atoi(key+1) : 8; }
static int nvs_open(const char *name, int mode, int *h)
{
    (void)name;
    *h = mode;
    return 0;
}
static void nvs_close(int h) { (void)h; }
static int nvs_get_blob(int h, const char *key, void *value, size_t *sz)
{
    assert(!h && *sz <= sizeof(staged));
    if (!slots[keyslot(key)][0]) return ESP_ERR_NVS_NOT_FOUND;
    memcpy(value, slots[keyslot(key)], *sz);
    return 0;
}
#define nvs_get_str nvs_get_blob
static int nvs_set_blob(int h, const char *key, const void *value, size_t size)
{
    assert(h && size <= sizeof(staged));
    which = keyslot(key);
    memset(staged, 0, sizeof(staged));
    memcpy(staged, value, size);
    return 0;
}
static int nvs_set_str(int h, const char *key, const char *value)
{
    return nvs_set_blob(h, key, value, strlen(value) + 1);
}
static int nvs_erase_key(int h, const char *key) { return nvs_set_blob(h, key, "", 1); }
static int nvs_commit(int h)
{
    assert(h);
    if (which == fail) return 11;
    memcpy(slots[which], staged, sizeof(staged));
    return ESP_OK;
}
int bmc_time_command(const char *r, char *out, size_t n) { (void)r; (void)out; (void)n; return 1; }
#include "../main/ble_sec.c"
int main(void)
{
    uint8_t address[6] = {0}, rsp[128];
    char msg[512], adv[30];
    bool drop, full;
    assert(ble_sec_init(address));
#define command(s) ble_sec_command(false, 0, 0, s, msg, sizeof(msg), &drop)
    assert(!command("ble-name-set old"));
    fail = 8;
    assert(command("ble-name-set new"));
    ble_sec_scan_name(adv, &full);
    nvs_load_all();
    assert(!strcmp(adv, "old") && !strcmp(dev_alias, "old"));
    assert(command("ble-name-set"));
    fail = -1;
    assert(!command("ble-name-set new"));
    nvs_load_all();
    assert(!strcmp(dev_alias, "new"));
    puts("alias save and erase failure retained advertised name, retry persisted");
    fail = 0;
    assert(finalize_pair_locked(rsp, sizeof(rsp)) == 2 && rsp[0] == BLE_AUTH_OP_ERROR);
    assert(!bonds[0].valid && !cur_authenticated && !last_paired_valid && !global_lru_gen);
    hs_mode = BLE_PAIR_MODE_NC;
    hs_state = HS_PAIR_WAIT_USER;
    hs_session_id = 42;
    assert(command("ble-pair-confirm 42 1") && !last_paired_valid);
    fail = -1;
    for (int i = 0; i < 2; ++i) assert(finalize_pair_locked(rsp, sizeof(rsp)) == 26);
    nvs_load_all();
    assert(bonds[0].valid && bonds[1].valid);
    puts("failed pairing not activated, retry persisted both slots");
    fail = 1;
    assert(command("ble-unpair all") && !strcmp(msg, "{\"remaining\":1}") && !drop);
    assert(!bonds[0].valid && bonds[1].valid);
    nvs_load_all();
    assert(!bonds[0].valid && bonds[1].valid);
    fail = -1;
    assert(!command("ble-unpair all") && drop);
    nvs_load_all();
    assert(!bonds[0].valid && !bonds[1].valid);
    puts("partial unpair reported, retained failed slot and retry removed it");
}
