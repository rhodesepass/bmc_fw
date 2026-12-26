#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define ESP_OK 0
static unsigned sync_resets;
#define ble_hs_sched_reset(reason) ((void)++sync_resets)
#define ESP_ERR_INVALID_ARG 1
#define ESP_FAIL 2
#define ESP_ERR_NOT_FINISHED 3
#define ESP_ERR_INVALID_STATE 4
#define BLE_ERR_REM_USER_CONN_TERM 0x13
#define BLE_HS_CONN_HANDLE_NONE UINT16_MAX
#define BLE_GAP_ADV_ITVL_MS(ms) ((ms) * 8u / 5u)
#define BLE_GAP_ADV_FAST_INTERVAL1_MIN BLE_GAP_ADV_ITVL_MS(30)
#define BLE_GAP_ADV_FAST_INTERVAL1_MAX BLE_GAP_ADV_ITVL_MS(60)
static unsigned critical_depth;
#define portENTER_CRITICAL(p) do { (void)(p); ++critical_depth; } while (0)
#define portEXIT_CRITICAL(p) do { (void)(p); assert(critical_depth); --critical_depth; } while (0)
#define pdMS_TO_TICKS(ms) (ms)

typedef uint32_t TickType_t;
typedef int esp_err_t;
static int state_lock;
static uint16_t connection = BLE_HS_CONN_HANDLE_NONE;
static bool flying;
static bool bmc_flight_mode(void) { return flying; }
static bool ble_debug_connected(void) { return connection != BLE_HS_CONN_HANDLE_NONE; }
static void ble_debug_disconnect_current(void) { connection = BLE_HS_CONN_HANDLE_NONE; }
static bool advertising, fail_start, fail_stop;
static unsigned stops, starts;
static TickType_t ticks;
static TickType_t xTaskGetTickCount(void) { return ticks; }
static bool ble_gap_adv_active(void) { return advertising; }
static int ble_gap_adv_stop(void)
{
    assert(connection == BLE_HS_CONN_HANDLE_NONE);
    ++stops;
    if (fail_stop) return 1;
    advertising = false;
    return 0;
}
#define BLE_OWN_ADDR_PUBLIC 0
#define BLE_OWN_ADDR_RANDOM 1
#define BLE_HS_ADV_F_DISC_GEN 2
#define BLE_HS_ADV_F_BREDR_UNSUP 4
#define BLE_GAP_CONN_MODE_UND 1
#define BLE_GAP_DISC_MODE_GEN 2
#define BLE_HS_FOREVER (-1)
typedef uint16_t ble_uuid16_t;
typedef struct { uint8_t bytes[16]; } ble_uuid128_t;
static const ble_uuid16_t hid_uuid = 0x1812;
static const ble_uuid128_t service_uuid = {{1}};
static uint16_t hid_service = 14;
static uint8_t device_bt_mac[6] = {0, 1, 2, 3, 4, 5};
static bool visible;
struct ble_hs_adv_fields {
    uint8_t flags, num_uuids16, num_uuids128, mfg_data_len, name_len;
    bool uuids16_is_complete, uuids128_is_complete, name_is_complete;
    const uint8_t *name, *mfg_data;
    ble_uuid16_t *uuids16;
    ble_uuid128_t *uuids128;
};
struct ble_gap_adv_params { unsigned conn_mode, disc_mode, itvl_min, itvl_max; };
static int ble_gatts_svc_set_visibility(uint16_t handle, bool show)
{
    assert(handle == hid_service && connection == BLE_HS_CONN_HANDLE_NONE);
    visible = show;
    return 0;
}
static int ble_gap_adv_set_fields(const struct ble_hs_adv_fields *fields)
{
    if (visible) {
        assert(fields->num_uuids16 == 1 && *fields->uuids16 == 0x1812);
        assert(!fields->num_uuids128 && !fields->mfg_data_len);
    } else {
        assert(!fields->num_uuids16 && fields->num_uuids128 == 1);
        assert(fields->uuids128 == &service_uuid && fields->mfg_data_len == 6);
    }
    return 0;
}
static int ble_gap_adv_rsp_set_fields(const struct ble_hs_adv_fields *fields)
{
    assert(!fields->num_uuids16 && fields->name_len <= 29);
    assert(!strcmp((const char *)fields->name, visible ? "EPASS-0405 HID" : "管理"));
    return 0;
}
static uint8_t ble_sec_adv_flags(void) { return 0; }
static void ble_sec_scan_name(char *name, bool *complete) { strcpy(name, "管理"); *complete = true; }
static int ble_svc_gap_device_name_set(const char *name) { return !*name; }
static void gap_event(void) {}
static int ble_gap_adv_start(uint8_t type, void *peer, int duration, const struct ble_gap_adv_params *params,
                             void (*callback)(void), void *arg)
{
    assert(type == (visible ? BLE_OWN_ADDR_PUBLIC : BLE_OWN_ADDR_RANDOM));
    assert(!peer && duration == BLE_HS_FOREVER && params && callback == gap_event);
    assert((arg != NULL) == visible && !advertising);
    ++starts;
    if (fail_start) return 1;
    advertising = true;
    return 0;
}
static bool force_fast, security_dirty;
static bool ble_sec_need_fast_adv(void)
{
    /* On the C3 both security queries take a potentially blocking mutex. */
    assert(!critical_depth);
    return force_fast;
}
static bool ble_sec_take_adv_dirty(void)
{
    assert(!critical_depth);
    bool dirty = security_dirty;
    security_dirty = false;
    return dirty;
}

