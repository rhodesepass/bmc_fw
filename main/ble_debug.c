#include "ble_debug.h"
#include "bmc_hci.h"
#include "ble_crypto.h"
#include "ble_sec.h"
#include "bmc_link.h"
#include "bmc_pass.h"
#include "app_ota.h"
#include "bmc_files.h"
#include "ble_files.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_bt.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/ble_store.h"
#include "host/util/util.h"
#include "nimble/hci_common.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "nimble/transport.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#define DEBUG_UUID(n) BLE_UUID128_INIT(0x9e,0xca,0xdc,0x24,0x0e,0xe5,0xa9,0xe0,0x93,0xf3,0xa3,0xb5,n,0x00,0x40,0x6e)
#define COMMAND_MAX 224
#define PAYLOAD_MAX 244

static const ble_uuid128_t service_uuid = DEBUG_UUID(1);
static const ble_uuid128_t rx_uuid = DEBUG_UUID(2);
static const ble_uuid128_t tx_uuid = DEBUG_UUID(3);
static const ble_uuid128_t control_uuid = DEBUG_UUID(4);
static const ble_uuid128_t log_uuid = DEBUG_UUID(5);
static const ble_uuid128_t upload_uuid = DEBUG_UUID(6);
static const ble_uuid128_t ota_status_uuid = DEBUG_UUID(7);
static const ble_uuid128_t file_request_uuid = DEBUG_UUID(8);
static const ble_uuid128_t file_reply_uuid = DEBUG_UUID(9);
static const ble_uuid128_t auth_uuid = DEBUG_UUID(10);
static uint16_t tx_handle, log_handle, auth_handle;
static uint8_t own_addr_type;
static uint8_t device_bt_mac[6];
static portMUX_TYPE state_lock = portMUX_INITIALIZER_UNLOCKED;
static uint16_t connection = BLE_HS_CONN_HANDLE_NONE, mtu = 23;
static uint32_t connection_serial;
static bool uart_notify, log_notify, auth_notify, command_busy;
static const ble_uuid16_t hid_uuid = BLE_UUID16_INIT(0x1812);
static uint16_t hid_service, hid_handles[2];
static bool hid_notify[2], hid_suspended;
static struct {
    enum { HIDDEN, ARMED, WAIT_HID, USING_HID, EXIT_HID, RETURNING } phase;
    uint32_t owner;
    uint8_t bond[8];
    uint64_t deadline;
} cast;
void ble_store_config_init(void);
static enum { ADV_AUTO, ADV_FAST, ADV_SLOW, ADV_OFF } adv_policy;
#define AP_FAST_ADV_MS 30000
static bool adv_pending, adv_synced, adv_updating, wifi_ap_active;
static bool adv_payload_dirty, sync_retry;
static bool stop_started, hci_pending;
static TickType_t sync_failed_at;
static bool ap_fast_window;
static TickType_t ap_fast_since;
static uint16_t applied_adv_min, applied_adv_max;
static uint32_t dropped;
static uint8_t control_sealed[512];
static size_t control_sealed_len;
static ble_debug_callbacks_t callbacks;
static QueueHandle_t jobs;
static SemaphoreHandle_t auth_done;
static uint8_t auth_pending_notify[BLE_SEC_AUTH_MAX];
static size_t auth_pending_notify_len;
static uint32_t auth_pending_conn_id;

typedef struct {
    uint32_t id;
    uint16_t total, received, offset;
    enum { FILE_ASSEMBLING, FILE_WORKING, FILE_READY, FILE_FAILED } state;
    uint8_t data[BMC_FILES_SIZE];
} ble_file_t;
static ble_file_t *file_session;
static bool file_worker_busy;

typedef struct {
    ble_file_t *file;
    bool control;
    bool auth;
    uint32_t connection_id;
    uint16_t len;
    uint8_t data[PAYLOAD_MAX + 1];
} debug_job_t;

static int gap_event(struct ble_gap_event *event, void *arg);

static uint64_t now_ms(void)
{
    return (uint64_t)(esp_timer_get_time() / 1000);
}

static void seal_control_response(uint32_t conn_id, const char *text)
{
    size_t n = strlen(text);
    if (n > BLE_SEC_CONTROL_PLAIN_MAX) n = BLE_SEC_CONTROL_PLAIN_MAX;
    uint8_t sealed[sizeof(control_sealed)];
    size_t slen = 0;
    if (!ble_sec_seal(conn_id, 4, (const uint8_t *)text, n, sealed, sizeof(sealed), &slen))
        return;
    portENTER_CRITICAL(&state_lock);
    if (connection != BLE_HS_CONN_HANDLE_NONE && connection_serial == conn_id) {
        memcpy(control_sealed, sealed, slen);
        control_sealed_len = slen;
    }
    portEXIT_CRITICAL(&state_lock);
}

#if CONFIG_BT_NIMBLE_EXT_ADV
#define BLE_INST_DEBUG 0
#define BLE_INST_PASS  1
#define ble_gap_adv_active() (ble_gap_ext_adv_active(BLE_INST_DEBUG) != 0)
#define ble_gap_adv_stop()   ble_gap_ext_adv_stop(BLE_INST_DEBUG)
#endif

static bool start_advertising(bool slow)
{
    portENTER_CRITICAL(&state_lock);
    bool hid = cast.phase == WAIT_HID;
    portEXIT_CRITICAL(&state_lock);
    if (ble_gatts_svc_set_visibility(hid_service, hid)) return false;
    uint8_t addr_type = hid ? BLE_OWN_ADDR_PUBLIC : BLE_OWN_ADDR_RANDOM;
    uint8_t mfg[6] = {
        0xa5, 0xe9, 0x01, ble_sec_adv_flags(), device_bt_mac[4], device_bt_mac[5]
    };
    struct ble_hs_adv_fields fields = {0};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    char scan_name[30];
    bool complete = true;
    if (hid) {
        fields.uuids16 = (ble_uuid16_t *)&hid_uuid;
        fields.num_uuids16 = 1;
        fields.uuids16_is_complete = 1;
        snprintf(scan_name, sizeof(scan_name), "EPASS-%02X%02X HID", device_bt_mac[4], device_bt_mac[5]);
    } else {
        fields.uuids128 = (ble_uuid128_t *)&service_uuid;
        fields.num_uuids128 = 1;
        fields.uuids128_is_complete = 1;
        fields.mfg_data = mfg;
        fields.mfg_data_len = sizeof(mfg);
        ble_sec_scan_name(scan_name, &complete);
    }
    (void)ble_svc_gap_device_name_set(scan_name);
    struct ble_hs_adv_fields scan = {0};
    scan.name = (const uint8_t *)scan_name;
    scan.name_len = strlen(scan_name);
    scan.name_is_complete = complete ? 1 : 0;

#if CONFIG_BT_NIMBLE_EXT_ADV
    uint8_t adv_buf[31], rsp_buf[31];
    uint8_t adv_len = 0, rsp_len = 0;
    if (ble_hs_adv_set_fields(&fields, adv_buf, &adv_len, sizeof(adv_buf))) return false;
    if (ble_hs_adv_set_fields(&scan, rsp_buf, &rsp_len, sizeof(rsp_buf))) return false;
    struct ble_gap_ext_adv_params params = {
        .connectable = 1,
        .scannable = 1,
        .legacy_pdu = 1,
        .own_addr_type = addr_type,
        .itvl_min = slow ? BLE_GAP_ADV_ITVL_MS(250) : BLE_GAP_ADV_FAST_INTERVAL1_MIN,
        .itvl_max = slow ? BLE_GAP_ADV_ITVL_MS(500) : BLE_GAP_ADV_FAST_INTERVAL1_MAX,
        .primary_phy = BLE_HCI_LE_PHY_1M,
        .secondary_phy = BLE_HCI_LE_PHY_1M,
        .sid = 0,
    };
    if (ble_gap_ext_adv_active(BLE_INST_DEBUG)) (void)ble_gap_ext_adv_stop(BLE_INST_DEBUG);
    if (ble_gap_ext_adv_configure(BLE_INST_DEBUG, &params, NULL, gap_event, (void *)(uintptr_t)hid)) return false;
    if (!hid) {
        /* HCI Reset removes the controller's advertising sets. NimBLE 6.0.2
         * keeps rnd_addr_set across stop and configure, so its fallback can
         * skip programming the management identity after a USB handoff. */
        ble_addr_t addr = {.type = BLE_ADDR_RANDOM};
        if (ble_hs_id_copy_addr(addr.type, addr.val, NULL) ||
            ble_gap_ext_adv_set_addr(BLE_INST_DEBUG, &addr)) return false;
    }
    struct os_mbuf *adv_om = ble_hs_mbuf_from_flat(adv_buf, adv_len);
    if (!adv_om || ble_gap_ext_adv_set_data(BLE_INST_DEBUG, adv_om)) return false;
    struct os_mbuf *rsp_om = ble_hs_mbuf_from_flat(rsp_buf, rsp_len);
    if (!rsp_om || ble_gap_ext_adv_rsp_set_data(BLE_INST_DEBUG, rsp_om)) return false;
    if (!ble_gap_ext_adv_start(BLE_INST_DEBUG, 0, 0)) {
        portENTER_CRITICAL(&state_lock);
        applied_adv_min = (uint16_t)params.itvl_min;
        applied_adv_max = (uint16_t)params.itvl_max;
        adv_payload_dirty = hid != (cast.phase == WAIT_HID);
        if (adv_payload_dirty) adv_pending = true;
        portEXIT_CRITICAL(&state_lock);
        return true;
    }
    return false;
#else
    if (ble_gap_adv_set_fields(&fields)) return false;
    if (ble_gap_adv_rsp_set_fields(&scan)) return false;

    struct ble_gap_adv_params params = {
        .conn_mode = BLE_GAP_CONN_MODE_UND,
        .disc_mode = BLE_GAP_DISC_MODE_GEN,
    };
    params.itvl_min = slow ? BLE_GAP_ADV_ITVL_MS(250) : BLE_GAP_ADV_FAST_INTERVAL1_MIN;
    params.itvl_max = slow ? BLE_GAP_ADV_ITVL_MS(500) : BLE_GAP_ADV_FAST_INTERVAL1_MAX;
    if (!ble_gap_adv_start(addr_type, NULL, BLE_HS_FOREVER, &params, gap_event, (void *)(uintptr_t)hid)) {
        portENTER_CRITICAL(&state_lock);
        applied_adv_min = params.itvl_min;
        applied_adv_max = params.itvl_max;
        adv_payload_dirty = hid != (cast.phase == WAIT_HID);
        if (adv_payload_dirty) adv_pending = true;
        portEXIT_CRITICAL(&state_lock);
        return true;
    }
    return false;
#endif
}

