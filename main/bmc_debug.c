#include "bmc_debug.h"
#include "bmc_hci.h"
#include "ble_sec.h"
#include "bmc_pass.h"
#include "bootinfo.h"
#include "bmc_time.h"
#include "ble_debug.h"
#include "board_pins.h"
#include "spl_nand.h"
#include "app_ota.h"
#include "bmc_ota.h"
#include "bmc_layout.h"
#include "bmc_link.h"
#include "bmc_tcp.h"
#include "bmc_files.h"
#include "bmc_recovery.h"
#include "bq25601.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "driver/uart.h"
#include "bmc_runtime.h"
#include "bmc_pm.h"
#include "bmc_power.h"
#include "bmc_sleep.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "esp_task_wdt.h"
#include "esp_system.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_app_desc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "soc/soc.h"
#include "soc/uart_reg.h"
#include "soc/efuse_reg.h"
#include "soc/rtc_cntl_reg.h"

static const char *TAG = "bmc_debug";
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static uint8_t uart_history[4096], log_history[4096];
struct history {
    uint8_t *data;
    size_t capacity;
    uint64_t head, cursor, lost, first;
};
static struct history uart_log = {.data = uart_history, .capacity = sizeof(uart_history)};
static struct history bmc_log = {.data = log_history, .capacity = sizeof(log_history)};
static bool release_uart_history;
static uint32_t uart_default_divider;
static int64_t download_at;
#ifdef EPASS_DISPLAY_RESCUE
static int64_t bridge_at;
#endif
static bool reset_d1_on_download;
static bool fel_default, held = true, boot_decided;
static SemaphoreHandle_t control_lock;
static bool self_ota_active;
static bool sleep_preparing;
static bool rescue_mode;
static int64_t normal_boot_started_ms;
static int64_t disconnect_at_us;
static esp_err_t spi_error = ESP_ERR_INVALID_STATE;

static void append(struct history *h, const uint8_t *data, size_t len)
{
    portENTER_CRITICAL(&lock);
    if (len > h->capacity) {
        size_t skip = len - h->capacity;
        data += skip;
        h->head += skip;
        len = h->capacity;
    }
    size_t pos = (size_t)h->head & (h->capacity - 1);
    size_t first = len < h->capacity - pos ? len : h->capacity - pos;
    memcpy(h->data + pos, data, first);
    memcpy(h->data, data + first, len - first);
    h->head += len;
    if (h->head - h->first > h->capacity) h->first = h->head - h->capacity;

    portEXIT_CRITICAL(&lock);
}

static int log_output(const char *format, va_list args)
{
    char text[384];
    int n = vsnprintf(text, sizeof(text), format, args);
    if (n > 0)
        append(&bmc_log, (const uint8_t *)text, (size_t)n < sizeof(text) ? (size_t)n : sizeof(text) - 1);
    return n;
}

static void replay(struct history *h)
{
    portENTER_CRITICAL(&lock);
    if (h->cursor < h->first) h->lost += h->first - h->cursor;
    h->cursor = h->first;
    portEXIT_CRITICAL(&lock);
}

static void send_history(struct history *h, esp_err_t (*publish)(const uint8_t *, size_t))
{
    /* Advance the cursor after each accepted notification. A multi-packet
     * publish may fail after its first packet is already on the air. */
    uint8_t bytes[BLE_SEC_MAX_PLAINTEXT];
    uint16_t mtu = ble_debug_mtu();
    if (mtu <= 3 + BLE_SEC_AEAD_OVERHEAD) return;
    size_t maximum = mtu - 3 - BLE_SEC_AEAD_OVERHEAD;
    if (maximum > sizeof(bytes)) maximum = sizeof(bytes);

    /* One UART read can add 256 bytes. At the minimum supported MTU (128)
     * three packets cover a full read; allow one extra to reduce backlog. */
    for (unsigned packet = 0; packet < 4; ++packet) {
        portENTER_CRITICAL(&lock);
        if (h->cursor < h->first) {
            h->lost += h->first - h->cursor;
            h->cursor = h->first;
        }
        uint64_t cursor = h->cursor;
        uint64_t pending = h->head - cursor;
        /* A full 256-byte read leaves 32 bytes at MTU 247. Combine a
         * short tail with the next read; always flush it on the next poll. */
        if (packet && pending < maximum) {
            portEXIT_CRITICAL(&lock);
            return;
        }
        size_t n = pending > maximum ? maximum : (size_t)pending;
        size_t pos = (size_t)cursor & (h->capacity - 1);
        size_t first = n < h->capacity - pos ? n : h->capacity - pos;
        memcpy(bytes, h->data + pos, first);
        memcpy(bytes + first, h->data, n - first);
        portEXIT_CRITICAL(&lock);
        if (!n || publish(bytes, n) != ESP_OK) return;

        portENTER_CRITICAL(&lock);
        if (h->cursor == cursor) h->cursor += n;
        portEXIT_CRITICAL(&lock);
        if (pending == n) return;
    }
}

static void resize_uart_history(uint8_t *next, size_t capacity)
{
    struct history *h = &uart_log;
    portENTER_CRITICAL(&lock);
    uint8_t *old = h->data;
    if (h->head - h->first > capacity) h->first = h->head - capacity;
    for (uint64_t at = h->first; at < h->head;) {
        size_t src = at & (h->capacity - 1), dst = at & (capacity - 1);
        size_t count = h->head - at;
        if (count > h->capacity - src) count = h->capacity - src;
        if (count > capacity - dst) count = capacity - dst;
        memcpy(next + dst, old + src, count);
        at += count;
    }
    h->capacity = capacity;
    h->data = next;
    portEXIT_CRITICAL(&lock);
    if (old != uart_history) free(old);
}