static uint32_t connection_serial, owner, stream;
static uint8_t bond;
static unsigned terminations, reports;
static bool secure;
static uint16_t hid_handles[2] = {20, 24};
static uint64_t now_ms(void) { return ticks; }
static bool ble_sec_is_authenticated(uint32_t id)
{
    return connection != BLE_HS_CONN_HANDLE_NONE && id == connection_serial && bond != 0;
}
static bool ble_sec_active_bond(uint32_t id, uint8_t out[8])
{
    memset(out, bond, 8);
    return ble_sec_is_authenticated(id);
}
static uint32_t bmc_link_display_owner(void) { return owner == stream ? owner : 0; }
static bool bmc_link_move_ap_owner(uint32_t old, uint32_t next, bool streaming)
{
    if (old != owner || (streaming && old != stream)) return false;
    owner = next;
    if (old == stream) stream = next;
    return true;
}
static int ble_gap_terminate(uint16_t handle, int reason)
{
    assert(handle == connection && reason == BLE_ERR_REM_USER_CONN_TERM);
    ++terminations;
    return 0;
}
struct ble_gap_conn_desc { struct { bool encrypted, bonded; } sec_state; };
static int ble_gap_conn_find(uint16_t handle, struct ble_gap_conn_desc *desc)
{
    desc->sec_state.bonded = desc->sec_state.encrypted = secure;
    return handle != connection;
}
struct os_mbuf { size_t size; };
static struct os_mbuf *ble_hs_mbuf_from_flat(const uint8_t *data, size_t size)
{
    static struct os_mbuf buf;
    assert(data[0] == 0);
    buf.size = size;
    return &buf;
}
static int ble_gatts_notify_custom(uint16_t conn, uint16_t attr, struct os_mbuf *buf)
{
    assert(conn == connection && attr == hid_handles[buf->size == 8]);
    ++reports;
    return 0;
}