/* Callers hold state_lock. Read the security policy before entering the
 * critical section: ble_sec_need_fast_adv() can block on the security mutex.
 * Later policy changes set adv_dirty and are picked up by the next poll. */
static bool want_slow_advertising(bool security_fast)
{
    if (cast.phase == WAIT_HID || cast.phase == RETURNING || security_fast) return false;
    return adv_policy == ADV_SLOW || (adv_policy == ADV_AUTO && wifi_ap_active && !ap_fast_window);
}

static void finish_advertising_update(bool retry)
{
    portENTER_CRITICAL(&state_lock);
    adv_updating = false;
    if (retry) adv_pending = true;
    portEXIT_CRITICAL(&state_lock);
}

static void resume_advertising(bool reconnect)
{
    bool security_fast = ble_sec_need_fast_adv();
    TickType_t now = xTaskGetTickCount();
    portENTER_CRITICAL(&state_lock);
    if (reconnect && wifi_ap_active) {
        ap_fast_since = now;
        ap_fast_window = true;
    }
    bool off = bmc_flight_mode() || adv_policy == ADV_OFF;
    bool start = !off && adv_synced && !adv_updating && !hci_pending && connection == BLE_HS_CONN_HANDLE_NONE;
    bool slow = want_slow_advertising(security_fast);
    if (start) adv_updating = true;
    else if (!off) adv_pending = true;
    portEXIT_CRITICAL(&state_lock);
    if (start) finish_advertising_update(!start_advertising(slow));
}

static bool poll_sync(void)
{
    TickType_t now = xTaskGetTickCount();
    portENTER_CRITICAL(&state_lock);
    bool ready = adv_synced;
    bool retry = sync_retry && !stop_started && now - sync_failed_at >= pdMS_TO_TICKS(250);
    if (retry) sync_retry = false;
    portEXIT_CRITICAL(&state_lock);
    if (retry) ble_hs_sched_reset(BLE_HS_EUNKNOWN);
    return ready;
}

void ble_debug_poll_advertising(bool ap)
{
    (void)poll_sync();
    static TickType_t previous_attempt;
    TickType_t now = xTaskGetTickCount();
    bool sec_dirty = ble_sec_take_adv_dirty();
    bool security_fast = ble_sec_need_fast_adv();
    portENTER_CRITICAL(&state_lock);
    static bool was_flying;
    bool flying = bmc_flight_mode();
    if (was_flying != flying || flying) {
        was_flying = flying;
        adv_pending = true;
    }
    if (sec_dirty) {
        adv_payload_dirty = true;
        adv_pending = true;
    }
    if (wifi_ap_active != ap) {
        wifi_ap_active = ap;
        ap_fast_since = now;
        ap_fast_window = ap;
        if (adv_policy == ADV_AUTO) adv_pending = true;
    } else if (ap_fast_window && now - ap_fast_since >= pdMS_TO_TICKS(AP_FAST_ADV_MS)) {
        ap_fast_window = false;
        if (adv_policy == ADV_AUTO) adv_pending = true;
    }
    bool update = adv_pending && adv_synced && !adv_updating && connection == BLE_HS_CONN_HANDLE_NONE &&
                  now - previous_attempt >= pdMS_TO_TICKS(100);
    bool off = bmc_flight_mode() || adv_policy == ADV_OFF;
    bool slow = want_slow_advertising(security_fast);
    bool payload_dirty = adv_payload_dirty;
    uint16_t applied_min = applied_adv_min;
    if (update) {
        adv_pending = false;
        adv_updating = true;
    }
    portEXIT_CRITICAL(&state_lock);
    if (flying && ble_debug_connected()) ble_debug_disconnect_current();
    if (!update) return;
    previous_attempt = now;
    bool retry;
    if (off) {
        retry = ble_gap_adv_active() && ble_gap_adv_stop() != 0;
    } else if (ble_gap_adv_active()) {
        retry = payload_dirty || applied_min != (slow ? BLE_GAP_ADV_ITVL_MS(250) : BLE_GAP_ADV_FAST_INTERVAL1_MIN);
        /* Let the host deliver a racing connection before attempting a restart. */
        if (retry) ble_gap_adv_stop();
    } else retry = !start_advertising(slow);
    finish_advertising_update(retry);
}

esp_err_t ble_debug_adv_command(const char *request, char *response, size_t capacity)
{
    bool change = strcmp(request, "ble-adv-status") != 0;
    bool slow = !strcmp(request, "ble-adv slow");
    bool automatic = !strcmp(request, "ble-adv auto");
    bool off = !strcmp(request, "ble-adv off");
    if (change && !slow && !automatic && !off && strcmp(request, "ble-adv fast")) {
        snprintf(response, capacity, "use ble-adv auto|fast|slow|off or ble-adv-status");
        return ESP_ERR_INVALID_ARG;
    }
    bool security_fast = ble_sec_need_fast_adv();
    portENTER_CRITICAL(&state_lock);
    if (change) {
        bool was_off = adv_policy == ADV_OFF;
        adv_policy = automatic ? ADV_AUTO : off ? ADV_OFF : slow ? ADV_SLOW : ADV_FAST;
        if (automatic || off || was_off) adv_pending = true;
    }
    automatic = adv_policy == ADV_AUTO;
    off = bmc_flight_mode() || adv_policy == ADV_OFF;
    slow = want_slow_advertising(security_fast);
    uint16_t applied_min = applied_adv_min, applied_max = applied_adv_max;
    bool connected = connection != BLE_HS_CONN_HANDLE_NONE;
    portEXIT_CRITICAL(&state_lock);
    unsigned next_min = off ? 0 : slow ? BLE_GAP_ADV_ITVL_MS(250) : BLE_GAP_ADV_FAST_INTERVAL1_MIN;
    unsigned next_max = off ? 0 : slow ? BLE_GAP_ADV_ITVL_MS(500) : BLE_GAP_ADV_FAST_INTERVAL1_MAX;
    bool advertising = ble_gap_adv_active();
    bool pending = off ? advertising : (!advertising || applied_min != next_min || applied_max != next_max);
    snprintf(response, capacity,
             "mode=%s policy=%s connected=%d advertising=%d active_min_us=%u active_max_us=%u next_min_us=%u next_max_us=%u pending=%d apply=next_advertise",
             off ? "off" : slow ? "slow" : "fast", automatic ? "auto" : "manual", connected, advertising,
             advertising ? applied_min * 625u : 0, advertising ? applied_max * 625u : 0,
             next_min * 625u, next_max * 625u, pending);
    return ESP_OK;
}

static void cast_return_locked(uint64_t now)
{
    cast.phase = RETURNING;
    cast.deadline = now + 20000;
    adv_payload_dirty = adv_pending = true;
}

static void cast_disconnected_locked(uint64_t now)
{
    if (cast.phase == ARMED) {
        if (!bmc_flight_mode() && bmc_link_display_owner() == cast.owner) {
            cast.phase = WAIT_HID;
            cast.deadline = now + 12000;
        } else {
            cast_return_locked(now);
        }
    } else if (cast.phase == WAIT_HID || cast.phase == USING_HID || cast.phase == EXIT_HID) {
        cast_return_locked(now);
    }
}