static bool expand_uart_history(void)
{
    const size_t capacity = 32768;
    if (uart_log.data != uart_history) return true;
    uint8_t *next = malloc(capacity);
    if (!next) return false;
    resize_uart_history(next, capacity);
    return true;
}

/* A connected phone may stall for more than 4 KiB (82 ms at 500 kbaud).
 * Use the boot buffer on demand for these bursts. Leave room for Wi-Fi and
 * release it after the terminal drains or unsubscribes. */
static void tune_uart_history(bool subscribed, bool wifi, bool received)
{
    static int64_t last_rx, retry_at;
    int64_t now = esp_timer_get_time();
    if (received) last_rx = now;
    uint64_t pending = uart_log.head - uart_log.cursor;
    if (uart_log.data != uart_history) {
        if (!subscribed || ((wifi || now - last_rx >= 1000000) && pending <= sizeof(uart_history)))
            resize_uart_history(uart_history, sizeof(uart_history));
    } else if (subscribed && !wifi && pending >= sizeof(uart_history) / 4 && now >= retry_at) {
        if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < 65536 ||
            !expand_uart_history())
            retry_at = now + 1000000;
    }
}

void bmc_debug_uart_boot_finished(void)
{
    release_uart_history = true;
}

void IRAM_ATTR bmc_debug_uart_brom_reset(void)
{
    /* Both rates use the same XTAL prescaler. BROM may reset D1s while the
     * control task is busy, so restore the UART divider before the next SPL. */
    if (uart_default_divider)
        REG_WRITE(UART_CLKDIV_REG(0), uart_default_divider);
}

esp_err_t bmc_debug_set_uart_baud(unsigned baud)
{
    /* Reserve the full Linux boot burst even without a subscriber. */
    if (baud == 500000 && !expand_uart_history()) return ESP_ERR_NO_MEM;
    release_uart_history = true;
    esp_err_t err = uart_wait_tx_done(UART_NUM_0, pdMS_TO_TICKS(30) + 1);
    if (err == ESP_OK) err = uart_set_baudrate(UART_NUM_0, baud);
    if (err == ESP_OK && baud == 500000) release_uart_history = false;
    return err;
}

static esp_err_t persist_mode(bool fel)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("bmc_debug", NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(nvs, "fel", fel);
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    if (err == ESP_OK) fel_default = fel;
    return err;
}

static esp_err_t uart_input(uint32_t connection_id, const uint8_t *bytes, size_t len)
{
    xSemaphoreTake(control_lock, portMAX_DELAY);
    esp_err_t err = sleep_preparing || connection_id != ble_debug_connection_id() ? ESP_ERR_INVALID_STATE :
        (uart_write_bytes(UART_NUM_0, bytes, len) == (int)len ? ESP_OK : ESP_FAIL);
    xSemaphoreGive(control_lock);
    return err;
}

static bool escape_identity(const char *source, char *out, size_t capacity)
{
    size_t used = 0;
    for (const unsigned char *p = (const unsigned char *)source; *p; ++p) {
        if (*p == '"' || *p == '\\') {
            if (capacity - used < 3) return false;
            out[used++] = '\\';
            out[used++] = *p;
        } else if (*p < 32) {
            if (capacity - used < 7) return false;
            used += snprintf(out + used, capacity - used, "\\u%04x", *p);
        } else {
            if (capacity - used < 2) return false;
            out[used++] = *p;
        }
    }
    out[used] = 0;
    return true;
}