#if CONFIG_BT_NIMBLE_EXT_ADV
#define BLE_INST_DEBUG 0
#define BLE_ADDR_RANDOM 1
#define BLE_HCI_LE_PHY_1M 1
#define ble_gap_ext_adv_active(i) ble_gap_adv_active()
#define ble_gap_ext_adv_stop(i) ble_gap_adv_stop()
typedef struct { uint8_t type, val[6]; } ble_addr_t;
struct ble_gap_ext_adv_params {
    unsigned connectable, scannable, legacy_pdu, own_addr_type, itvl_min, itvl_max;
    unsigned primary_phy, secondary_phy, sid;
};
static bool addr_cached, addr_programmed, fail_addr;
static const uint8_t identity[6] = {1, 2, 3, 4, 5, 0xc0};
static int ble_hs_id_copy_addr(int type, uint8_t *addr, int *nrpa)
{
    assert(type == BLE_ADDR_RANDOM && !nrpa && !critical_depth);
    memcpy(addr, identity, sizeof(identity));
    return 0;
}
static int ble_gap_ext_adv_set_addr(int instance, const ble_addr_t *addr)
{
    assert(instance == 0 && addr->type == BLE_ADDR_RANDOM && !visible && !advertising);
    assert(!memcmp(addr->val, identity, sizeof(identity)));
    if (fail_addr) return 1;
    addr_cached = addr_programmed = true;
    return 0;
}
static int ble_hs_adv_set_fields(const struct ble_hs_adv_fields *fields,
                                 uint8_t *data, uint8_t *len, size_t capacity)
{
    assert(capacity == 31);
    *len = 1;
    data[0] = 0;
    return fields->name ? ble_gap_adv_rsp_set_fields(fields) : ble_gap_adv_set_fields(fields);
}
static int ble_gap_ext_adv_configure(int instance, const struct ble_gap_ext_adv_params *p,
                                     void *power, void (*cb)(void), void *arg)
{
    assert(!instance && !power && cb == gap_event && (arg != NULL) == visible);
    assert(p->own_addr_type == (visible ? BLE_OWN_ADDR_PUBLIC : BLE_OWN_ADDR_RANDOM));
    assert(p->connectable && p->scannable && p->legacy_pdu && !advertising);
    return 0;
}
static int ble_gap_ext_adv_set_data(int instance, struct os_mbuf *om)
{
    assert(!instance && om && om->size);
    return 0;
}
#define ble_gap_ext_adv_rsp_set_data ble_gap_ext_adv_set_data
static int ble_gap_ext_adv_start(int instance, int duration, int max_events)
{
    assert(!instance && !duration && !max_events);
    /* IDF 6.0.2 keeps rnd_addr_set across GAP stop/reset and configure.
     * Its automatic address fallback runs only the very first time. */
    if (!visible && !addr_cached) {
        ble_addr_t addr = {.type = BLE_ADDR_RANDOM};
        if (ble_hs_id_copy_addr(addr.type, addr.val, NULL) ||
            ble_gap_ext_adv_set_addr(instance, &addr)) return 1;
    }
    if (!visible && !addr_programmed) return 1;
    struct ble_gap_adv_params p = {0};
    return ble_gap_adv_start(visible ? BLE_OWN_ADDR_PUBLIC : BLE_OWN_ADDR_RANDOM,
                             NULL, BLE_HS_FOREVER, &p, gap_event, (void *)(uintptr_t)visible);
}
#endif

#define CONFIG_BT_NIMBLE_MEMPOOL_RUNTIME_ALLOC 1
#define CONFIG_BT_NIMBLE_MEMPOOL_BLOCK_REUSED 1
#define CONFIG_BT_NIMBLE_TRANSPORT_EVT_COUNT 30
#define BLE_HCI_EVCODE_COMMAND_COMPLETE 0x0e
#define BLE_HCI_EVT 4
static uint8_t control_events[CONFIG_BT_NIMBLE_TRANSPORT_EVT_COUNT];
static unsigned available, allocated, returned;
static void *ble_transport_alloc_evt(int discardable)
{
    assert(!discardable);
    return allocated < available ? &control_events[allocated++] : NULL;
}
static void ble_transport_free(int type, void *event)
{
    assert(type == BLE_HCI_EVT && *(uint8_t *)event == BLE_HCI_EVCODE_COMMAND_COMPLETE);
    ++returned;
}

static int host_stop_result, controller_stop_result;
static unsigned stop_steps;

static int nimble_port_stop(void)
{
    assert(++stop_steps == 1);
    return host_stop_result;
}

static void reset_state(void)
{
    assert(++stop_steps == 2);
}

static esp_err_t esp_bt_controller_disable(void)
{
    assert(++stop_steps == 3);
    return controller_stop_result;
}

static void vTaskDelete(void *task)
{
    assert(task == NULL);
}

#define pdPASS 1
#define ESP_ERR_NO_MEM 5
static bool jobs = true;
static unsigned stop_tasks;
static int xTaskCreate(void (*fn)(void *), const char *name, unsigned size, void *arg,
                       unsigned priority, void *handle)
{
    (void)name; (void)size; (void)priority; (void)handle;
    ++stop_tasks;
    fn(arg);
    return pdPASS;
}

#include "adv_policy_under_test.h"

static void poll(bool ap)
{
    ticks += 100;
    ble_debug_poll_advertising(ap);
}

static void mode(const char *request, const char *expected)
{
    char response[256];
    assert(ble_debug_adv_command(request, response, sizeof(response)) == ESP_OK);
    assert(strstr(response, expected));
}

static void control(const char *request, const char *expected)
{
    char response[128];
    int rc = ble_display_input(request, connection_serial, response, sizeof(response));
    if (expected) assert(rc == ESP_OK && !strcmp(response, expected));
    else assert(rc == ESP_ERR_INVALID_STATE);
}

static void disconnected(void)
{
    connection = BLE_HS_CONN_HANDLE_NONE;
    cast_disconnected_locked(ticks);
}