static void poll_cast(uint64_t now)
{
    portENTER_CRITICAL(&state_lock);
    bool drop = false;
    bool expired = now >= cast.deadline;
    if (cast.phase == RETURNING && expired) {
        cast.phase = HIDDEN;
        adv_pending = true;
    } else if (cast.phase == ARMED) {
        if (bmc_link_display_owner() != cast.owner) cast_return_locked(now);
        else drop = expired;
    } else if (cast.phase == WAIT_HID || cast.phase == USING_HID) {
        if (expired || bmc_link_display_owner() != cast.owner || bmc_flight_mode()) {
            if (connection == BLE_HS_CONN_HANDLE_NONE) cast_return_locked(now);
            else {
                cast.phase = EXIT_HID;
                cast.deadline = now;
            }
        }
    }
    if (cast.phase == EXIT_HID && now >= cast.deadline) drop = true;
    uint16_t conn = connection;
    if (drop) cast.deadline = now + 300;
    portEXIT_CRITICAL(&state_lock);
    if (drop && conn != BLE_HS_CONN_HANDLE_NONE)
        (void)ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
}

static void reset_state(void)
{
    portENTER_CRITICAL(&state_lock);
    if (adv_synced) cast_disconnected_locked(now_ms());
    else cast.phase = HIDDEN;
    ble_file_t *old = file_session;
    file_session = NULL;
    if (old && old->state == FILE_WORKING) old = NULL;
    connection = BLE_HS_CONN_HANDLE_NONE;
    command_busy = false;
    control_sealed_len = 0;
    uart_notify = log_notify = auth_notify = false;
    hid_notify[0] = hid_notify[1] = hid_suspended = false;
    mtu = 23;
    portEXIT_CRITICAL(&state_lock);
    ble_sec_on_disconnect();
    free(old);
}

static void send_auth_notify(uint32_t conn_id, const uint8_t *data, size_t len)
{
    if (!data || !len) return;
    portENTER_CRITICAL(&state_lock);
    uint16_t conn = connection;
    uint32_t serial = connection_serial;
    bool sub = auth_notify;
    portEXIT_CRITICAL(&state_lock);
    if (conn == BLE_HS_CONN_HANDLE_NONE || serial != conn_id || !sub) return;
    struct os_mbuf *om = ble_hs_mbuf_from_flat(data, len);
    if (om) (void)ble_gatts_notify_custom(conn, auth_handle, om);
}

void ble_debug_poll_security(void)
{
    poll_cast(now_ms());
    uint32_t target = 0;
    uint8_t buf[BLE_SEC_AUTH_MAX];
    size_t len = 0;
    if (ble_sec_poll(now_ms(), &target, buf, sizeof(buf), &len))
        send_auth_notify(target, buf, len);
}

void ble_debug_note_rescue_key(void)
{
    uint32_t target = 0;
    uint8_t buf[BLE_SEC_AUTH_MAX];
    size_t len = 0;
    if (ble_sec_note_rescue_key(now_ms(), &target, buf, sizeof(buf), &len))
        send_auth_notify(target, buf, len);
}

unsigned ble_debug_radio_flags(void)
{
    if (bmc_hci_active()) return 1;
    unsigned flags = ble_debug_connected() || ble_gap_adv_active() ? 1u : 0u;
#if CONFIG_BT_NIMBLE_EXT_ADV
    if (ble_gap_ext_adv_active(BLE_INST_PASS) || ble_gap_disc_active()) flags |= 2u;
#endif
    return flags;
}

void ble_debug_disconnect_current(void)
{
    portENTER_CRITICAL(&state_lock);
    uint16_t conn = connection;
    portEXIT_CRITICAL(&state_lock);
    if (conn != BLE_HS_CONN_HANDLE_NONE)
        (void)ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
}

static int gap_event(struct ble_gap_event *event, void *arg)
{
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status) {
            resume_advertising(false);
        } else {
            uint32_t serial;
            portENTER_CRITICAL(&state_lock);
            connection = event->connect.conn_handle;
            if (!++connection_serial) ++connection_serial;
            serial = connection_serial;
            bool stale = (arg != NULL) != (cast.phase == WAIT_HID);
            mtu = 23;
            control_sealed_len = 0;
            portEXIT_CRITICAL(&state_lock);
            ble_sec_on_connect(serial, 23);
            if (stale) ble_debug_disconnect_current();
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        reset_state();
        resume_advertising(true);
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
#if CONFIG_BT_NIMBLE_EXT_ADV
        if (event->adv_complete.instance != BLE_INST_DEBUG) break;
#endif
        resume_advertising(false);
        break;
    case BLE_GAP_EVENT_MTU: {
        uint32_t serial;
        portENTER_CRITICAL(&state_lock);
        mtu = event->mtu.value;
        serial = connection_serial;
        portEXIT_CRITICAL(&state_lock);
        ble_sec_on_mtu(serial, event->mtu.value);
        break;
    }
    case BLE_GAP_EVENT_SUBSCRIBE:
        portENTER_CRITICAL(&state_lock);
        if (event->subscribe.attr_handle == tx_handle) uart_notify = event->subscribe.cur_notify;
        if (event->subscribe.attr_handle == log_handle) log_notify = event->subscribe.cur_notify;
        if (event->subscribe.attr_handle == auth_handle) auth_notify = event->subscribe.cur_notify;
        for (int i = 0; i < 2; ++i)
            if (event->subscribe.attr_handle == hid_handles[i]) hid_notify[i] = event->subscribe.cur_notify;
        portEXIT_CRITICAL(&state_lock);
        break;
    default:
        break;
    }
    return 0;
}

static int access_auth(uint16_t conn, uint16_t attr,
                       struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)attr;
    (void)arg;
    portENTER_CRITICAL(&state_lock);
    bool match = conn == connection && connection != BLE_HS_CONN_HANDLE_NONE;
    uint32_t serial = connection_serial;
    portEXIT_CRITICAL(&state_lock);
    if (!match) return BLE_ATT_ERR_UNLIKELY;

    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        uint8_t out[BLE_SEC_AUTH_MAX];
        size_t len = ble_sec_auth_read(serial, now_ms(), out, sizeof(out));
        return os_mbuf_append(ctxt->om, out, len) ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
    }
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_READ_NOT_PERMITTED;

    debug_job_t job = {.auth = true, .connection_id = serial};
    size_t len = OS_MBUF_PKTLEN(ctxt->om);
    if (!len || len > PAYLOAD_MAX) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    if (ble_hs_mbuf_to_flat(ctxt->om, job.data, sizeof(job.data) - 1, &job.len))
        return BLE_ATT_ERR_UNLIKELY;
    (void)xSemaphoreTake(auth_done, 0);
    if (xQueueSend(jobs, &job, 0) != pdTRUE) return BLE_ATT_ERR_INSUFFICIENT_RES;
    /* Wait briefly for worker_task (8 KiB stack) to finish P-256 ECDH + NVS so
     * immediate write-then-read clients observe the fresh reply without racing. */
    if (xSemaphoreTake(auth_done, pdMS_TO_TICKS(1500)) != pdTRUE)
        return BLE_ATT_ERR_UNLIKELY;
    uint8_t notify_copy[BLE_SEC_AUTH_MAX];
    size_t nlen = 0;
    uint32_t nconn = 0;
    portENTER_CRITICAL(&state_lock);
    if (auth_pending_notify_len && auth_pending_conn_id == serial) {
        nlen = auth_pending_notify_len;
        nconn = auth_pending_conn_id;
        memcpy(notify_copy, auth_pending_notify, nlen);
        auth_pending_notify_len = 0;
    }
    portEXIT_CRITICAL(&state_lock);
    if (nlen) send_auth_notify(nconn, notify_copy, nlen);
    return 0;
}

