/* Included in bmc_runtime_host.c to exercise the actual SPI framing, runtime
 * dispatch, GAP handoff and bridge. Only the radio and task scheduler are fake. */
#define ESP_ERR_NOT_FINISHED 0x10c
typedef struct {
    void (*notify_host_send_available)(void);
    int (*notify_host_recv)(uint8_t *, uint16_t);
} esp_vhci_host_callback_t;
static esp_vhci_host_callback_t vhci;
static bool controller_available, reset_timeout, flight, gap_fail;
static unsigned sent, radio_resets, host_resets, local_events;
static uint8_t last_sent[259];
static unsigned last_len;

static bool esp_vhci_host_check_send_available(void) { return controller_available; }
static void esp_vhci_host_send_packet(uint8_t *data, uint16_t len)
{
    assert(!critical_depth && len <= sizeof(last_sent));
    memcpy(last_sent, data, len);
    last_len = len;
    ++sent;
    if (len == 4 && !memcmp(data, "\x01\x03\x0c\x00", 4)) {
        ++radio_resets;
        uint8_t complete[] = {4, 14, 4, 1, 3, 12, 0};
        if (!reset_timeout) vhci.notify_host_recv(complete, sizeof(complete));
    }
}
esp_err_t __real_esp_vhci_host_register_callback(const esp_vhci_host_callback_t *cb)
{
    vhci = *cb;
    return ESP_OK;
}
static int receive_local(uint8_t *data, uint16_t len)
{
    assert(data && len && !critical_depth);
    ++local_events;
    return 0;
}
#define lock hci_lock
#include "../main/bmc_hci.c"
#undef lock

#define CONFIG_BT_NIMBLE_EXT_ADV 1
#define BLE_INST_PASS 1
#define BLE_HS_CONN_HANDLE_NONE 0xffff
#define BLE_HS_EUNKNOWN 1
static int state_lock;
static bool adv_synced, adv_pending, sync_retry, adv_updating, stop_started, hci_pending;
static bool command_busy, file_worker_busy, advertising, pass_adv, scanning;
static unsigned connection;
static struct { enum { HIDDEN, USING_HID } phase; } cast;
struct ble_npl_event { int dummy; };
static struct ble_npl_event *queued;
static void *nimble_port_get_dflt_eventq(void) { return &queued; }
static void ble_npl_eventq_put(void *q, struct ble_npl_event *ev)
{
    assert(q == &queued && !queued && !critical_depth);
    queued = ev;
}
static void ble_hs_sched_reset(int reason)
{
    assert(reason == BLE_HS_EUNKNOWN && !adv_synced && !hci_pending && !bmc_hci_active());
    ++host_resets;
    adv_synced = true;
}
bool bmc_flight_mode(void) { return flight; }
bool bmc_debug_hci_allowed(void) { return !maintenance && !flight && !ota_active; }
static bool ble_gap_adv_active(void) { return advertising; }
static int ble_gap_adv_stop(void) { if (!gap_fail) advertising = false; return gap_fail; }
static bool ble_gap_ext_adv_active(int instance) { assert(instance == 1); return pass_adv; }
static int ble_gap_ext_adv_stop(int instance) { assert(instance == 1); pass_adv = false; return 0; }
static bool ble_gap_disc_active(void) { return scanning; }
static int ble_gap_disc_cancel(void) { scanning = false; return 0; }
void bmc_pass_set_rf_status(bmc_pass_rf_tier_t tier, bool adv, bool scan, int a, int s)
{
    assert(!tier && !adv && !scan && !a && !s);
}
#include "takeover_under_test.h"

static void hci_step(void)
{
    struct ble_npl_event *event = queued;
    assert(event);
    queued = NULL;
    if (event == &hci_pause) hci_stop_gap(event);
    else hci_takeover(event);
}

