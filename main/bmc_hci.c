#include "bmc_hci.h"
#include "ble_debug.h"
#include "esp_bt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdlib.h>
#include <string.h>

enum { OPEN = 1, COMPAT, TX, RX, CLOSE };
enum { OK, AGAIN, DENIED, FAULT, EXPIRED };
enum { H4_COMMAND = 1, H4_ACL = 2, H4_EVENT = 4 };
enum { SESSION_MS = 5000, RESET_MS = 750, RX_SLOTS = 20 };

/* The SPI format can also carry full-size classic ACL packets. The C3 only
 * has LE buffers. Size each slot for the largest LE ACL, command or event. */
typedef struct {
    uint16_t len;
    uint8_t data[259];
} packet_t;

typedef struct {
    packet_t rx[RX_SLOTS], last_tx, last_rx;
    unsigned head, used;
    uint32_t tx_id, rx_id;
    uint64_t until;
    bool compat, started, sending, closing;
    bool reset_pending, reset_ok;
} bridge_t;

/* SPI allocates the queue, the NimBLE task returns it after changing the
 * VHCI route back. All shared state, including the route, is under this lock. */
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static enum { LOCAL, QUIESCE, RESETTING, LIVE, RETURNING } phase;
static bridge_t *bridge;
static uint32_t session;
static uint8_t ended;
static esp_vhci_host_callback_t local;