static int access_characteristic(uint16_t conn, uint16_t attr,
                                 struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)attr;
    bool control = arg != NULL;
    portENTER_CRITICAL(&state_lock);
    bool match = conn == connection && connection != BLE_HS_CONN_HANDLE_NONE;
    uint32_t serial = connection_serial;
    portEXIT_CRITICAL(&state_lock);
    if (!match) return BLE_ATT_ERR_UNLIKELY;
    if (!ble_sec_is_authenticated(serial)) return EPASS_ATT_ERR_AUTH_REQUIRED;

    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR && control) {
        uint8_t sealed[sizeof(control_sealed)];
        size_t slen = 0;
        portENTER_CRITICAL(&state_lock);
        slen = control_sealed_len;
        if (slen) memcpy(sealed, control_sealed, slen);
        portEXIT_CRITICAL(&state_lock);
        if (!slen) {
            seal_control_response(serial, "OK ready");
            portENTER_CRITICAL(&state_lock);
            slen = control_sealed_len;
            if (slen) memcpy(sealed, control_sealed, slen);
            portEXIT_CRITICAL(&state_lock);
        }
        return os_mbuf_append(ctxt->om, sealed, slen) ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
    }
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_READ_NOT_PERMITTED;

    uint8_t raw[PAYLOAD_MAX];
    uint16_t raw_len = 0;
    size_t pkt_len = OS_MBUF_PKTLEN(ctxt->om);
    if (pkt_len < BLE_SEC_AEAD_OVERHEAD || pkt_len > sizeof(raw))
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    if (ble_hs_mbuf_to_flat(ctxt->om, raw, sizeof(raw), &raw_len)) return BLE_ATT_ERR_UNLIKELY;

    debug_job_t job = {.control = control, .connection_id = serial};
    size_t plain_len = 0;
    uint8_t chr_id = control ? 4 : 2;
    if (!ble_sec_open(serial, chr_id, raw, raw_len, job.data, sizeof(job.data) - 1, &plain_len))
        return EPASS_ATT_ERR_AEAD_FAILED;
    if (!plain_len || plain_len > (control ? COMMAND_MAX : BLE_SEC_MAX_PLAINTEXT))
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    job.len = (uint16_t)plain_len;
    job.data[job.len] = 0;

    if (control) {
        if (!ble_sec_valid_utf8_text((const char *)job.data, plain_len))
            return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        char busy[COMMAND_MAX + 6];
        snprintf(busy, sizeof(busy), "BUSY %.224s",
                 !strncmp((char *)job.data, "wifi-", 5) ? "wifi" : (char *)job.data);
        portENTER_CRITICAL(&state_lock);
        if (command_busy || conn != connection) {
            portEXIT_CRITICAL(&state_lock);
            return BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        command_busy = true;
        portEXIT_CRITICAL(&state_lock);
        seal_control_response(serial, busy);
    }
    if (xQueueSend(jobs, &job, 0) != pdTRUE) {
        if (control) {
            portENTER_CRITICAL(&state_lock);
            if (connection != BLE_HS_CONN_HANDLE_NONE && connection_serial == job.connection_id)
                command_busy = false;
            portEXIT_CRITICAL(&state_lock);
            seal_control_response(serial, "ERROR queue full");
        }
        return BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    return 0;
}

static int access_ota(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)attr;
    portENTER_CRITICAL(&state_lock);
    bool match = conn == connection && connection != BLE_HS_CONN_HANDLE_NONE;
    uint32_t serial = connection_serial;
    portEXIT_CRITICAL(&state_lock);
    if (!match) return BLE_ATT_ERR_UNLIKELY;
    if (!ble_sec_is_authenticated(serial)) return EPASS_ATT_ERR_AUTH_REQUIRED;

    if (arg) {
        if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
        app_ota_status_t status;
        app_ota_get_status(&status);
        uint8_t sealed[sizeof(status) + BLE_SEC_AEAD_OVERHEAD];
        size_t slen = 0;
        if (!ble_sec_seal(serial, 7, (const uint8_t *)&status, sizeof(status),
                          sealed, sizeof(sealed), &slen))
            return EPASS_ATT_ERR_AEAD_FAILED;
        return os_mbuf_append(ctxt->om, sealed, slen) ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
    }
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_READ_NOT_PERMITTED;
    uint8_t raw[PAYLOAD_MAX], plain[BLE_SEC_MAX_PLAINTEXT];
    uint16_t raw_len = 0;
    size_t plain_len = 0;
    if (OS_MBUF_PKTLEN(ctxt->om) < BLE_SEC_AEAD_OVERHEAD || OS_MBUF_PKTLEN(ctxt->om) > sizeof(raw))
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    if (ble_hs_mbuf_to_flat(ctxt->om, raw, sizeof(raw), &raw_len)) return BLE_ATT_ERR_UNLIKELY;
    if (!ble_sec_open(serial, 6, raw, raw_len, plain, sizeof(plain), &plain_len))
        return EPASS_ATT_ERR_AEAD_FAILED;
    esp_err_t err = app_ota_upload(plain, (uint16_t)plain_len);
    if (err == ESP_ERR_INVALID_STATE) return BLE_ATT_ERR_INSUFFICIENT_RES;
    return err == ESP_OK ? 0 : BLE_ATT_ERR_VALUE_NOT_ALLOWED;
}

static int access_file(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *reply_char)
{
    (void)attr;
    portENTER_CRITICAL(&state_lock);
    bool match = conn == connection && connection != BLE_HS_CONN_HANDLE_NONE;
    uint32_t serial = connection_serial;
    portEXIT_CRITICAL(&state_lock);
    if (!match) return BLE_ATT_ERR_UNLIKELY;
    if (!ble_sec_is_authenticated(serial)) return EPASS_ATT_ERR_AUTH_REQUIRED;

    uint8_t raw[PAYLOAD_MAX], packet[BLE_SEC_MAX_PLAINTEXT];
    uint16_t raw_size = 0, offset, total;
    size_t size = 0;
    uint32_t id;
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        if (!reply_char) return BLE_ATT_ERR_READ_NOT_PERMITTED;
        portENTER_CRITICAL(&state_lock);
        ble_file_t *f = file_session;
        if (conn != connection || !f) {
            portEXIT_CRITICAL(&state_lock);
            return BLE_ATT_ERR_UNLIKELY;
        }
        memcpy(packet, &f->id, 4);
        memcpy(packet + 4, &f->total, 2);
        memcpy(packet + 6, &f->offset, 2);
        packet[8] = f->state == FILE_READY ? 1 : f->state == FILE_FAILED ? 2 : 0;
        size = 9;
        if (f->state == FILE_READY) {
            size_t n = f->total - f->offset;
            size_t max = mtu > 32 ? (size_t)(mtu - 32) : 1;
            if (max > sizeof(packet) - 9) max = sizeof(packet) - 9;
            if (n > max) n = max;
            memcpy(packet + 9, f->data + f->offset, n);
            size += n;
        }
        portEXIT_CRITICAL(&state_lock);
        size_t slen = 0;
        if (!ble_sec_seal(serial, 9, packet, size, raw, sizeof(raw), &slen))
            return EPASS_ATT_ERR_AEAD_FAILED;
        return os_mbuf_append(ctxt->om, raw, slen) ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
    }
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR ||
        OS_MBUF_PKTLEN(ctxt->om) < BLE_SEC_AEAD_OVERHEAD ||
        ble_hs_mbuf_to_flat(ctxt->om, raw, sizeof(raw), &raw_size))
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    uint8_t chr_id = reply_char ? 9 : 8;
    if (!ble_sec_open(serial, chr_id, raw, raw_size, packet, sizeof(packet), &size))
        return EPASS_ATT_ERR_AEAD_FAILED;
    if ((reply_char && size != 6) || (!reply_char && size <= 8)) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    memcpy(&id, packet, 4);
    memcpy(&offset, packet + (reply_char ? 4 : 6), 2);
    if (!id) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    if (!reply_char) {
        memcpy(&total, packet + 4, 2);
        if (total < 33 || total > BMC_FILES_SIZE || offset > total || size - 8 > (size_t)(total - offset))
            return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    /* GAP and GATT callbacks are serialized on the NimBLE host. The worker owns detached jobs. */
    if (!reply_char && !offset && !file_session) {
        ble_file_t *fresh = calloc(1, sizeof(*fresh));
        if (!fresh) return BLE_ATT_ERR_INSUFFICIENT_RES;
        portENTER_CRITICAL(&state_lock);
        file_session = fresh;
        portEXIT_CRITICAL(&state_lock);
    }
    portENTER_CRITICAL(&state_lock);
    ble_file_t *f = file_session;
    if (conn != connection || !f) {
        portEXIT_CRITICAL(&state_lock);
        return BLE_ATT_ERR_UNLIKELY;
    }
    if (reply_char) {
        bool ok = id == f->id && f->state == FILE_READY && offset < f->total;
        if (ok) f->offset = offset;
        portEXIT_CRITICAL(&state_lock);
        return ok ? 0 : BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    if (file_worker_busy) {
        portEXIT_CRITICAL(&state_lock);
        return BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    if (!offset) {
        f->id = id;
        f->total = total;
        f->received = f->offset = 0;
        f->state = FILE_ASSEMBLING;
    }
    if (f->state != FILE_ASSEMBLING || f->id != id || f->total != total || f->received != offset) {
        portEXIT_CRITICAL(&state_lock);
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    memcpy(f->data + offset, packet + 8, size - 8);
    f->received += (uint16_t)(size - 8);
    bool complete = f->received == total;
    portEXIT_CRITICAL(&state_lock);
    if (!complete) return 0;
    if (!ble_file_request(f->data, total, id)) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    portENTER_CRITICAL(&state_lock);
    f->state = FILE_WORKING;
    file_worker_busy = true;
    portEXIT_CRITICAL(&state_lock);
    debug_job_t job = {.file = f, .connection_id = serial};
    if (xQueueSend(jobs, &job, 0) == pdTRUE) return 0;
    portENTER_CRITICAL(&state_lock);
    f->state = FILE_FAILED;
    file_worker_busy = false;
    portEXIT_CRITICAL(&state_lock);
    return BLE_ATT_ERR_INSUFFICIENT_RES;
}

static void run_file_job(ble_file_t *f, uint32_t owner)
{
    portENTER_CRITICAL(&state_lock);
    bool current = connection != BLE_HS_CONN_HANDLE_NONE &&
                   connection_serial == owner && file_session == f;
    portEXIT_CRITICAL(&state_lock);
    uint8_t *reply;
    size_t size = 0;
    esp_err_t rc = !current || app_ota_pending() ? ESP_ERR_INVALID_STATE :
        bmc_files_acquire(f->data, f->total, &reply, &size);
    if (rc == ESP_OK) {
        if (size < 32 || size > sizeof(f->data) || memcmp(f->data, reply, 12)) rc = ESP_ERR_INVALID_RESPONSE;
        else memcpy(f->data, reply, size);
        bmc_files_release();
    }
    portENTER_CRITICAL(&state_lock);
    bool detached = file_session != f;
    if (!detached) {
        f->total = size <= sizeof(f->data) ? (uint16_t)size : 0;
        f->state = rc == ESP_OK ? FILE_READY : FILE_FAILED;
    }
    file_worker_busy = false;
    portEXIT_CRITICAL(&state_lock);
    if (detached) free(f);
}

static const uint8_t hid_map[] = {
    0x05,0x01,0x09,0x02,0xa1,0x01,0x85,0x01,0x09,0x01,0xa1,0x00,
    0x05,0x09,0x19,0x01,0x29,0x03,0x15,0x00,0x25,0x01,0x95,0x03,0x75,0x01,0x81,0x02,
    0x95,0x01,0x75,0x05,0x81,0x03,0x05,0x01,0x09,0x30,0x09,0x31,0x09,0x38,
    0x15,0x81,0x25,0x7f,0x75,0x08,0x95,0x03,0x81,0x06,0xc0,0xc0,
    0x05,0x01,0x09,0x06,0xa1,0x01,0x85,0x02,0x05,0x07,0x19,0xe0,0x29,0xe7,
    0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x08,0x81,0x02,0x75,0x08,0x95,0x01,0x81,0x03,
    0x19,0x00,0x29,0x65,0x15,0x00,0x25,0x65,0x75,0x08,0x95,0x06,0x81,0x00,0xc0,
};

static int hid_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    static const uint8_t info[] = {0x11, 0x01, 0, 2};
    static const uint8_t idle[8] = {0};
    const uint8_t ref[] = {(uintptr_t)arg, 1};
    const uint8_t *data = idle;
    size_t size = ref[0] == 1 ? 4 : 8;
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_DSC) {
        data = ref;
        size = sizeof(ref);
    } else if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        uint8_t value;
        if (OS_MBUF_PKTLEN(ctxt->om) != 1 || os_mbuf_copydata(ctxt->om, 0, 1, &value) || value > 1)
            return BLE_ATT_ERR_UNLIKELY;
        portENTER_CRITICAL(&state_lock);
        hid_suspended = !value;
        portEXIT_CRITICAL(&state_lock);
        return 0;
    } else if (ble_uuid_u16(ctxt->chr->uuid) == 0x2a4a) {
        data = info;
        size = sizeof(info);
    } else if (ble_uuid_u16(ctxt->chr->uuid) == 0x2a4b) {
        data = hid_map;
        size = sizeof(hid_map);
    }
    return os_mbuf_append(ctxt->om, data, size) ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
}