static uint32_t sid = 100;
static uint8_t *const hci_reply = (uint8_t *)&response[24];
static void hci_request(unsigned op, unsigned id, const uint8_t *data, size_t n, int expected)
{
    make_frame(BMC_OP_HCI, lifecycle.epoch);
    frame[5] = BMC_HCI_HEADER + n;
    frame[24] = sid;
    frame[25] = id;
    frame[26] = op | n << 16;
    if (n) memcpy(&frame[27], data, n);
    sign_frame();
    send_frame();
    memcpy(response, published, sizeof(response));
    assert(response[2] == sequence && response[3] == 0x8000000a);
    assert(response[512] == esp_rom_crc32_le(0, (const uint8_t *)response, 2048));
    if (expected < 0) {
        assert(response[5] == 2 && !response[11]);
        return;
    }
    assert(!response[5] && !memcmp(&frame[24], &response[24], 9));
    assert(hci_reply[9] == expected && response[11] == 12u + le16(hci_reply + 10));
    if (op != RX || expected) assert(response[11] == 12);
    for (size_t i = 96 + response[11]; i < 2048; ++i) assert(!((uint8_t *)response)[i]);
}

static void hci_open(void)
{
    ++sid;
    advertising = pass_adv = scanning = true;
    hci_request(OPEN, 0, NULL, 0, AGAIN);
    hci_request(OPEN, 0, NULL, 0, AGAIN);
    assert(bmc_hci_active() && hci_pending);
    hci_step();
    assert(!advertising && !pass_adv && !scanning);
}

static bool test_compat;
static void hci_traffic(void)
{
    delay_hook = NULL;
    hci_request(OPEN, 0, NULL, 0, OK);
    ++sid;
    hci_request(OPEN, 0, NULL, 0, AGAIN);
    hci_request(CLOSE, 0, NULL, 0, EXPIRED);
    --sid;
    transact(1, 0);
    assert(!response[5] && response[4] == lifecycle.epoch);
    if (test_compat) hci_request(COMPAT, 0, NULL, 0, OK);
    hci_request(RX, 1, NULL, 0, AGAIN);
    hci_request(COMPAT, 0, NULL, 0, DENIED);
    uint8_t cmd[] = {1, 3, 0x10, 0};
    unsigned before = sent;
    hci_request(TX, 1, cmd, 3, DENIED);
    hci_request(TX, 2, cmd, 4, EXPIRED);
    controller_available = false;
    hci_request(TX, 1, cmd, 4, AGAIN);
    controller_available = true;
    hci_request(TX, 1, cmd, 4, OK);
    hci_request(TX, 1, cmd, 4, OK);
    assert(sent == before + 1 && last_len == 4 && !memcmp(cmd, last_sent, 4));
    cmd[1] = 1;
    hci_request(TX, 1, cmd, 4, DENIED);
    uint8_t feature[15] = {4, 14, 12, 1, 3, 0x10, 0, [11] = 0x60};
    vhci.notify_host_recv(feature, sizeof(feature));
    for (int i = 0; i < 2; ++i) {
        hci_request(RX, 1, NULL, 0, OK);
        assert(response[11] == 27 && hci_reply[12 + 11] == (test_compat ? 0x40 : 0x60));
    }
    uint8_t acl[256] = {2, 1, 0x20, 251, 0, [255] = 0x33};
    hci_request(TX, 2, acl, sizeof(acl) - 1, DENIED);
    hci_request(TX, 2, acl, sizeof(acl), OK);
    assert(last_len == sizeof(acl) && !memcmp(acl, last_sent, last_len));
    vhci.notify_host_recv(acl, sizeof(acl));
    hci_request(RX, 2, NULL, 0, OK);
    assert(response[11] == 268 && !memcmp(hci_reply + 12, acl, sizeof(acl)));
    uint8_t name[] = {1, 0x14, 0x0c, 0};
    before = sent;
    hci_request(TX, 3, name, sizeof(name), OK);
    if (test_compat) {
        assert(sent == before);
        hci_request(RX, 3, NULL, 0, OK);
        assert(response[11] == 267 && !memcmp(hci_reply + 19, "ePass Next BLE", 14));
    } else assert(sent == before + 1);
    uint8_t bad[7] = {4, 14, 4, 1, 0xff, 0xff, 1};
    vhci.notify_host_recv(bad, sizeof(bad));
    hci_request(RX, test_compat ? 4 : 3, NULL, 0, OK);
    assert(!memcmp(bad, hci_reply + 12, sizeof(bad)));
    hci_request(CLOSE, 0, NULL, 0, OK);
}