static uint16_t le16(const uint8_t *p)
{
    return p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t le32(const uint8_t *p)
{
    return le16(p) | ((uint32_t)le16(p + 2) << 16);
}

static uint32_t next_id(uint32_t id)
{
    return id == UINT32_MAX ? 1 : id + 1;
}

static bool valid_h4(const uint8_t *data, size_t len, bool host)
{
    if (len < 3 || len > sizeof(((packet_t *)0)->data)) return false;
    if (data[0] == H4_ACL)
        return len >= 5 && len == 5u + le16(data + 3) && le16(data + 3) <= 251;
    if (host) return data[0] == H4_COMMAND && len >= 4 && len == 4u + data[3];
    return data[0] == H4_EVENT && len == 3u + data[2];
}

/* Classic initialization only. No successful responses for pairing,
 * encryption, links or arbitrary unknown commands. Never mask HCI errors. */
static bool classic_init(packet_t *out, const uint8_t *cmd)
{
    static const struct {
        uint16_t opcode;
        uint8_t args, bytes, value[7];
    } commands[] = {
        {0x1005, 0, 7, {251, 0, 0, 1}}, /* Read Buffer Size: one conservative ACL credit */
        {0x0c14, 0, 248, {0}},          /* Local Name */
        {0x0c17, 0, 2, {0, 0x20}},      /* Page Timeout */
        {0x0c19, 0, 1, {0}},            /* Scan Enable */
        {0x0c1b, 0, 4, {0, 8, 0x12}},   /* Page Scan Activity */
        {0x0c1d, 0, 4, {0, 0x10, 0x12}},
        {0x0c1f, 0, 1, {0}},
        {0x0c23, 0, 3, {0}},
        {0x0c25, 0, 2, {0x60}},
        {0x0c38, 0, 1, {1}},
        {0x0c42, 0, 1, {0}},
        {0x0c44, 0, 1, {0}},
        {0x0c46, 0, 1, {0}},
        {0x0c51, 0, 241, {0}},
        {0x0c55, 0, 1, {0}},
        {0x0c58, 0, 1, {0}},
        {0x080e, 0, 2, {0}},
        {0x0c13, 248, 0, {0}},          /* Write Local Name */
        {0x0c18, 2, 0, {0}},            /* Write Page Timeout */
        {0x0c1a, 1, 0, {0}},            /* Write Scan Enable */
        {0x0c24, 3, 0, {0}},            /* Write Class of Device */
        {0x0c45, 1, 0, {0}},            /* Write Inquiry Mode */
        {0x0c52, 241, 0, {0}},          /* Write Extended Inquiry Response */
    };
    for (size_t i = 0; i < sizeof(commands) / sizeof(*commands); ++i) {
        if (le16(cmd + 1) != commands[i].opcode || cmd[3] != commands[i].args) continue;
        uint8_t bytes = commands[i].bytes;
        uint8_t header[] = {H4_EVENT, 0x0e, 4 + bytes, 1, cmd[1], cmd[2], 0};
        out->len = sizeof(header) + bytes;
        memcpy(out->data, header, sizeof(header));
        uint8_t *value = out->data + sizeof(header);
        memset(value, 0, bytes);
        if (commands[i].opcode == 0x0c14) memcpy(value, "ePass Next BLE", 14);
        else memcpy(value, commands[i].value, bytes > 7 ? 7 : bytes);
        return true;
    }
    return false;
}

static packet_t *tail(void)
{
    return &bridge->rx[(bridge->head + bridge->used) % RX_SLOTS];
}

static void receive_locked(const uint8_t *data, uint16_t len)
{
    if (phase != LIVE) {
        if (bridge->reset_pending && len == 7 && data[0] == H4_EVENT &&
            data[1] == 0x0e && data[2] == 4 && le16(data + 4) == 0x0c03) {
            bridge->reset_ok = data[6] == 0;
            bridge->reset_pending = false;
        }
        return;
    }
    if (bridge->closing) return;
    if (valid_h4(data, len, false)) {
        /* Leave room for command completions, connection events and ACL
         * even when a dense scan produces reports faster than SPI polls. */
        if (bridge->used >= RX_SLOTS - 6 && len >= 4 && data[0] == H4_EVENT &&
            data[1] == 0x3e && (data[3] == 2 || data[3] == 0x0b || data[3] == 0x0d))
            return;
        if (bridge->used < RX_SLOTS) {
            packet_t *pkt = tail();
            ++bridge->used;
            pkt->len = len;
            memcpy(pkt->data, data, len);
            if (bridge->compat && len == 15 && data[0] == H4_EVENT && data[1] == 0x0e &&
                le16(data + 4) == 0x1003 && data[6] == 0)
                pkt->data[11] &= ~0x20u; /* Read Local Supported Features: BR/EDR Not Supported */
            return;
        }
    }
    /* Continuing after losing an ACL packet or a credit can stall the host. */
    ended = FAULT;
    bridge->closing = true;
}

static int controller_receive(uint8_t *data, uint16_t len)
{
    portENTER_CRITICAL(&lock);
    bool route = phase == RESETTING || phase == LIVE || phase == RETURNING;
    if (route) receive_locked(data, len);
    portEXIT_CRITICAL(&lock);
    return route ? 0 : local.notify_host_recv(data, len);
}

esp_err_t __real_esp_vhci_host_register_callback(const esp_vhci_host_callback_t *cb);

esp_err_t __wrap_esp_vhci_host_register_callback(const esp_vhci_host_callback_t *cb)
{
    static esp_vhci_host_callback_t dispatcher;
    local = *cb;
    dispatcher = *cb;
    /* Keep the IDF binary ready semaphore primed even while NimBLE is parked. */
    dispatcher.notify_host_recv = controller_receive;
    return __real_esp_vhci_host_register_callback(&dispatcher);
}

static uint64_t clock_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static bool controller_reset(void)
{
    uint64_t until = clock_ms() + RESET_MS;
    while (!esp_vhci_host_check_send_available()) {
        if (clock_ms() >= until) return false;
        vTaskDelay(1);
    }
    portENTER_CRITICAL(&lock);
    bridge->reset_pending = true;
    bridge->reset_ok = false;
    portEXIT_CRITICAL(&lock);
    uint8_t reset[] = {H4_COMMAND, 3, 0x0c, 0};
    esp_vhci_host_send_packet(reset, sizeof(reset));
    do {
        portENTER_CRITICAL(&lock);
        bool pending = bridge->reset_pending;
        bool ok = bridge->reset_ok;
        portEXIT_CRITICAL(&lock);
        if (!pending) return ok;
        vTaskDelay(1);
    } while (clock_ms() < until);
    return false;
}

void bmc_hci_run(bool ready)
{
    portENTER_CRITICAL(&lock);
    bool take = ready && !bridge->closing;
    if (take) phase = RESETTING;
    else if (!ready) ended = DENIED;
    portEXIT_CRITICAL(&lock);

    if (take) {
        if (controller_reset()) {
            portENTER_CRITICAL(&lock);
            phase = LIVE;
            portEXIT_CRITICAL(&lock);
            for (;;) {
                uint64_t now = clock_ms();
                portENTER_CRITICAL(&lock);
                if (now >= bridge->until) bridge->closing = true;
                bool leave = bridge->closing && !bridge->sending;
                if (leave) phase = RETURNING;
                portEXIT_CRITICAL(&lock);
                if (leave) break;
                vTaskDelay(pdMS_TO_TICKS(10) + 1);
            }
            /* Drain any external procedure before handing events back. The
             * local host issues its own reset and restores its event masks. */
            (void)controller_reset();
        } else {
            portENTER_CRITICAL(&lock);
            ended = FAULT;
            portEXIT_CRITICAL(&lock);
        }
    }
    portENTER_CRITICAL(&lock);
    bridge_t *old = bridge;
    bridge = NULL;
    phase = LOCAL;
    portEXIT_CRITICAL(&lock);
    free(old);
}

bool bmc_hci_active(void)
{
    portENTER_CRITICAL(&lock);
    bool active = phase != LOCAL;
    portEXIT_CRITICAL(&lock);
    return active;
}

void bmc_hci_cancel(void)
{
    portENTER_CRITICAL(&lock);
    if (bridge) bridge->closing = true;
    portEXIT_CRITICAL(&lock);
}

static unsigned open_bridge(uint32_t sid, uint64_t now)
{
    if (!local.notify_host_recv) return DENIED;
    bridge_t *next = calloc(1, sizeof(*next));
    if (!next) return FAULT;
    next->until = now + SESSION_MS;
    portENTER_CRITICAL(&lock);
    bridge = next;
    session = sid;
    ended = EXPIRED;
    phase = QUIESCE;
    portEXIT_CRITICAL(&lock);
    esp_err_t err = ble_debug_hci_request();
    if (err == ESP_OK) return AGAIN;
    portENTER_CRITICAL(&lock);
    bridge = NULL;
    phase = LOCAL;
    ended = DENIED;
    if (err == ESP_ERR_NOT_FINISHED) session = 0;
    portEXIT_CRITICAL(&lock);
    free(next);
    return err == ESP_ERR_NOT_FINISHED ? AGAIN : DENIED;
}

static unsigned exchange_locked(uint32_t sid, uint32_t id, unsigned op, uint8_t *data,
                                uint16_t len, uint16_t *out, bool available, uint64_t now)
{
    if (session != sid) return op == OPEN ? AGAIN : EXPIRED;
    if (op == CLOSE) {
        if (bridge) bridge->closing = true;
        return OK;
    }
    if (!bridge || bridge->closing) return ended;
    if (now >= bridge->until) {
        bridge->closing = true;
        return EXPIRED;
    }
    if (phase != LIVE) return AGAIN;
    bridge->until = now + SESSION_MS;
    if (op == OPEN) return OK;
    if (op == COMPAT) {
        if (bridge->started) return DENIED;
        bridge->compat = true;
        return OK;
    }
    bridge->started = true;
    if (op == RX) {
        packet_t *last = &bridge->last_rx;
        if (id == next_id(bridge->rx_id)) {
            if (!bridge->used) return AGAIN;
            *last = bridge->rx[bridge->head];
            bridge->head = (bridge->head + 1) % RX_SLOTS;
            --bridge->used;
            bridge->rx_id = id;
        } else if (id != bridge->rx_id) return EXPIRED;
        memcpy(data, last->data, last->len);
        *out = last->len;
        return OK;
    }
    packet_t *last = &bridge->last_tx;
    if (id == bridge->tx_id)
        return last->len == len && !memcmp(last->data, data, len) ? OK : DENIED;
    if (id != next_id(bridge->tx_id)) return EXPIRED;
    if (!available || bridge->used == RX_SLOTS) return AGAIN;
    if (bridge->compat && data[0] == H4_COMMAND && classic_init(tail(), data))
        ++bridge->used;
    else bridge->sending = true;
    memcpy(last->data, data, len);
    last->len = len;
    bridge->tx_id = id;
    return OK;
}

size_t bmc_hci_exchange(uint8_t *payload, size_t length, uint64_t now)
{
    if (length < BMC_HCI_HEADER || length > BMC_HCI_MAX) return 0;
    uint32_t sid = le32(payload), id = le32(payload + 4);
    unsigned op = payload[8];
    uint16_t len = le16(payload + 10), out = 0;
    uint8_t *data = payload + BMC_HCI_HEADER;
    unsigned result = DENIED;
    if (!sid || payload[9] || op < OPEN || op > CLOSE ||
        (op == TX || op == RX) != (id != 0) || BMC_HCI_HEADER + (size_t)len != length ||
        (op == TX ? !valid_h4(data, len, true) : len != 0)) goto done;

    bool available = op == TX && esp_vhci_host_check_send_available();
    portENTER_CRITICAL(&lock);
    if (op == OPEN && !bridge && sid != session) {
        portEXIT_CRITICAL(&lock);
        result = open_bridge(sid, now);
    } else {
        result = exchange_locked(sid, id, op, data, len, &out, available, now);
        bool send = bridge && bridge->sending;
        portEXIT_CRITICAL(&lock);
        if (send) {
            /* IDF can wake the modem and synchronously invoke the callback.
             * Keep the route pinned but never send inside a critical section. */
            esp_vhci_host_send_packet(data, len);
            portENTER_CRITICAL(&lock);
            bridge->sending = false;
            portEXIT_CRITICAL(&lock);
        }
    }
done:
    payload[9] = result;
    payload[10] = out;
    payload[11] = out >> 8;
    return BMC_HCI_HEADER + out;
}