static esp_err_t cast_command(const char *command, uint32_t owner, char *reply, size_t capacity)
{
    uint8_t bond[8];
    if (!ble_sec_active_bond(owner, bond)) return ESP_ERR_INVALID_STATE;
    uint64_t now = now_ms();
    const char *result = NULL;
    portENTER_CRITICAL(&state_lock);
    uint16_t conn = connection_serial == owner ? connection : BLE_HS_CONN_HANDLE_NONE;
    bool mouse = hid_notify[0], keyboard = hid_notify[1];
    bool enabled = !hid_suspended;
    if (conn == BLE_HS_CONN_HANDLE_NONE) goto done;
    if (!strcmp(command, "prepare") && (cast.phase == HIDDEN || cast.phase == RETURNING)) {
        if (bmc_link_display_owner() != owner) {
            result = "idle";
            goto done;
        }
        memcpy(cast.bond, bond, sizeof(bond));
        cast.owner = owner;
        cast.phase = ARMED;
        cast.deadline = now + 1200;
        result = "switch";
    } else if (memcmp(bond, cast.bond, sizeof(bond)) == 0) {
        if (!strcmp(command, "on") && cast.phase == WAIT_HID && now < cast.deadline &&
            bmc_link_move_ap_owner(cast.owner, owner, true)) {
            cast.owner = owner;
            cast.phase = USING_HID;
            cast.deadline = now + 45000;
            result = "pair";
        } else if (!strcmp(command, "restore") && cast.phase == RETURNING && now < cast.deadline) {
            bool moved = bmc_link_move_ap_owner(cast.owner, owner, false);
            cast.phase = HIDDEN;
            result = moved ? "restored" : "idle";
        } else if (!strcmp(command, "off") && (cast.phase == WAIT_HID || cast.phase == USING_HID)) {
            cast.phase = EXIT_HID;
            cast.deadline = now + 200;
            result = "off";
        } else if (!strcmp(command, "status") && cast.phase == USING_HID &&
                   cast.owner == owner && now < cast.deadline && bmc_link_display_owner() == owner) {
            cast.deadline = now + 15000;
            result = "status";
        }
    }
done:
    portEXIT_CRITICAL(&state_lock);
    if (!result) return ESP_ERR_INVALID_STATE;
    if (!strcmp(result, "status")) {
        struct ble_gap_conn_desc desc;
        bool secure = !ble_gap_conn_find(conn, &desc) && desc.sec_state.encrypted && desc.sec_state.bonded;
        snprintf(reply, capacity, "secure=%d mouse=%d keyboard=%d enabled=%d", secure, mouse, keyboard, enabled);
    } else {
        snprintf(reply, capacity, "%s", result);
    }
    return ESP_OK;
}

esp_err_t ble_display_input(const char *command, uint32_t owner, char *reply, size_t capacity)
{
    if (!strncmp(command, "display-hid ", 12)) return cast_command(command + 12, owner, reply, capacity);
    uint8_t bond[8];
    if (strncmp(command, "ble-hid ", 8) || !owner || !ble_sec_active_bond(owner, bond)) return ESP_ERR_INVALID_STATE;
    portENTER_CRITICAL(&state_lock);
    uint16_t conn = connection_serial == owner ? connection : BLE_HS_CONN_HANDLE_NONE;
    bool mouse = hid_notify[0], keyboard = hid_notify[1];
    bool enabled = cast.phase == USING_HID && cast.owner == owner && now_ms() < cast.deadline &&
                   !hid_suspended && !memcmp(bond, cast.bond, sizeof(bond));
    portEXIT_CRITICAL(&state_lock);
    struct ble_gap_conn_desc desc;
    if (!enabled || conn == BLE_HS_CONN_HANDLE_NONE || ble_gap_conn_find(conn, &desc) ||
        !desc.sec_state.encrypted || !desc.sec_state.bonded) return ESP_ERR_INVALID_STATE;
    const char *hex = command + 8;
    size_t len = strlen(hex);
    if (len != 10 && len != 18) return ESP_ERR_INVALID_ARG;
    uint8_t report[9];
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i += 2) {
        const char *hi = strchr(digits, hex[i]), *lo = strchr(digits, hex[i + 1]);
        if (!hi || !lo) return ESP_ERR_INVALID_ARG;
        report[i / 2] = (hi - digits) * 16 + (lo - digits);
    }
    unsigned index = len == 18;
    if (report[0] != index + 1 || !(index ? keyboard : mouse)) return ESP_ERR_INVALID_STATE;
    /* HOGP uses the Report Reference descriptor in place of the USB report ID. */
    struct os_mbuf *om = ble_hs_mbuf_from_flat(report + 1, len / 2 - 1);
    return om && !ble_gatts_notify_custom(conn, hid_handles[index], om) ? ESP_OK : ESP_FAIL;
}

#define HID_READ (BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC)
#define HID_INPUT(id) { .uuid = BLE_UUID16_DECLARE(0x2a4d), .access_cb = hid_access, .arg = (void *)(id), \
    .flags = HID_READ | BLE_GATT_CHR_F_NOTIFY | BLE_GATT_CHR_F_NOTIFY_INDICATE_ENC, \
    .val_handle = &hid_handles[(id)-1], .descriptors = (struct ble_gatt_dsc_def[]){ \
        { .uuid = BLE_UUID16_DECLARE(0x2908), .att_flags = BLE_ATT_F_READ | BLE_ATT_F_READ_ENC, \
          .access_cb = hid_access, .arg = (void *)(id) }, {0} } }