static void test_cast(void)
{
    const char *key = "ble-hid 020000000000000000";
    assert(!visible);
    advertising = false;
    connection = 1;
    connection_serial = owner = 10;
    bond = 1;
    secure = hid_notify[0] = hid_notify[1] = true;
    control("display-hid prepare", "idle");
    control("display-hid on", NULL);
    control(key, NULL);
    stream = owner;
    control("display-hid prepare", "switch");
    assert(cast.phase == ARMED);
    disconnected();
    assert(cast.phase == WAIT_HID && !want_slow_advertising(false));
    assert(start_advertising(false) && visible);
    advertising = false;
    connection = 2;
    ++connection_serial;
    bond = 2;
    control("display-hid on", NULL);
    assert(owner == 10);
    bond = 1;
    control("display-hid on", "pair");
    assert(owner == 11 && stream == owner);
    secure = false;
    control(key, NULL);
    secure = true;
    control("display-hid status", "secure=1 mouse=1 keyboard=1 enabled=1");
    bond = 2;
    control(key, NULL);
    bond = 1;
    assert(ble_display_input(key, owner, NULL, 0) == ESP_OK && reports == 1);
    assert(ble_display_input("ble-hid 0100000000", owner, NULL, 0) == ESP_OK && reports == 2);
    stream = 0;
    poll_cast(ticks);
    assert(terminations == 1 && cast.phase == EXIT_HID);
    control(key, NULL);
    disconnected();
    assert(cast.phase == RETURNING && adv_payload_dirty);
    assert(start_advertising(false) && !visible);
    advertising = false;
    connection = 3;
    ++connection_serial;
    control("display-hid restore", "restored");
    assert(cast.phase == HIDDEN && owner == 12);
    control(key, NULL);

    stream = owner;
    control("display-hid prepare", "switch");
    disconnected();
    assert(start_advertising(false) && visible);
    ticks += 12001;
    poll_cast(ticks);
    assert(cast.phase == RETURNING && terminations == 1);
    poll(true);
    poll(true);
    assert(advertising && !visible);
    advertising = false;
    connection = 4;
    ++connection_serial;
    control("display-hid restore", "restored");
    control("display-hid prepare", "switch");
    disconnected();
    connection = 5;
    ++connection_serial;
    control("display-hid on", "pair");
    control("display-hid status", "secure=1 mouse=1 keyboard=1 enabled=1");
    ticks += 15001;
    poll_cast(ticks);
    assert(cast.phase == EXIT_HID && terminations == 2);
    disconnected();
    connection = 6;
    ++connection_serial;
    control("display-hid restore", "restored");
    control("display-hid prepare", "switch");
    disconnected();
    connection = 7;
    ++connection_serial;
    control("display-hid off", "off");
    ticks += 201;
    poll_cast(ticks);
    assert(terminations == 3 && cast.phase == EXIT_HID);
    disconnected();
    ticks += 20001;
    poll_cast(ticks);
    assert(cast.phase == HIDDEN);
}