static void hci_overflow(void)
{
    delay_hook = NULL;
    uint8_t adv[] = {4, 0x3e, 2, 2, 0};
    uint8_t event[] = {4, 0x13, 1, 0};
    for (unsigned i = 0; i < 100; ++i) vhci.notify_host_recv(adv, sizeof(adv));
    assert(bridge->used == RX_SLOTS - 6);
    for (unsigned i = 0; i < 7; ++i) vhci.notify_host_recv(event, sizeof(event));
    hci_request(RX, 1, NULL, 0, FAULT);
}

static void hci_reboot(void)
{
    delay_hook = NULL;
    bmc_runtime_boot_seen();
    advance(1);
    assert(!bmc_runtime_app_ready() && bridge->closing);
}

static void test_hci(void)
{
    fresh();
    bmc_runtime_set_control(runtime_control);
    controller_available = adv_synced = true;
    connection = BLE_HS_CONN_HANDLE_NONE;
    esp_vhci_host_callback_t cb = {.notify_host_recv = receive_local};
    assert(__wrap_esp_vhci_host_register_callback(&cb) == ESP_OK);
    hci_request(OPEN, 0, NULL, 0, -1);
    transact(2, lifecycle.epoch);
    flight = true;
    hci_request(OPEN, 0, NULL, 0, -1);
    flight = false;
    connection = 1;
    hci_request(OPEN, 0, NULL, 0, DENIED);
    connection = BLE_HS_CONN_HANDLE_NONE;
    ++sid;
    cast.phase = USING_HID;
    hci_request(OPEN, 0, NULL, 0, DENIED);
    cast.phase = HIDDEN;
    ++sid;
    gap_fail = true;
    advertising = true;
    hci_request(OPEN, 0, NULL, 0, AGAIN);
    hci_step();
    hci_request(OPEN, 0, NULL, 0, DENIED);
    gap_fail = false;
    hci_open();
    connection = 1;
    hci_step();
    assert(!bmc_hci_active() && !radio_resets && !host_resets);
    connection = BLE_HS_CONN_HANDLE_NONE;
    for (unsigned i = 0; i < 6; ++i) {
        test_compat = i % 2;
        hci_open();
        delay_hook = hci_traffic;
        hci_step();
        assert(!bmc_hci_active() && !hci_pending && adv_synced);
        assert(radio_resets == 2 * (i + 1) && host_resets == i + 1);
        hci_request(RX, 1, NULL, 0, EXPIRED);
        vhci.notify_host_recv((uint8_t *)"x", 1);
        assert(local_events == i + 1);
    }
    hci_open();
    hci_step(); /* no polls: timeout */
    hci_request(RX, 1, NULL, 0, EXPIRED);
    hci_open();
    reset_timeout = true;
    hci_step();
    assert(!bmc_hci_active());
    hci_request(OPEN, 0, NULL, 0, FAULT);
    reset_timeout = false;
    hci_open();
    delay_hook = hci_overflow;
    hci_step();
    hci_open();
    delay_hook = hci_reboot;
    hci_step();
    assert(!critical_depth && !bmc_hci_active() && !hci_pending && adv_synced && !queued);
    bmc_runtime_set_control(NULL);
    puts("BMC HCI: SPI, VHCI, busy, replay, compatibility, overflow, expiry, recovery passed");
}