static const struct ble_gatt_svc_def services[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &service_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {.uuid = &rx_uuid.u, .access_cb = access_characteristic, .flags = BLE_GATT_CHR_F_WRITE},
            {.uuid = &tx_uuid.u, .access_cb = access_characteristic, .flags = BLE_GATT_CHR_F_NOTIFY, .val_handle = &tx_handle},
            {.uuid = &control_uuid.u, .access_cb = access_characteristic, .arg = (void *)1, .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE},
            {.uuid = &log_uuid.u, .access_cb = access_characteristic, .flags = BLE_GATT_CHR_F_NOTIFY, .val_handle = &log_handle},
            {.uuid = &upload_uuid.u, .access_cb = access_ota, .flags = BLE_GATT_CHR_F_WRITE},
            {.uuid = &ota_status_uuid.u, .access_cb = access_ota, .arg = (void *)1, .flags = BLE_GATT_CHR_F_READ},
            {.uuid = &file_request_uuid.u, .access_cb = access_file, .flags = BLE_GATT_CHR_F_WRITE},
            {.uuid = &file_reply_uuid.u, .access_cb = access_file, .arg = (void *)1, .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE},
            {.uuid = &auth_uuid.u, .access_cb = access_auth, .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_NOTIFY, .val_handle = &auth_handle},
            {0},
        },
    },
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &hid_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {.uuid = BLE_UUID16_DECLARE(0x2a4a), .access_cb = hid_access, .flags = HID_READ},
            {.uuid = BLE_UUID16_DECLARE(0x2a4b), .access_cb = hid_access, .flags = HID_READ},
            {.uuid = BLE_UUID16_DECLARE(0x2a4c), .access_cb = hid_access,
             .flags = BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_WRITE_ENC},
            HID_INPUT(1), HID_INPUT(2), {0},
        },
    },
    {0},
};

static void worker_task(void *arg)
{
    (void)arg;
    debug_job_t job;
    while (xQueueReceive(jobs, &job, portMAX_DELAY) == pdTRUE) {
        if (job.auth) {
            uint8_t reply[BLE_SEC_AUTH_MAX];
            size_t rlen = ble_sec_auth_write(job.connection_id, now_ms(), job.data, job.len,
                                             reply, sizeof(reply));
            portENTER_CRITICAL(&state_lock);
            auth_pending_conn_id = job.connection_id;
            auth_pending_notify_len = rlen;
            if (rlen) memcpy(auth_pending_notify, reply, rlen);
            portEXIT_CRITICAL(&state_lock);
            xSemaphoreGive(auth_done);
            continue;
        }
        if (job.file) { run_file_job(job.file, job.connection_id); continue; }
        if (!job.control) {
            esp_err_t rc = callbacks.uart_write(job.connection_id, job.data, job.len);
            if (rc != ESP_OK) {
                portENTER_CRITICAL(&state_lock);
                ++dropped;
                portEXIT_CRITICAL(&state_lock);
            }
            continue;
        }
        char result[BLE_SEC_CONTROL_PLAIN_MAX + 1] = {0};
        if (job.connection_id != ble_debug_connection_id()) continue;
        esp_err_t rc = callbacks.command(job.connection_id, (const char *)job.data, result + 6, sizeof(result) - 6);
        result[sizeof(result) - 1] = 0;
        size_t length = strlen(result + 6);
        if (rc == ESP_OK) {
            memmove(result + 3, result + 6, length + 1);
            memcpy(result, "OK ", 3);
        } else {
            memcpy(result, "ERROR ", 6);
        }
        seal_control_response(job.connection_id, result);
        portENTER_CRITICAL(&state_lock);
        if (connection != BLE_HS_CONN_HANDLE_NONE && connection_serial == job.connection_id)
            command_busy = false;
        portEXIT_CRITICAL(&state_lock);
    }
    vTaskDelete(NULL);
}

static void on_sync(void)
{
    if (ble_hs_util_ensure_addr(0) || ble_hs_id_infer_auto(0, &own_addr_type)) goto failed;
    /* Keep the system's HID bond on the public address. Management must never reuse its GATT cache. */
    uint8_t addr[32];
    if (!ble_crypto_sha256(device_bt_mac, sizeof(device_bt_mac), addr)) goto failed;
    addr[5] |= 0xc0;
    if (ble_hs_id_set_rnd(addr) || ble_gatts_find_svc(&hid_uuid.u, &hid_service)) goto failed;
    portENTER_CRITICAL(&state_lock);
    cast.phase = HIDDEN;
    sync_retry = false;
    adv_synced = true;
    portEXIT_CRITICAL(&state_lock);
    resume_advertising(false);
    return;
failed:
    portENTER_CRITICAL(&state_lock);
    adv_synced = false;
    sync_retry = true;
    sync_failed_at = xTaskGetTickCount();
    portEXIT_CRITICAL(&state_lock);
}

static void on_reset(int reason)
{
    (void)reason;
    portENTER_CRITICAL(&state_lock);
    adv_synced = false;
    portEXIT_CRITICAL(&state_lock);
    reset_state();
}

static void host_task(void *arg)
{
    (void)arg;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static struct ble_npl_event hci_pause, hci_enter;

static bool hci_idle_locked(void)
{
    return adv_synced && !adv_updating && !stop_started && !bmc_flight_mode() &&
           connection == BLE_HS_CONN_HANDLE_NONE && cast.phase == HIDDEN &&
           !command_busy && !file_worker_busy;
}

static void hci_takeover(struct ble_npl_event *event)
{
    /* A complete event-queue turn after stopping GAP lets a racing local
     * connection win. Never transfer an existing management or HID link. */
    bool idle = event == &hci_enter && !ble_gap_adv_active();
#if CONFIG_BT_NIMBLE_EXT_ADV
    idle = idle && !ble_gap_ext_adv_active(BLE_INST_PASS) && !ble_gap_disc_active();
#endif
    portENTER_CRITICAL(&state_lock);
    bool ready = idle && hci_idle_locked();
    if (ready) adv_synced = adv_pending = sync_retry = false;
    portEXIT_CRITICAL(&state_lock);
    if (ready) bmc_pass_set_rf_status(BMC_PASS_RF_OFF, false, false, 0, 0);

    /* Stay on the NimBLE event task, with its GATT database and memory pools
     * intact. The SPI task and the controller continue to run independently. */
    bmc_hci_run(ready);
    portENTER_CRITICAL(&state_lock);
    hci_pending = false;
    adv_pending = true;
    portEXIT_CRITICAL(&state_lock);
    if (ready) ble_hs_sched_reset(BLE_HS_EUNKNOWN);
}

static void hci_stop_gap(struct ble_npl_event *event)
{
    bool ok = !ble_gap_adv_active() || !ble_gap_adv_stop();
#if CONFIG_BT_NIMBLE_EXT_ADV
    if (ble_gap_ext_adv_active(BLE_INST_PASS) && ble_gap_ext_adv_stop(BLE_INST_PASS)) ok = false;
    if (ble_gap_disc_active() && ble_gap_disc_cancel()) ok = false;
#endif
    if (ok) ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &hci_enter);
    else hci_takeover(event);
}

esp_err_t ble_debug_hci_request(void)
{
    portENTER_CRITICAL(&state_lock);
    bool idle = !hci_pending && hci_idle_locked();
    bool restoring = hci_pending || !adv_synced || adv_updating;
    if (idle) hci_pending = true;
    portEXIT_CRITICAL(&state_lock);
    if (idle) ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &hci_pause);
    return idle ? ESP_OK : restoring ? ESP_ERR_NOT_FINISHED : ESP_ERR_INVALID_STATE;
}

static bool reserve_hci_events(void)
{
#if CONFIG_BT_NIMBLE_MEMPOOL_RUNTIME_ALLOC && CONFIG_BT_NIMBLE_MEMPOOL_BLOCK_REUSED
    /* Legacy VHCI asserts if a control event can't be allocated. Populate its reuse pool before Wi-Fi. */
    uint8_t *events[CONFIG_BT_NIMBLE_TRANSPORT_EVT_COUNT];
    size_t count = 0;
    while (count < CONFIG_BT_NIMBLE_TRANSPORT_EVT_COUNT) {
        uint8_t *event = ble_transport_alloc_evt(0);
        if (!event) break;
        /* The transport selects the pool to return to from the HCI event opcode. */
        event[0] = BLE_HCI_EVCODE_COMMAND_COMPLETE;
        events[count++] = event;
    }
    bool complete = count == CONFIG_BT_NIMBLE_TRANSPORT_EVT_COUNT;
    while (count) ble_transport_free(BLE_HCI_EVT, events[--count]);
    return complete;
#else
    return true;
#endif
}

