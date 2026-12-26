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
static int nvs_set_blob(int, const char *, const void *, size_t);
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
    return -1;
}
#include "../main/ble_sec.c"

static ble_bond_record_t stored, pending;
static unsigned writes, commits, handles;
enum fault { NORMAL, OPEN, WRITE, COMMIT };
static enum fault fail;

static int nvs_open(const char *name, int mode, int *h)
{
    assert(!handles);
    if (!strcmp(name, "ble_cfg")) return ESP_ERR_NVS_NOT_FOUND;
    assert(!strcmp(name, "ble_bonds"));
    if (mode == NVS_READWRITE && fail == OPEN) return -1;
    *h = mode;
    ++handles;
    return ESP_OK;
}

static int nvs_get_blob(int h, const char *key, void *dest, size_t *size)
{
    assert(handles && h == NVS_READONLY && *size == sizeof(stored));
    if (strcmp(key, "b0") || !stored.ver) return ESP_ERR_NVS_NOT_FOUND;
    memcpy(dest, &stored, sizeof(stored));
    return ESP_OK;
}

static int nvs_set_blob(int h, const char *key, const void *src, size_t size)
{
    assert(handles && h == NVS_READWRITE && !strcmp(key, "b0") && size == sizeof(pending));
    ++writes;
    if (fail == WRITE) return -1;
    memcpy(&pending, src, size);
    return ESP_OK;
}

static int nvs_erase_key(int h, const char *key)
{
    (void)h; (void)key;
    abort();
}

static int nvs_commit(int h)
{
    assert(handles && h == NVS_READWRITE);
    ++commits;
    if (fail == COMMIT) return -1;
    stored = pending;
    return ESP_OK;
}

static void nvs_close(int h)
{
    assert(handles == 1 && (h == NVS_READONLY || h == NVS_READWRITE));
    --handles;
    memset(&pending, 0, sizeof(pending));
}

static void check_other_pair_modes(bool rescue)
{
    ble_bond_record_t before = stored;
    uint8_t packet[64];
    size_t n = 0;
    uint32_t conn = 0;
    fail = COMMIT;
    ble_sec_on_connect(1, 128);
    ble_sec_set_runtime_flags(rescue, !rescue);
    memcpy(hs_prev_bond_id, before.bond_id, sizeof(hs_prev_bond_id));
    strcpy(hs_client_name, "replacement");
    last_paired_valid = true;
    if (rescue) {
        hs_mode = BLE_PAIR_MODE_RESCUE;
        hs_state = HS_PAIR_WAIT_USER;
        hs_wait_until = 9000;
        assert(ble_sec_note_rescue_key(1, &conn, packet, sizeof(packet), &n) && conn == 1);
    } else {
        /* QR approval returns its reply directly to the writer. */
        hs_mode = BLE_PAIR_MODE_QR;
        pair_window_open = true;
        pair_ticket_used = true;
        n = finalize_pair_locked(packet, sizeof(packet));
    }
    assert(n == 2 && packet[0] == BLE_AUTH_OP_ERROR && packet[1] == BLE_AUTH_ERR_AUTH_FAILED);
    assert(!cur_authenticated && !last_paired_valid && hs_state == HS_IDLE && !pair_window_open);
    assert(!handles && !memcmp(&before, &stored, sizeof(before)));
    assert(bonds[0].valid && !memcmp(&before, &bonds[0].rec, sizeof(before)));
    ble_sec_on_disconnect();
    ble_sec_set_runtime_flags(false, true);
}

static void attempt(enum fault error, bool replace)
{
    char msg[80];
    uint8_t packet[64];
    bool drop;
    size_t n = 0;
    uint32_t conn = 0;
    ble_bond_record_t before = stored;
    unsigned gen = global_lru_gen, w = writes, c = commits;
    fail = error;
    ble_sec_on_connect(1, 128);
    hs_mode = BLE_PAIR_MODE_NC;
    hs_state = HS_PAIR_WAIT_USER;
    hs_session_id = 42;
    pair_window_open = true;
    pair_window_until = 9000;
    if (replace) memcpy(hs_prev_bond_id, before.bond_id, sizeof(hs_prev_bond_id));
    strcpy(hs_client_name, replace ? "replacement" : "original");
    int rc = ble_sec_command(false, 0, 0, "ble-pair-confirm 42 1", msg, sizeof(msg), &drop);
    assert(!drop && !pair_window_open && !handles && hs_state == HS_IDLE);
    assert(writes == w + (error != OPEN) && commits == c + (error == NORMAL || error == COMMIT));
    assert(ble_sec_poll(1, &conn, packet, sizeof(packet), &n) && conn == 1);
    if (error) {
        assert(rc && !strcmp(msg, "bond not saved") && !last_paired_valid && !cur_authenticated);
        assert(n == 2 && packet[0] == BLE_AUTH_OP_ERROR && packet[1] == BLE_AUTH_ERR_AUTH_FAILED);
        assert(global_lru_gen == gen && bonds[0].valid == replace);
        assert(!memcmp(&stored, &before, sizeof(stored)));
        assert(!memcmp(&bonds[0].rec, &before, sizeof(before)));
        assert(bonds[0].nvs_lru_gen == before.lru_gen);
    } else {
        assert(!rc && !strcmp(msg, "{\"state\":\"paired\"}") && last_paired_valid && cur_authenticated);
        assert(n == 26 && packet[0] == BLE_AUTH_OP_PAIR_STATUS && !packet[1]);
        assert(memcmp(before.bond_id, stored.bond_id, 8) && !memcmp(packet + 2, stored.bond_id, 8));
        assert(bonds[0].valid && stored.lru_gen == gen + 1 && global_lru_gen == gen + 1);
    }
    ble_sec_on_disconnect();
    nvs_load_all();
    assert(!handles && !bonds[1].valid && bonds[0].valid == !!stored.ver);
    assert(!memcmp(&bonds[0].rec, &stored, sizeof(stored)));
}

int main(void)
{
    assert(ble_sec_init((uint8_t[6]){0}));
    for (int replace = 0; replace < 2; ++replace) {
        attempt(OPEN, replace);
        attempt(WRITE, replace);
        attempt(COMMIT, replace);
        attempt(NORMAL, replace);
    }
    check_other_pair_modes(false);
    check_other_pair_modes(true);
    /* A failed LRU flush must remain dirty and be retried. */
    unsigned old = bonds[0].nvs_lru_gen;
    bonds[0].rec.lru_gen = old + 1;
    fail = COMMIT;
    ble_sec_flush_nvs();
    assert(bonds[0].nvs_lru_gen == old && stored.lru_gen == old);
    fail = NORMAL;
    ble_sec_flush_nvs();
    assert(bonds[0].nvs_lru_gen == old + 1 && stored.lru_gen == old + 1 && !handles);
    puts("new and replacement failures, both replies, persistence, retry and LRU flush OK");
}