int main(void)
{
    sync_retry = true;
    sync_failed_at = ticks;
    ticks += pdMS_TO_TICKS(250) - 1;
    assert(!poll_sync() && !sync_resets);
    ++ticks;
    assert(!poll_sync() && sync_resets == 1 && !sync_retry);
    assert(!poll_sync() && sync_resets == 1);
    stop_started = sync_retry = true;
    assert(!poll_sync() && sync_resets == 1);
    stop_started = sync_retry = false;
    ticks = 0;

    host_stop_result = 1;
    assert(ble_debug_stop() == ESP_FAIL && stop_steps == 1 && stop_tasks == 1);
    stop_steps = 0;
    host_stop_result = 0;
    controller_stop_result = ESP_ERR_INVALID_ARG;
    assert(ble_debug_stop() == ESP_ERR_INVALID_ARG && stop_steps == 3 && stop_tasks == 2);
    stop_steps = 2; /* Never stop the already stopped NimBLE host twice. */
    controller_stop_result = ESP_OK;
    assert(ble_debug_stop() == ESP_OK && stop_steps == 3 && stop_tasks == 3);
    assert(ble_debug_stop() == ESP_OK && stop_tasks == 3);
    stop_started = false;
    puts("host and controller stop retries passed");

    for (available = 0; available <= CONFIG_BT_NIMBLE_TRANSPORT_EVT_COUNT; ++available) {
        allocated = returned = 0;
        assert(reserve_hci_events() == (available == CONFIG_BT_NIMBLE_TRANSPORT_EVT_COUNT));
        assert(allocated == available && returned == allocated);
    }
    resume_advertising(false);
    poll(false);
    assert(!starts);
    adv_synced = true;
    resume_advertising(false);
    assert(starts == 1 && applied_adv_min == BLE_GAP_ADV_FAST_INTERVAL1_MIN);

    poll(true);
    mode("ble-adv-status", "mode=fast policy=auto");
    assert(advertising && stops == 0);
    ticks += pdMS_TO_TICKS(AP_FAST_ADV_MS) - 200;
    poll(true);
    assert(advertising && stops == 0);
    fail_stop = true;
    poll(true);
    assert(advertising && stops == 1);
    fail_stop = false;
    poll(true);
    assert(!advertising && stops == 2);
    fail_start = true;
    poll(true);
    assert(!advertising && starts == 2);
    fail_start = false;
    poll(true);
    assert(advertising && applied_adv_min == BLE_GAP_ADV_ITVL_MS(250));

    advertising = false;
    resume_advertising(true);
    assert(advertising && applied_adv_min == BLE_GAP_ADV_FAST_INTERVAL1_MIN);
    poll(true);
    assert(advertising && stops == 2);
    ticks += pdMS_TO_TICKS(AP_FAST_ADV_MS);
    poll(true);
    poll(true);
    assert(advertising && applied_adv_min == BLE_GAP_ADV_ITVL_MS(250));

    poll(false);
    assert(!advertising);
    connection = 1;
    poll(false);
    poll(true);
    mode("ble-adv fast", "mode=fast policy=manual connected=1");
    assert(starts == 5 && stops == 4);
    connection = BLE_HS_CONN_HANDLE_NONE;
    resume_advertising(true);
    poll(true);
    assert(advertising && applied_adv_min == BLE_GAP_ADV_FAST_INTERVAL1_MIN);
    poll(false);
    poll(true);
    assert(stops == 4);

    mode("ble-adv auto", "mode=fast policy=auto");
    poll(true);
    assert(advertising && applied_adv_min == BLE_GAP_ADV_FAST_INTERVAL1_MIN);
    ticks += pdMS_TO_TICKS(AP_FAST_ADV_MS);
    poll(true);
    poll(true);
    assert(advertising && applied_adv_min == BLE_GAP_ADV_ITVL_MS(250));
    poll(false);
    poll(false);
    assert(advertising && applied_adv_min == BLE_GAP_ADV_FAST_INTERVAL1_MIN);
    mode("ble-adv slow", "mode=slow policy=manual");
    poll(true);
    assert(advertising && applied_adv_min == BLE_GAP_ADV_FAST_INTERVAL1_MIN);
    advertising = false;
    resume_advertising(false);
    poll(true);
    poll(false);
    assert(advertising && applied_adv_min == BLE_GAP_ADV_ITVL_MS(250));

    force_fast = security_dirty = true;
    mode("ble-adv-status", "mode=fast policy=manual");
    poll(false);
    poll(false);
    assert(advertising && applied_adv_min == BLE_GAP_ADV_FAST_INTERVAL1_MIN);
    force_fast = false;
    security_dirty = true;
    poll(false);
    poll(false);
    assert(advertising && applied_adv_min == BLE_GAP_ADV_ITVL_MS(250));
    assert(!critical_depth);

    mode("ble-adv off", "mode=off policy=manual connected=0 advertising=1");
    fail_stop = true;
    poll(false);
    assert(advertising);
    fail_stop = false;
    poll(false);
    assert(!advertising);
    resume_advertising(false);
    poll(false);
    assert(!advertising);
    mode("ble-adv auto", "mode=fast policy=auto connected=0 advertising=0");
    poll(false);
    assert(advertising && applied_adv_min == BLE_GAP_ADV_FAST_INTERVAL1_MIN);
    flying = true;
    poll(false);
    assert(!advertising);
    resume_advertising(true);
    assert(!advertising);
    connection = 1;
    poll(false);
    assert(!ble_debug_connected());
    flying = false;
    poll(false);
    assert(advertising);
#if CONFIG_BT_NIMBLE_EXT_ADV
    for (int i = 0; i < 3; ++i) {
        assert(addr_cached && !ble_gap_adv_stop());
        addr_programmed = false; /* HCI Reset deletes controller advertising sets. */
        resume_advertising(false);
        assert(advertising && addr_programmed && !visible);
    }
    assert(!ble_gap_adv_stop());
    addr_programmed = false;
    fail_addr = true;
    resume_advertising(false);
    assert(!advertising && adv_pending);
    fail_addr = false;
    poll(false);
    assert(advertising && addr_programmed);
#endif
    test_cast();
}