esp_err_t ble_debug_init(const ble_debug_callbacks_t *cb)
{
    if (!cb || !cb->uart_write || !cb->command) return ESP_ERR_INVALID_ARG;
    if (jobs) return ESP_ERR_INVALID_STATE;
    esp_err_t mac_rc = esp_read_mac(device_bt_mac, ESP_MAC_BT);
    if (mac_rc != ESP_OK) return mac_rc;
    if (!ble_sec_init(device_bt_mac)) return ESP_FAIL;
    jobs = xQueueCreate(8, sizeof(debug_job_t));
    auth_done = xSemaphoreCreateBinary();
    if (!jobs || !auth_done) {
        if (jobs) vQueueDelete(jobs);
        if (auth_done) vSemaphoreDelete(auth_done);
        jobs = NULL;
        auth_done = NULL;
        return ESP_ERR_NO_MEM;
    }
    callbacks = *cb;
    esp_err_t rc = nimble_port_init();
    if (rc != ESP_OK) goto fail;
    if (!reserve_hci_events()) {
        rc = ESP_ERR_NO_MEM;
        nimble_port_deinit();
        goto fail;
    }
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = ble_hs_cfg.sm_our_key_dist;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_store_config_init();
    ble_svc_gap_init();
    ble_svc_gatt_init();
    char init_name[30];
    bool complete = true;
    ble_sec_scan_name(init_name, &complete);
    if (ble_svc_gap_device_name_set(init_name) || ble_att_set_preferred_mtu(PAYLOAD_MAX + 3) ||
        ble_gatts_count_cfg(services) || ble_gatts_add_svcs(services)) {
        rc = ESP_FAIL;
        nimble_port_deinit();
        goto fail;
    }
    if (xTaskCreate(worker_task, "ble_debug", 8192, NULL, 4, NULL) != pdPASS) {
        rc = ESP_ERR_NO_MEM;
        nimble_port_deinit();
        goto fail;
    }
    ble_npl_event_init(&hci_pause, hci_stop_gap, NULL);
    ble_npl_event_init(&hci_enter, hci_takeover, NULL);
    nimble_port_freertos_init(host_task);
    /* Keep the boot counter armed until the asynchronous address and GATT
     * setup succeeds. The caller restarts on timeout, reclaiming both tasks. */
    TickType_t started = xTaskGetTickCount();
    while (!poll_sync()) {
        if (xTaskGetTickCount() - started >= pdMS_TO_TICKS(2000)) return ESP_ERR_TIMEOUT;
        vTaskDelay(1);
    }
    return ESP_OK;
fail:
    vQueueDelete(jobs);
    vSemaphoreDelete(auth_done);
    jobs = NULL;
    auth_done = NULL;
    return rc;
}

static esp_err_t stop_result = ESP_ERR_NOT_FINISHED;
static bool host_stopped;

static void stop_task(void *arg)
{
    (void)arg;
    int rc = host_stopped ? 0 : nimble_port_stop();
    esp_err_t result = ESP_FAIL;
    if (!rc) {
        if (!host_stopped) {
            reset_state();
            host_stopped = true;
        }
        /* Deep sleep resets the host; freeing its pools here can abort on outstanding blocks. */
        result = esp_bt_controller_disable();
    }
    portENTER_CRITICAL(&state_lock);
    stop_result = result;
    portEXIT_CRITICAL(&state_lock);
    vTaskDelete(NULL);
}

esp_err_t ble_debug_stop(void)
{
    if (!jobs) return ESP_OK;
    /* NimBLE waits on its host task; keep the power manager's watchdog alive. */
    portENTER_CRITICAL(&state_lock);
    bool start = !stop_started;
    if (start) {
        stop_started = true;
        stop_result = ESP_ERR_NOT_FINISHED;
        adv_synced = false;
        adv_pending = false;
    }
    portEXIT_CRITICAL(&state_lock);
    if (start && xTaskCreate(stop_task, "ble_stop", 4096, NULL, 4, NULL) != pdPASS) {
        portENTER_CRITICAL(&state_lock);
        stop_started = false;
        portEXIT_CRITICAL(&state_lock);
        return ESP_ERR_NO_MEM;
    }
    portENTER_CRITICAL(&state_lock);
    esp_err_t result = stop_result;
    /* Report a completed failure once. The next sleep poll can retry. */
    if (result != ESP_ERR_NOT_FINISHED && result != ESP_OK) stop_started = false;
    portEXIT_CRITICAL(&state_lock);
    return result;
}

/* Notifications and ATT responses both start in MSYS_1. The total in
 * use is an upper bound on busy MSYS_1 blocks. Stop feeding the bulk queue
 * early so control traffic can still get buffers. send_history will retry. */
static bool stream_has_room(void)
{
    int used = os_msys_count() - os_msys_num_free();
    return used < (CONFIG_BT_NIMBLE_MSYS_1_BLOCK_COUNT + 1) / 2;
}

static esp_err_t publish(const uint8_t *data, size_t len, bool log)
{
    if (!data && len) return ESP_ERR_INVALID_ARG;
    uint8_t chr_id = log ? 5 : 3;
    while (len) {
        portENTER_CRITICAL(&state_lock);
        uint16_t conn = connection;
        uint32_t serial = connection_serial;
        uint16_t cur_mtu = mtu;
        bool subscribed = log ? log_notify : uart_notify;
        portEXIT_CRITICAL(&state_lock);
        if (conn == BLE_HS_CONN_HANDLE_NONE || !subscribed || !ble_sec_is_authenticated(serial))
            return ESP_ERR_INVALID_STATE;
        if (cur_mtu <= 3 + BLE_SEC_AEAD_OVERHEAD) return ESP_ERR_INVALID_STATE;
        size_t chunk = (size_t)(cur_mtu - 3 - BLE_SEC_AEAD_OVERHEAD);
        if (chunk > BLE_SEC_MAX_PLAINTEXT) chunk = BLE_SEC_MAX_PLAINTEXT;
        if (chunk > len) chunk = len;
        if (!stream_has_room()) return ESP_ERR_NO_MEM;
        uint8_t sealed[PAYLOAD_MAX];
        size_t slen = 0;
        if (!ble_sec_seal(serial, chr_id, data, chunk, sealed, sizeof(sealed), &slen))
            return ESP_FAIL;
        struct os_mbuf *om = ble_hs_mbuf_from_flat(sealed, slen);
        int rc = om ? ble_gatts_notify_custom(conn, log ? log_handle : tx_handle, om) : BLE_HS_ENOMEM;
        if (rc) {
            portENTER_CRITICAL(&state_lock);
            dropped += (len + chunk - 1) / chunk;
            portEXIT_CRITICAL(&state_lock);
            return ESP_FAIL;
        }
        data += chunk;
        len -= chunk;
    }
    return ESP_OK;
}

esp_err_t ble_debug_publish_uart(const uint8_t *data, size_t len) { return publish(data, len, false); }
esp_err_t ble_debug_publish_log(const uint8_t *data, size_t len) { return publish(data, len, true); }

#define STATE_GETTER(type, name, expression) \
    type name(void) { \
        portENTER_CRITICAL(&state_lock); \
        type value = (expression); \
        portEXIT_CRITICAL(&state_lock); \
        return value; \
    }
STATE_GETTER(bool, ble_debug_connected, connection != BLE_HS_CONN_HANDLE_NONE)
STATE_GETTER(uint32_t, ble_debug_connection_id, connection == BLE_HS_CONN_HANDLE_NONE ? 0 : connection_serial)
STATE_GETTER(bool, ble_debug_uart_subscribed, uart_notify)
STATE_GETTER(bool, ble_debug_log_subscribed, log_notify)
STATE_GETTER(uint16_t, ble_debug_mtu, mtu)
STATE_GETTER(uint32_t, ble_debug_dropped, dropped)

#if CONFIG_BT_NIMBLE_EXT_ADV && CONFIG_BT_NIMBLE_ROLE_OBSERVER
static bmc_pass_rf_tier_t applied_pass_adv_tier = BMC_PASS_RF_OFF;
static bmc_pass_rf_tier_t applied_pass_scan_tier = BMC_PASS_RF_OFF;
static ble_addr_t pass_rnd_addr;
static bool pass_addr_ready;
static volatile bool pocket_synced;
static volatile bool pocket_fresh_seen;
static uint8_t pocket_own_addr_type;

static int pass_adv_event(struct ble_gap_event *event, void *arg)
{
    (void)event;
    (void)arg;
    return 0;
}

static int pass_scan_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    if (event->type != BLE_GAP_EVENT_EXT_DISC) return 0;
    const struct ble_gap_ext_disc_desc *d = &event->ext_disc;
    uint8_t status;
    if (d->data_status == BLE_GAP_EXT_ADV_DATA_STATUS_COMPLETE)
        status = BMC_PASS_EXT_DISC_COMPLETE;
    else if (d->data_status == BLE_GAP_EXT_ADV_DATA_STATUS_INCOMPLETE)
        status = BMC_PASS_EXT_DISC_INCOMPLETE;
    else
        status = BMC_PASS_EXT_DISC_TRUNCATED;

    uint8_t addr_key[7];
    addr_key[0] = d->addr.type;
    memcpy(addr_key + 1, d->addr.val, 6);
    bool fresh = false;
    if (bmc_pass_ingest_ext_disc(addr_key, d->sid, status, d->data, d->length_data,
                                 d->rssi, 0, &fresh) && fresh) {
        pocket_fresh_seen = true;
    }
    return 0;
}