static esp_err_t run_command(uint32_t ble_owner, const char *request, char *response,
                             size_t capacity, uint64_t pass_owner)
{
    if (!strcmp(request, "device-info")) {
        uint8_t mac[6];
        esp_err_t result = esp_read_mac(mac, ESP_MAC_BT);
        if (result != ESP_OK) return result;
        char model[EPASS_MODEL_MAX * 2 + 1], version[193];
        if (!escape_identity(boot_model, model, sizeof(model)) ||
            !escape_identity(esp_app_get_description()->version, version, sizeof(version)))
            return ESP_ERR_INVALID_SIZE;
        int n = snprintf(response, capacity,
            "{\"device_id\":\"%02x%02x%02x%02x%02x%02x\",\"model\":\"%s\","
            "\"platform\":\"" EPASS_PLATFORM "\",\"bmc_version\":\"%s\","
            "\"bmc_layout\":%u,\"bmc_slot_size\":%lu,\"bmc_migration\":%u,\"bmc_slot\":\"%s\","
            "\"capabilities\":{\"wifi\":true,\"wifi_ap_owned\":true,\"wifi_ap_channel\":true,\"wifi_share\":true,\"files\":true,\"devinfo\":true,\"reload_assets\":true}}",
            mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
            model, version, bmc_layout_id(), (unsigned long)bmc_layout_slot_size(),
            bmc_layout_bridge(), bmc_layout_slot());
        return n < 0 || (size_t)n >= capacity ? ESP_ERR_INVALID_SIZE : ESP_OK;
    }
    if (sleep_preparing && strcmp(request, "power-status")) {
        snprintf(response, capacity, "BMC entering deep sleep");
        return ESP_ERR_INVALID_STATE;
    }
#ifdef EPASS_LAYOUT_MIGRATOR
    if (!strcmp(request, "layout-status") || !strncmp(request, "layout-migrate ", 15)) {
        bool query = !strcmp(request, "layout-status");
        const char *status = query ? "pending" : "busy";
        if (!ble_owner || ble_owner != ble_debug_connection_id()) return ESP_ERR_INVALID_STATE;
        if (boot_decided && !self_ota_active && !app_ota_pending() && !app_ota_guard_uncertain() &&
            !bmc_ota_staged() && !bmc_ota_committed() && !download_at && !bridge_at &&
            !rescue_mode && !held && bmc_runtime_app_ready()) {
            if (query) status = bmc_migration_idle() ? "idle" : "pending";
            else status = bmc_migration_request(request + 15);
            if (!strcmp(status, "restarting")) self_ota_active = true;
        }
        snprintf(response, capacity, "%s", status);
        return ESP_OK;
    }
#endif
    esp_err_t err = ESP_OK;
    if (self_ota_active && (!strcmp(request, "ota-finish") || !strcmp(request, "ota-reboot") ||
                            !strcmp(request, "ota-abort"))) {
        if (!bmc_ota_staged() && !bmc_ota_committed()) {
            snprintf(response, capacity, "BMC upload still in progress");
            return ESP_ERR_INVALID_STATE;
        }
        if (!strcmp(request, "ota-finish")) err = bmc_ota_commit();
        else if (!strcmp(request, "ota-reboot")) err = bmc_ota_reboot();
        else {
            err = bmc_ota_stage_abort();
            if (err == ESP_OK) self_ota_active = false;
        }
        snprintf(response, capacity, "%s: %s", request, esp_err_to_name(err));
        return err;
    }
    if (self_ota_active && strcmp(request, "status") && strcmp(request, "power-status") &&
        strcmp(request, "wifi-status") && strcmp(request, "wifi-stop") && strcmp(request, "wifi-stop-owned") &&
        strcmp(request, "ota-status") && strcmp(request, "charger-status")) {
        snprintf(response, capacity, "BMC firmware update in progress");
        return ESP_ERR_INVALID_STATE;
    }
    if (bmc_ota_committed() && strcmp(request, "status") && strcmp(request, "power-status") &&
        strcmp(request, "wifi-status") && strcmp(request, "wifi-stop") && strcmp(request, "wifi-stop-owned") &&
        strcmp(request, "ota-status") && strcmp(request, "charger-status") &&
        strcmp(request, "ota-finish") && strcmp(request, "ota-reboot")) {
        snprintf(response, capacity, "BMC image committed; use ota-reboot");
        return ESP_ERR_INVALID_STATE;
    }
    if (!strncmp(request, "bootinfo-set ", 13))
        return bootinfo_set(request + 13, response, capacity);
    if (!strncmp(request, "time-", 5) || !strncmp(request, "time ", 5) || !strncmp(request, "date ", 5))
        return bmc_time_command(request, response, capacity);
    if (!strcmp(request, "pm-status") || !strncmp(request, "pm ", 3))
        return bmc_pm_command(request, response, capacity);
    if (!strcmp(request, "ble-adv-status") || !strncmp(request, "ble-adv ", 8))
        return ble_debug_adv_command(request, response, capacity);
    if (!strncmp(request, "ble-pass-", 9))
        return bmc_pass_command_from(pass_owner, request, response, capacity);
    if (!strncmp(request, "ble-pair-", 9) || !strcmp(request, "ble-bonds") ||
        !strncmp(request, "ble-unpair ", 11) || !strcmp(request, "ble-name") ||
        !strcmp(request, "ble-name-set") || !strncmp(request, "ble-name-set ", 13)) {
        bool disc = false;
        int rc = ble_sec_command(ble_owner != 0, ble_owner,
                                 (uint64_t)(esp_timer_get_time() / 1000),
                                 request, response, capacity, &disc);
        if (disc) {
            portENTER_CRITICAL(&lock);
            disconnect_at_us = esp_timer_get_time() + 250000;
            portEXIT_CRITICAL(&lock);
        }
        return rc == 0 ? ESP_OK : ESP_ERR_INVALID_ARG;
    }
    if (!strcmp(request, "otg-on") || !strcmp(request, "otg-off")) {
        bool enable = !strcmp(request, "otg-on");
        err = bq25601_set_otg(enable);
        if (err == ESP_OK)
            snprintf(response, capacity, "%s", enable ? "OTG on (5.15 V, 0.5 A setting)" : "OTG off; charging enabled");
        else
            snprintf(response, capacity, "%s: %s", request, esp_err_to_name(err));
        return err;
    }
    if (!strcmp(request, "charger-input 1000") || !strcmp(request, "charger-input 500")) {
        err = bq25601_set_input_ma(!strcmp(request, "charger-input 1000") ? 1000 : 500);
        if (err != ESP_OK) {
            snprintf(response, capacity, "charger input: %s", esp_err_to_name(err));
            return err;
        }
        request = "charger-status";
    }
    if (!strcmp(request, "charger-status")) {
        bq25601_config_t c;
        bq25601_status_t s;
        err = bq25601_read_config(&c);
        if (err == ESP_OK) err = bq25601_read_status(&s);
        if (err != ESP_OK) {
            snprintf(response, capacity, "charger state unknown: %s", esp_err_to_name(err));
            return err;
        }
        snprintf(response, capacity,
                 "verified=%d enabled=%d input_ma=%u charge_ma=%u voltage_mv=%u pre_ma=%u term_ma=%u vbus=%s chg=%s pg=%d thermal=%d fault=0x%02x latched=0x%02x",
                 c.verified, c.enabled, c.input_ma, c.charge_ma, c.voltage_mv,
                 c.precharge_ma, c.termination_ma, bq25601_vbus_str(s.vbus),
                 bq25601_chg_str(s.chg), s.power_good, s.therm_regulation, s.fault, s.fault_latched);
        return ESP_OK;
    }
    if (!strcmp(request, "power-status")) {
        bmc_runtime_status(response, capacity);
        size_t used = strlen(response);
        bmc_sleep_status(response + used, capacity - used);
        used = strlen(response);
        snprintf(response + used, capacity - used, " sleep_block=%s",
                 self_ota_active || app_ota_pending() ? "ota" :
                 download_at || rescue_mode ? "rescue" : bmc_runtime_can_sleep() ? "none" : "lifecycle_or_key");
        return ESP_OK;
    }
    if (!strcmp(request, "boot") || !strcmp(request, "fel") ||
        !strcmp(request, "reset") || !strcmp(request, "hold") ||
        !strcmp(request, "c3-download") || !strcmp(request, "rescue-download")) {
        /* A mode change could discard the only copy of the original marker. */
        if (app_ota_guard_uncertain()) {
            snprintf(response, capacity, "OTA guard recovery required: check ota-status");
            return ESP_ERR_INVALID_STATE;
        }
        boot_decided = true;
    }
    if (!strncmp(request, "wifi-", 5))
        return bmc_link_ble_command(ble_owner, request, response, capacity);
    if (!strcmp(request, "ota") || !strncmp(request, "ota-", 4)) {
        if (strcmp(request, "ota-status")) boot_decided = true;
        return app_ota_command(request, response, capacity);
    }
    if (app_ota_pending() && (!strcmp(request, "boot") || !strcmp(request, "reset"))) {
        snprintf(response, capacity, "OTA pending: use ota-rescue; complete upload and ota-finish before boot");
        return ESP_ERR_INVALID_STATE;
    }
    if (!strcmp(request, "status")) {
        spl_nand_stats_t s;
        spl_nand_get_stats(&s);
        portENTER_CRITICAL(&lock);
        uint64_t rx = uart_log.head, lost = uart_log.lost, logs = bmc_log.head;
        portEXIT_CRITICAL(&lock);
        uint32_t baud = 0;
        uart_get_baudrate(UART_NUM_0, &baud);
        snprintf(response, capacity,
                 "mode=%s held=%d spi=%s page=%lu cache=%lu unexpected=%lu cache_miss=%lu queue=%s uart=%llu lost=%llu log=%llu ble_drop=%lu heap_free=%lu heap_largest=%lu reset_reason=%d uart_baud=%lu",
                 fel_default ? "fel" : "spl", held, esp_err_to_name(spi_error),
                 (unsigned long)s.page_reads, (unsigned long)s.cache_reads,
                 (unsigned long)s.unexpected, (unsigned long)s.cache_misses, esp_err_to_name(s.queue_error),
                 (unsigned long long)rx, (unsigned long long)lost,
                 (unsigned long long)logs, (unsigned long)ble_debug_dropped(),
                 (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (int)esp_reset_reason(), (unsigned long)baud);
        return ESP_OK;
    }
    if (!strcmp(request, "trace-on") || !strcmp(request, "trace-off")) {
        err = spl_nand_trace_enable(!strcmp(request, "trace-on"));
        if (err == ESP_OK) snprintf(response, capacity, "%s", request);
        else snprintf(response, capacity, "%s: %s", request, esp_err_to_name(err));
        return err;
    }
    if (!strncmp(request, "trace ", 6)) {
        unsigned index;
        char extra;
        if (sscanf(request + 6, "%u%c", &index, &extra) != 1 || index >= SPL_NAND_TRACE_COUNT)
            return ESP_ERR_INVALID_ARG;
        size_t used = 0;
        for (unsigned i = index; i < index + 8; i++) {
            spl_nand_trace_t t;
            if (!spl_nand_get_trace(i, &t)) break;
            int n = snprintf(response + used, capacity - used, "%u %08lx %lu %08lx %08lx\n", i,
                             (unsigned long)t.cycles, (unsigned long)t.bits,
                             (unsigned long)t.rx, (unsigned long)t.tx);
            if (n < 0 || (size_t)n >= capacity - used) break;
            used += n;
        }
        if (!used) snprintf(response, capacity, "end");
        return ESP_OK;
    }
    if (!strcmp(request, "uart-replay")) {
        replay(&uart_log);
    } else if (!strcmp(request, "log-replay")) {
        replay(&bmc_log);
    } else if (!strcmp(request, "hold")) {
        rescue_mode = false;
        normal_boot_started_ms = 0;
        err = spl_nand_hold();
        if (err == ESP_OK) held = true;
    } else if (!strcmp(request, "boot") || !strcmp(request, "fel") || !strcmp(request, "reset")) {
        bool fel = !strcmp(request, "fel") || (!strcmp(request, "reset") && fel_default);
        if (strcmp(request, "reset")) err = persist_mode(fel);
        if (err == ESP_OK) {
            rescue_mode = false;
            held = true;
            app_ota_normal_boot();
            err = bmc_runtime_power_on();
            if (err == ESP_OK) {
                err = fel ? spl_nand_enter_fel() : spl_nand_boot(false);
#ifdef EPASS_DISPLAY_RESCUE
                if (!fel && err != ESP_OK) {
                    /* BootImage may have already paused SPI with RESET asserted. */
                    esp_err_t rescue = bmc_debug_enter_rescue("boot_failed");
                    snprintf(response, capacity, "%s: %s; rescue: %s", request,
                             esp_err_to_name(err), esp_err_to_name(rescue));
                    return err;
                }
#endif
            }
            spi_error = err;
            if (err == ESP_OK) {
                held = false;
                normal_boot_started_ms = fel ? 0 : esp_timer_get_time() / 1000;
            }
        }
    }
#ifdef EPASS_DISPLAY_RESCUE
    else if (!strcmp(request, "rescue-bridge")) {
        if (app_ota_pending() || bridge_at || download_at) return ESP_ERR_INVALID_STATE;
        err = bmc_runtime_power_on();
        if (err != ESP_OK) return err;
        boot_decided = true;
        bridge_at = esp_timer_get_time() + 1000000;
        snprintf(response, capacity, "rescue bridge scheduled");
        return ESP_OK;
    }
#endif
    else if (!strcmp(request, "c3-download") || !strcmp(request, "rescue-download")) {
        bool rescue = !strcmp(request, "rescue-download");
        if ((REG_READ(EFUSE_RD_REPEAT_DATA0_REG) & EFUSE_DIS_FORCE_DOWNLOAD) ||
            (REG_READ(EFUSE_RD_REPEAT_DATA3_REG) & EFUSE_DIS_DOWNLOAD_MODE)) {
            snprintf(response, capacity, "ROM download disabled by eFuse");
            return ESP_ERR_NOT_SUPPORTED;
        }
        if (held && !rescue) {
            snprintf(response, capacity, "D1s held; use fel and load uopbridge first");
            return ESP_ERR_INVALID_STATE;
        }
        /* Leave the running D1s bridge untouched while C3 switches to its ROM. */
        bmc_runtime_reset();
        portENTER_CRITICAL(&lock);
        reset_d1_on_download = rescue;
        download_at = esp_timer_get_time() + 1000000;
        portEXIT_CRITICAL(&lock);
        snprintf(response, capacity, "C3 ROM download in 1s; esptool --before no-reset");
        return ESP_OK;
    } else {
        snprintf(response, capacity, "unknown command");
        return ESP_ERR_INVALID_ARG;
    }
    snprintf(response, capacity, "%s: %s", request, esp_err_to_name(err));
    return err;
}

static esp_err_t material_capacity(char *response, size_t capacity)
{
    /* EFS1 fields are little endian on both the ESP32-C3 and D1s. */
    uint32_t request[9] = {0x31534645u, (14u << 16) | 1u, esp_random() | 1u, 0, 0, 0, 0, 1, '/'};
    uint8_t *reply;
    size_t length;
    esp_err_t err = bmc_files_acquire((const uint8_t *)request, 33, &reply, &length);
    if (err != ESP_OK) {
        snprintf(response, capacity, "APP file service unavailable: %s", esp_err_to_name(err));
        return err;
    }
    uint32_t header[8];
    if (length < sizeof(header)) goto invalid;
    memcpy(header, reply, sizeof(header));
    if (memcmp(request, header, 3 * sizeof(uint32_t)) || header[4] || header[5] || header[7]) goto invalid;
    if (header[3]) {
        snprintf(response, capacity, "APP storage query errno=%lu", (unsigned long)header[3]);
        err = ESP_FAIL;
    } else {
        size_t n = length - sizeof(header);
        if (header[6] != n || !n || n >= capacity || memchr(reply + sizeof(header), 0, n)) goto invalid;
        memcpy(response, reply + sizeof(header), n);
        response[n] = 0;
    }
    bmc_files_release();
    return err;
invalid:
    bmc_files_release();
    snprintf(response, capacity, "invalid APP storage reply");
    return ESP_ERR_INVALID_RESPONSE;
}

static esp_err_t local_command(const char *request, char *response, size_t capacity)
{
    if (!strncmp(request, "ble-hid ", 8))
        return ble_display_input(request, bmc_link_display_owner(), response, capacity);
    return run_command(0, request, response, capacity, 0);
}

static esp_err_t control_command(uint32_t ble_owner, const char *request, char *response, size_t capacity)
{
    if (!control_lock || !request || !response || !capacity) return ESP_ERR_INVALID_STATE;
    /* The runtime must continue polling SPI under control_lock while BLE waits for Linux. */
    if (!strcmp(request, "material-capacity")) return material_capacity(response, capacity);
    if (ble_owner && !strncmp(request, "display-hid ", 12))
        return ble_display_input(request, ble_owner, response, capacity);
    bool display = !strcmp(request, "display-start");
    uint32_t link = 0;
    if (display || !strcmp(request, "display-status")) {
        if (!ble_owner || ble_owner != ble_debug_connection_id()) return ESP_ERR_INVALID_STATE;
        link = bmc_link_managed_epoch(ble_owner);
        if (!link) return ESP_ERR_INVALID_STATE;
        bool ready = bmc_files_stream_session() != 0;
        if (ready || !display) {
            snprintf(response, capacity, "%s", ready ? "ready" : "idle");
            return ESP_OK;
        }
    }
    if (display || !strcmp(request, "app-poweroff")) {
        /* Never ask an older file service to start an unbound receiver. */
        char path[24] = "/poweroff";
        if (display) snprintf(path, sizeof(path), "/managed/%08lx", (unsigned long)link);
        uint32_t query[14] = {0x31534645u, ((display ? 18u : 16u) << 16) | 1u,
                              esp_random() | 1u, 0, 0, 0, 0, strlen(path)};
        memcpy(query + 8, path, query[7]);
        uint8_t *reply;
        size_t length;
        esp_err_t err = app_ota_pending() ? ESP_ERR_INVALID_STATE :
            bmc_files_link_acquire(link, (const uint8_t *)query, 32 + query[7], &reply, &length);
        if (err == ESP_OK) {
            uint32_t header[8];
            if (length != sizeof(header)) err = ESP_ERR_INVALID_RESPONSE;
            else {
                memcpy(header, reply, sizeof(header));
                if (memcmp(query, header, 12) || header[3] || header[4] || header[5] || header[6] || header[7])
                    err = ESP_ERR_INVALID_RESPONSE;
            }
            bmc_files_release();
        }
        snprintf(response, capacity, "%s: %s", request, esp_err_to_name(err));
        return err;
    }
    xSemaphoreTake(control_lock, portMAX_DELAY);
    esp_err_t err = ble_owner && ble_owner != ble_debug_connection_id() ? ESP_ERR_INVALID_STATE :
                    run_command(ble_owner, request, response, capacity, ble_owner);
    xSemaphoreGive(control_lock);
    return err;
}

esp_err_t bmc_debug_command(const char *request, char *response, size_t capacity)
{
    return control_command(0, request, response, capacity);
}

esp_err_t bmc_debug_self_ota_begin(void)
{
    if (!control_lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(control_lock, portMAX_DELAY);
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (boot_decided && !sleep_preparing && !self_ota_active && !app_ota_pending() && !download_at &&
        !bmc_hci_active()) {
        self_ota_active = true;
        err = ESP_OK;
    }
    xSemaphoreGive(control_lock);
    return err;
}

void bmc_debug_self_ota_end(void)
{
    xSemaphoreTake(control_lock, portMAX_DELAY);
    self_ota_active = false;
    xSemaphoreGive(control_lock);
}

/* SPI 的网络请求在 control_lock 内执行，不能再次申请此锁。 */
bool bmc_debug_network_reserved(void)
{
    return self_ota_active || app_ota_pending() || bmc_ota_committed() || bmc_ota_staged();
}

esp_err_t bmc_debug_link_command(const char *request, char *response, size_t capacity,
                                 uint32_t link_epoch)
{
    if (!control_lock || !request || !response || !capacity) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(control_lock, portMAX_DELAY);
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (bmc_link_session_valid(link_epoch)) {
        err = run_command(0, request, response, capacity, (UINT64_C(1) << 32) | link_epoch);
    }
    else snprintf(response, capacity, "Wi-Fi session expired");
    xSemaphoreGive(control_lock);
    return err;
}

/* Called by the runtime with control_lock held. */
bool bmc_debug_hci_allowed(void)
{
    return boot_decided && !sleep_preparing && !self_ota_active && !app_ota_pending() &&
           !bmc_ota_committed() && !download_at && !rescue_mode && !bmc_flight_mode();
}

bool BmcDebugChargeAllowed(void)
{
    return boot_decided && !sleep_preparing && !self_ota_active && !app_ota_pending() &&
           !download_at && !rescue_mode && !fel_default;
}

/* Called once by the runtime under control_lock, before Linux sends READY. */
void BmcDebugChargeHandoff(void)
{
    normal_boot_started_ms = esp_timer_get_time() / 1000;
}

/* Under control_lock. Repeated ROM resets must not postpone a running timeout. */
void bmc_debug_watch_boot(void)
{
    if (!normal_boot_started_ms && boot_decided && !held && !sleep_preparing &&
        !rescue_mode && !download_at && !spl_nand_is_fel() && !app_ota_pending() &&
        !self_ota_active)
        normal_boot_started_ms = esp_timer_get_time() / 1000;
}

bool BmcDebugDataGrowth(bool active)
{
    if (!normal_boot_started_ms || rescue_mode || sleep_preparing || self_ota_active)
        return false;
    /* A full NAND copy and readback can outlast the normal 30 s READY wait. */
    normal_boot_started_ms = esp_timer_get_time() / 1000 + (active ? 270000 : 0);
    return true;
}

bool bmc_debug_prepare_sleep(void)
{
    if (!control_lock) return false;
    if (xSemaphoreTake(control_lock, 0) != pdTRUE) return false;
    if (!sleep_preparing && boot_decided && !self_ota_active &&
        !app_ota_pending() && !download_at && !rescue_mode && bmc_runtime_can_sleep() &&
        !bmc_hci_active()) {
        ble_sec_flush_nvs();
        sleep_preparing = true;
    }
    bool ready = sleep_preparing;
    xSemaphoreGive(control_lock);
    return ready;
}

bool bmc_debug_in_rescue(void)
{
    return rescue_mode;
}

void bmc_debug_exit_rescue(void)
{
    rescue_mode = false;
    normal_boot_started_ms = 0;
    ble_sec_set_runtime_flags(false, bmc_runtime_app_ready());
}

void bmc_debug_note_rescue_key(void)
{
    ble_debug_note_rescue_key();
}

bool bmc_debug_rescue_idle_eligible(void)
{
    return !ble_debug_connected() && !bmc_link_active() && !app_ota_pending() && !self_ota_active;
}

#ifdef EPASS_DISPLAY_RESCUE
esp_err_t bmc_debug_enter_rescue(const char *reason)
{
    /* Recovery must boot the repaired system after maintenance completes. */
    if (fel_default)
        (void)persist_mode(false);

    esp_err_t err = bmc_runtime_power_on();
    if (err != ESP_OK) return err;
    err = spl_nand_hold();
    if (err != ESP_OK) return err;

    vTaskDelay(1);

    char id[13], def_name[11];
    ble_sec_device_id(id);
    ble_sec_default_name(def_name);
    bool display_ready = false;
    if (gpio_get_level(BMC_PIN_TO_APP_IRQ) &&
        spl_nand_boot_recovery_info(reason, bmc_recovery_d1s_attempts(),
                                    id, def_name, ble_sec_has_alias()) == ESP_OK) {
        int64_t deadline = esp_timer_get_time() + 2500000;
        bool low = false;
        while (esp_timer_get_time() < deadline) {
            bool asserted = !gpio_get_level(BMC_PIN_TO_APP_IRQ);
            if (asserted && low) {
                display_ready = true;
                break;
            }
            low = asserted;
            vTaskDelay(1);
        }
    }
    if (display_ready) {
        err = spl_nand_arm_fel_passive();
        ESP_LOGI(TAG, "unified gear rescue active (reason=%s)", reason ? reason : "manual");
    } else {
        ESP_LOGW(TAG, "gear display handshake timed out; falling back to native FEL in BLE rescue");
        err = spl_nand_enter_fel();
    }
    spi_error = err;
    if (err == ESP_OK) {
        held = false;
        boot_decided = true;
        normal_boot_started_ms = 0;
        rescue_mode = true;
        ble_sec_set_runtime_flags(true, false);
    }
    return err;
}

esp_err_t bmc_debug_key_rescue(void)
{
    return bmc_debug_enter_rescue("power_key");
}
#endif

#include "bmc_usb_finish.h"

static void check_stalled_bmc_upload(void)
{
    static uint32_t session, seq;
    static int64_t since;
    app_ota_status_t s;
    app_ota_get_status(&s);
    if (!app_ota_pending() || app_ota_guard_uncertain() || s.stage != APP_OTA_STAGE_BMC ||
        s.state == 4 || bmc_ota_committed()) {
        since = 0;
        return;
    }
    int64_t now = esp_timer_get_time();
    if (!since || session != s.session || seq != s.acknowledged_seq) {
        session = s.session;
        seq = s.acknowledged_seq;
        since = now;
    } else if (now - since > 120000000) {
        /* Keep NVS pending: a lost upload must boot the independent rescue bridge. */
        ESP_LOGW(TAG, "BMC upload idle for 120s; restarting into rescue");
        esp_restart();
    }
}

static void debug_task(void *arg)
{
    (void)arg;
    esp_task_wdt_user_handle_t control_watchdog;
    ESP_ERROR_CHECK(esp_task_wdt_add(NULL));
    ESP_ERROR_CHECK(esp_task_wdt_add_user("bmc_control", &control_watchdog));
    uint8_t bytes[256];
    unsigned finish_match = 0, next_match = 0;
    bool finish_requested = false, next_requested = false;
    for (;;) {
        ESP_ERROR_CHECK(esp_task_wdt_reset());
        TickType_t wait = bmc_hci_active() || bmc_tcp_poll_fast() ? 1 : pdMS_TO_TICKS(10);
        int n = uart_read_bytes(UART_NUM_0, bytes, sizeof(bytes), wait);
        if (n > 0) {
            append(&uart_log, bytes, n);
            if (spl_nand_is_fel()) {
                finish_requested |= bmc_usb_finish_rx(&finish_match, bytes, n);
                next_requested |= bmc_usb_next_rx(&next_match, bytes, n);
            } else {
                finish_match = next_match = 0;
                finish_requested = next_requested = false;
            }
        }
        if (xSemaphoreTake(control_lock, 0) == pdTRUE) {
            /* Keep complete frames across OTA contention, but never carry a
             * request or partial match out of the current maintenance mode. */
            if (sleep_preparing || !spl_nand_is_fel()) {
                finish_match = next_match = 0;
                finish_requested = next_requested = false;
            } else if ((next_requested || finish_requested) && !self_ota_active &&
                       !app_ota_pending() && !bmc_ota_committed()) {
                /* Keep the live D1s bridge running until the host verifies the ESP image. */
                if (next_requested && fel_default) {
                    esp_err_t err = persist_mode(false);
                    ESP_LOGI(TAG, "USB next boot: %s", esp_err_to_name(err));
                }
                next_requested = false;
                if (finish_requested) {
                    finish_requested = false;
                    char response[64];
                    esp_err_t err = run_command(0, "boot", response, sizeof(response), 0);
                    ESP_LOGI(TAG, "USB maintenance complete: %s", esp_err_to_name(err));
                }
            }
#ifdef EPASS_DISPLAY_RESCUE
            if (bridge_at && esp_timer_get_time() >= bridge_at) {
                bridge_at = 0;
                if (!app_ota_pending()) {
                    esp_err_t result = bmc_debug_enter_rescue("command");
                    ESP_LOGI(TAG, "USB/BLE rescue bridge: %s", esp_err_to_name(result));
                }
            }
#endif
            check_stalled_bmc_upload();
            if (!sleep_preparing) bmc_runtime_poll();
            if (!sleep_preparing) {
                bool app_ready = bmc_runtime_app_ready();
                if (app_ready || BmcRuntimeChargePending() || bmc_runtime_can_sleep())
                    normal_boot_started_ms = 0;
#ifdef EPASS_DISPLAY_RESCUE
                else if (normal_boot_started_ms && !rescue_mode && !held && !spl_nand_is_fel() &&
                         !app_ota_pending() && !self_ota_active &&
                         esp_timer_get_time() / 1000 - normal_boot_started_ms >= 30000) {
                    bmc_recovery_note_d1s_failure();
                    if (bmc_recovery_d1s_attempts() >= 3u) {
                        ESP_LOGW(TAG, "D1s failed APP READY %u times; entering unified gear rescue",
                                 bmc_recovery_d1s_attempts());
                        (void)bmc_debug_enter_rescue("boot_failed");
                    } else {
                        ESP_LOGW(TAG, "D1s APP READY timeout (%u/3); retrying boot",
                                 bmc_recovery_d1s_attempts());
                        normal_boot_started_ms = esp_timer_get_time() / 1000;
                        (void)spl_nand_boot(false);
                    }
                }
#endif
                ble_sec_set_runtime_flags(rescue_mode, app_ready);
                ble_debug_poll_security();
                if (!bmc_hci_active()) {
                    ble_debug_poll_advertising(bmc_link_ap_active());
                    ble_debug_poll_pass(app_ready,
                                        rescue_mode || self_ota_active || app_ota_pending() ||
                                        bmc_link_active() || bmc_files_stream_session() != 0);
                }
                bmc_link_poll_owner(ble_debug_connection_id());
                bool terminal = ble_debug_uart_subscribed();
                if (terminal) send_history(&uart_log, ble_debug_publish_uart);
                if (ble_debug_log_subscribed()) send_history(&bmc_log, ble_debug_publish_log);
                if (release_uart_history && (terminal || uart_log.data != uart_history))
                    tune_uart_history(terminal, bmc_link_active(), n > 0);
            }
            ESP_ERROR_CHECK(esp_task_wdt_reset_user(control_watchdog));
            xSemaphoreGive(control_lock);
        }
        portENTER_CRITICAL(&lock);
        int64_t disc_at = disconnect_at_us;
        if (disc_at && esp_timer_get_time() >= disc_at) disconnect_at_us = 0;
        else disc_at = 0;
        int64_t deadline = download_at;
        bool reset_d1 = reset_d1_on_download;
        portEXIT_CRITICAL(&lock);
        if (disc_at) ble_debug_disconnect_current();
        if (deadline && esp_timer_get_time() >= deadline) {
            if (reset_d1) {
                spl_nand_hold();
                vTaskDelay(pdMS_TO_TICKS(20) + 1);
            }
            uart_wait_tx_done(UART_NUM_0, pdMS_TO_TICKS(100));
            REG_SET_BIT(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
            esp_rom_software_reset_system();
        }
    }
}

static void log_heap(const char *stage)
{
    ESP_LOGI(TAG, "heap %s: free=%lu largest=%lu reset_reason=%d", stage,
             (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (int)esp_reset_reason());
}

esp_err_t bmc_debug_init(bmc_boot_t boot)
{
    control_lock = xSemaphoreCreateMutex();
    if (!control_lock) return ESP_ERR_NO_MEM;
    /* Runtime polling already holds control_lock. */
    bmc_runtime_set_control(local_command);
    esp_log_level_set("NimBLE", ESP_LOG_WARN);
    esp_log_set_vprintf(log_output);
    ESP_LOGI(TAG, "reset reason=%d; hardware UART reserved for APP", esp_reset_reason());
    ESP_RETURN_ON_ERROR(nvs_flash_init(), TAG, "NVS");
#ifdef EPASS_LAYOUT_MIGRATOR
    if (bmc_migration_resume() != ESP_OK) {
        bmc_recovery_request_rescue();
        return ESP_FAIL;
    }
#endif
    bmc_time_init();
    bmc_pass_init(false);
    nvs_handle_t nvs;
    if (nvs_open("bmc_debug", NVS_READONLY, &nvs) == ESP_OK) {
        uint8_t mode = 0;
        if (nvs_get_u8(nvs, "fel", &mode) == ESP_OK) fel_default = mode != 0;
        nvs_close(nvs);
    }
    const uart_config_t uart = {
        .baud_rate = 115200,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_XTAL,
    };
    ESP_RETURN_ON_ERROR(uart_driver_install(UART_NUM_0, 4096, 0, 0, NULL, 0), TAG, "UART driver");
    ESP_RETURN_ON_ERROR(uart_param_config(UART_NUM_0, &uart), TAG, "UART config");
    uart_default_divider = REG_READ(UART_CLKDIV_REG(0));
    ESP_RETURN_ON_ERROR(uart_set_pin(UART_NUM_0, BMC_PIN_UART_TX, BMC_PIN_UART_RX,
                                   UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE), TAG, "UART pins");
    ESP_RETURN_ON_ERROR(app_ota_init(), TAG, "OTA init");
    ESP_RETURN_ON_ERROR(bmc_runtime_init(), TAG, "runtime init");
    log_heap("before SPL");
    spi_error = spl_nand_prepare();
    log_heap("after SPL");
    ESP_LOGI(TAG, "D1s SPI prepare: %s", esp_err_to_name(spi_error));
    const ble_debug_callbacks_t callbacks = {.uart_write = uart_input, .command = control_command};
    log_heap("before BLE");
    esp_err_t ble_error = ble_debug_init(&callbacks);
    log_heap("after BLE");
    ESP_RETURN_ON_ERROR(ble_error, TAG, "BLE");
    ESP_RETURN_ON_ERROR(bmc_pm_radio_ready(), TAG, "BLE power management");
    if (boot != BMC_BOOT_DEFAULT) {
        if (boot == BMC_BOOT_KEY) bmc_runtime_resume_key_boot();
        ESP_RETURN_ON_ERROR(bmc_debug_boot_default(boot), TAG, "Wake boot");
    }
    if (xTaskCreate(debug_task, "bmc_uart", 4096, NULL, 7, NULL) != pdPASS)
        return ESP_ERR_NO_MEM;
    /* The new task can already be handling READY. Serialize the RTC update. */
    xSemaphoreTake(control_lock, portMAX_DELAY);
    bmc_recovery_mark_bmc_alive();
    xSemaphoreGive(control_lock);
    ESP_LOGI(TAG, "BLE debug ready; D1s UART capture armed");
    return ESP_OK;
}

esp_err_t bmc_debug_boot_default(bmc_boot_t boot)
{
    xSemaphoreTake(control_lock, portMAX_DELAY);
    if (boot_decided || spi_error != ESP_OK) {
        esp_err_t result = spi_error;
        xSemaphoreGive(control_lock);
        return result;
    }
    boot_decided = true;
    if (app_ota_pending()) {
#ifdef EPASS_DISPLAY_RESCUE
        esp_err_t rerr = bmc_debug_enter_rescue("ota_pending");
        xSemaphoreGive(control_lock);
        return rerr;
#else
        held = true;
        spl_nand_hold();
        xSemaphoreGive(control_lock);
        ESP_LOGW(TAG, "Incomplete OTA: D1s held; use ota-rescue");
        return ESP_OK;
#endif
    }
#ifdef EPASS_DISPLAY_RESCUE
    if (bmc_recovery_d1s_attempts() >= 3u) {
        esp_err_t rerr = bmc_debug_enter_rescue("boot_failed");
        xSemaphoreGive(control_lock);
        return rerr;
    }
#endif
    bool fel = fel_default && boot != BMC_BOOT_KEY;
    bool charge = boot == BMC_BOOT_CHARGE && !fel;
    esp_err_t err;
    if (fel) err = spl_nand_enter_fel();
    else if (charge) err = BmcRuntimeBootCharge();
    else err = spl_nand_boot(false);
    spi_error = err;
    if (err == ESP_OK) {
        held = false;
        if (!fel && !charge)
            normal_boot_started_ms = esp_timer_get_time() / 1000;
    }
    xSemaphoreGive(control_lock);
    return err;
}