static int configure_pass_tx(bool awake, uint32_t itvl_min_ms, uint32_t itvl_max_ms)
{
    /* Stop first so a failed stop cannot consume a pending card refresh. */
    int rc;
    if (ble_gap_ext_adv_active(BLE_INST_PASS)) {
        rc = ble_gap_ext_adv_stop(BLE_INST_PASS);
        if (rc) return rc;
        if (ble_gap_ext_adv_active(BLE_INST_PASS)) return BLE_HS_EAGAIN;
    }
    uint8_t adv_buf[BMC_PASS_MAX_ADV_BYTES];
    size_t adv_len = 0;
    if (!bmc_pass_build_tx_adv(awake, adv_buf, sizeof(adv_buf), &adv_len, NULL, true))
        return BLE_HS_EINVAL;
    if (!pass_addr_ready) {
        rc = ble_hs_id_gen_rnd(1, &pass_rnd_addr);
        if (rc) return rc;
        pass_addr_ready = true;
    }

    struct ble_gap_ext_adv_params params = {
        .connectable = 0,
        .scannable = 0,
        .legacy_pdu = 0,
        .own_addr_type = BLE_OWN_ADDR_RANDOM,
        .itvl_min = BLE_GAP_ADV_ITVL_MS(itvl_min_ms),
        .itvl_max = BLE_GAP_ADV_ITVL_MS(itvl_max_ms),
        .primary_phy = BLE_HCI_LE_PHY_1M,
        .secondary_phy = BLE_HCI_LE_PHY_2M,
        .sid = 1,
    };
    rc = ble_gap_ext_adv_configure(BLE_INST_PASS, &params, NULL, pass_adv_event, NULL);
    if (rc) return rc;
    rc = ble_gap_ext_adv_set_addr(BLE_INST_PASS, &pass_rnd_addr);
    if (rc) return rc;
    struct os_mbuf *om = ble_hs_mbuf_from_flat(adv_buf, adv_len);
    if (!om) return BLE_HS_ENOMEM;
    rc = ble_gap_ext_adv_set_data(BLE_INST_PASS, om);
    if (rc) return rc;
    return ble_gap_ext_adv_start(BLE_INST_PASS, 0, 0);
}

static int configure_pass_scan(uint8_t addr_type, uint16_t itvl_ms, uint16_t win_ms)
{
    if (ble_gap_disc_active()) {
        int rc = ble_gap_disc_cancel();
        if (rc) return rc;
        if (ble_gap_disc_active()) return BLE_HS_EAGAIN;
    }
    struct ble_gap_ext_disc_params uncoded = {
        .itvl = BLE_GAP_SCAN_ITVL_MS(itvl_ms),
        .window = BLE_GAP_SCAN_WIN_MS(win_ms),
        .passive = 1,
    };
    return ble_gap_ext_disc(addr_type, 0, 0, 0, 0, 0, &uncoded, NULL, pass_scan_event, NULL);
}

void ble_debug_poll_pass(bool app_ready, bool high_throughput_busy)
{
    static uint64_t last_poll_ms;
    uint64_t cur_ms = now_ms();
    if (last_poll_ms && cur_ms > last_poll_ms) {
        uint64_t delta = cur_ms - last_poll_ms;
        if (delta > 60000) delta = 60000;
        bmc_pass_advance_time((uint32_t)delta, false);
    }
    last_poll_ms = cur_ms;

    portENTER_CRITICAL(&state_lock);
    bool synced = adv_synced && !stop_started;
    bool global_off = bmc_flight_mode() || adv_policy == ADV_OFF;
    bool connected = connection != BLE_HS_CONN_HANDLE_NONE;
    portEXIT_CRITICAL(&state_lock);

    if (!synced) {
        applied_pass_adv_tier = BMC_PASS_RF_OFF;
        applied_pass_scan_tier = BMC_PASS_RF_OFF;
        bool adv_active = ble_gap_ext_adv_active(BLE_INST_PASS);
        bool scan_active = ble_gap_disc_active();
        bmc_pass_set_rf_status(BMC_PASS_RF_OFF, adv_active, scan_active,
                               adv_active ? BLE_HS_ENOTSYNCED : 0, scan_active ? BLE_HS_ENOTSYNCED : 0);
        return;
    }

    static TickType_t last_rf_attempt;
    TickType_t now_ticks = xTaskGetTickCount();
    if (now_ticks - last_rf_attempt < pdMS_TO_TICKS(200)) return;
    last_rf_attempt = now_ticks;

    bool busy = high_throughput_busy || ble_sec_need_fast_adv();
    bmc_pass_rf_tier_t target = global_off ? BMC_PASS_RF_OFF :
        bmc_pass_compute_rf_tier(app_ready, connected, busy);
    bool want_active = target == BMC_PASS_RF_L1 || target == BMC_PASS_RF_L2;
    int adv_err = 0, scan_err = 0;
    if (!want_active) {
        if (ble_gap_ext_adv_active(BLE_INST_PASS))
            adv_err = ble_gap_ext_adv_stop(BLE_INST_PASS);
        if (ble_gap_disc_active())
            scan_err = ble_gap_disc_cancel();
    } else {
        uint8_t dummy[4];
        size_t dummy_len = 0;
        bool tx_dirty = false;
        (void)bmc_pass_build_tx_adv(true, dummy, sizeof(dummy), &dummy_len, &tx_dirty, false);

        if (!ble_gap_ext_adv_active(BLE_INST_PASS) || applied_pass_adv_tier != target || tx_dirty) {
            uint32_t lo = target == BMC_PASS_RF_L1 ? 350 : 800;
            uint32_t hi = target == BMC_PASS_RF_L1 ? 450 : 1000;
            adv_err = configure_pass_tx(true, lo, hi);
        }
        if (!ble_gap_disc_active() || applied_pass_scan_tier != target) {
            uint16_t itvl = target == BMC_PASS_RF_L1 ? 1000 : 4000;
            uint16_t win  = target == BMC_PASS_RF_L1 ? 180  : 140;
            scan_err = configure_pass_scan(own_addr_type, itvl, win);
        }
    }

    /* A successful return alone does not prove activity. Keep the old tier on
     * failed stops, and forget it if a restart left that side inactive. */
    bool adv_active = ble_gap_ext_adv_active(BLE_INST_PASS);
    bool scan_active = ble_gap_disc_active();
    if (!adv_err && adv_active != want_active) adv_err = BLE_HS_EAGAIN;
    if (!scan_err && scan_active != want_active) scan_err = BLE_HS_EAGAIN;
    if (!adv_active) applied_pass_adv_tier = BMC_PASS_RF_OFF;
    else if (!adv_err) applied_pass_adv_tier = target;
    if (!scan_active) applied_pass_scan_tier = BMC_PASS_RF_OFF;
    else if (!scan_err) applied_pass_scan_tier = target;
    bmc_pass_set_rf_status(target, adv_active, scan_active, adv_err, scan_err);
}

static void pocket_on_sync(void)
{
    if (ble_hs_util_ensure_addr(0) || ble_hs_id_infer_auto(0, &pocket_own_addr_type))
        return;
    pocket_synced = true;
}

void ble_debug_pocket_pulse(bool (*abort_requested)(void))
{
    if (jobs) return;
    uint8_t probe[BMC_PASS_MAX_ADV_BYTES];
    size_t probe_len = 0;
    if (!bmc_pass_build_tx_adv(false, probe, sizeof(probe), &probe_len, NULL, false))
        return;

    pocket_synced = false;
    pocket_fresh_seen = false;
    pass_addr_ready = false;

    if (nimble_port_init() != ESP_OK) return;
    if (!reserve_hci_events()) {
        nimble_port_deinit();
        return;
    }
    ble_hs_cfg.sync_cb = pocket_on_sync;
    ble_hs_cfg.reset_cb = NULL;
    nimble_port_freertos_init(host_task);

    for (unsigned waited = 0; waited < 200 && !pocket_synced; waited += 10) {
        if (abort_requested && abort_requested()) goto shutdown;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (!pocket_synced) goto shutdown;

    (void)configure_pass_tx(false, 70, 90);
    (void)configure_pass_scan(pocket_own_addr_type, 100, 95);

    unsigned limit_ms = 260;
    for (unsigned elapsed = 0; elapsed < limit_ms; elapsed += 10) {
        if (abort_requested && abort_requested()) break;
        if (pocket_fresh_seen && limit_ms < 1200) limit_ms = 1200;
        vTaskDelay(pdMS_TO_TICKS(10));
    }

shutdown:
    if (pocket_synced) {
        if (ble_gap_disc_active()) (void)ble_gap_disc_cancel();
        if (ble_gap_ext_adv_active(BLE_INST_PASS)) (void)ble_gap_ext_adv_stop(BLE_INST_PASS);
    }
    if (!nimble_port_stop())
        (void)esp_bt_controller_disable();
}
#else
void ble_debug_poll_pass(bool app_ready, bool high_throughput_busy)
{
    (void)app_ready;
    (void)high_throughput_busy;
}
void ble_debug_pocket_pulse(bool (*abort_requested)(void))
{
    (void)abort_requested;
}
#endif
