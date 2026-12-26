#include "bmc_runtime.h"
#include "bmc_hci.h"
#include "bmc_lifecycle.h"
#include "bmc_recovery.h"
#include "bmc_debug.h"
#include "bmc_sleep.h"
#include "bmc_pass.h"
#include "ble_debug.h"
#include "bmc_power.h"
#include "bmc_pm.h"
#include "board_pins.h"
#include "spl_nand.h"
#include "app_ota.h"
#include "bmc_files.h"
#include "bmc_file_bench.h"
#include "bmc_link.h"
#include "driver/spi_common.h"
#include "driver/uart.h"
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_rom_crc.h"
#include "esp_rom_gpio.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "soc/spi_periph.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FRAME_SIZE 2052
#define CONTROL_REPLY_SIZE 1024
#define MAGIC 0x31434d42u
#define CHARGE_HEARTBEAT 0x47524843u /* GET word 4, "CHRG" on the wire */
#define CHARGE_TIMEOUT_MS 30000u

static const char *TAG = "bmc_runtime";
static struct bmc_lifecycle lifecycle;
static QueueHandle_t incoming;
static DMA_ATTR uint32_t replies[3][FRAME_SIZE / 4];
static const uint32_t *published, *dma_active;
static bool boot_seen;
static portMUX_TYPE wire_lock = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE battery_lock = portMUX_INITIALIZER_UNLOCKED;
static bat_gauge_snapshot_t battery;
static int64_t battery_at;
static bool battery_sampled;
static uint32_t battery_generation;
static int backlight_pwm;
static uint64_t backlight_until_ms;
static bool key_raw, key_stable;
static unsigned key_edges;
static uint64_t key_changed;
static bool key_boot_active;
static uint64_t charge_deadline_ms, next_cable_check_ms;
static int64_t key_boot_pressed_at;
static enum { KEY_BOOT_WAIT_SCREEN, KEY_BOOT_SCREEN_LIT, KEY_BOOT_NO_SPLASH } key_boot_screen;
static bool rescue_tracking, rescue_key_released, rescue_key_pressed;
static uint64_t rescue_press_at, rescue_last_activity;
static bmc_runtime_control_fn control_handler;
static uint32_t fel_sequence;
static bool fel_delivered;
static uint64_t fel_at, fel_expires;
enum { UART_BOOT_DEFAULT = 115200, UART_BOOT_FAST = 500000 };
static unsigned boot_uart_baud = UART_BOOT_DEFAULT;
static uint64_t uart_trial_until;
static bool uart_attempted, uart_declined, uart_skip_until_ready;

static bool restore_boot_uart(void)
{
    if (boot_uart_baud != UART_BOOT_DEFAULT &&
        bmc_debug_set_uart_baud(UART_BOOT_DEFAULT) != ESP_OK)
        return false;
    boot_uart_baud = UART_BOOT_DEFAULT;
    uart_trial_until = 0;
    return true;
}

static unsigned boot_uart_command(const char *command, char *out, size_t capacity, uint64_t now)
{
    if (lifecycle.armed || lifecycle.state != BMC_APP_RECOVERY || spl_nand_is_fel() || fel_sequence)
        return 2;
    if (!strcmp(command, "boot-uart-default")) {
        uart_declined = true;
        if (!restore_boot_uart()) return 3;
        snprintf(out, capacity, "%u", UART_BOOT_DEFAULT);
        return 0;
    }
    if (uart_declined || uart_skip_until_ready) return 2;
    if (!strcmp(command, "boot-uart-fast")) {
        if (boot_uart_baud == UART_BOOT_DEFAULT) {
            uart_attempted = true;
            if (bmc_debug_set_uart_baud(UART_BOOT_FAST) != ESP_OK) {
                uart_declined = true;
                return 3;
            }
            portENTER_CRITICAL(&wire_lock);
            bool interrupted = boot_seen;
            if (interrupted) bmc_debug_uart_brom_reset();
            portEXIT_CRITICAL(&wire_lock);
            boot_uart_baud = UART_BOOT_FAST;
            if (interrupted) return 3;
            uart_trial_until = now + 180;
        }
    } else if (!strcmp(command, "boot-uart-keep")) {
        if (boot_uart_baud != UART_BOOT_FAST) return 2;
        uart_trial_until = 0;
    } else if (strcmp(command, "boot-uart-probe")) {
        return 2;
    }
    snprintf(out, capacity, "%u", UART_BOOT_FAST);
    return 0;
}

void bmc_runtime_set_control(bmc_runtime_control_fn handler)
{
    control_handler = handler;
}

uint32_t bmc_runtime_battery_generation(void)
{
    portENTER_CRITICAL(&battery_lock);
    uint32_t current = battery_generation;
    portEXIT_CRITICAL(&battery_lock);
    return current;
}

void bmc_runtime_battery(const bat_gauge_snapshot_t *snapshot, uint32_t generation)
{
    portENTER_CRITICAL(&battery_lock);
    if (generation == battery_generation) {
        battery = *snapshot;
        battery_at = esp_timer_get_time();
        battery_sampled = true;
    }
    portEXIT_CRITICAL(&battery_lock);
}

static bat_gauge_snapshot_t read_battery(int64_t *age_ms);
static bool battery_valid(const bat_gauge_snapshot_t *snapshot, int64_t age_ms);

int bmc_runtime_backlight_pwm(void)
{
    portENTER_CRITICAL(&battery_lock);
    uint64_t now = esp_timer_get_time() / 1000;
    int pwm = now < backlight_until_ms ? backlight_pwm : -1;
    portEXIT_CRITICAL(&battery_lock);
    return pwm;
}

unsigned bmc_runtime_sample_load(void)
{
    if (gpio_get_level(BMC_PIN_APP_CORE_DIS)) return BAT_LOAD_APP_OFF;
    unsigned flags = 0;
    if (bmc_link_ap_active()) flags |= BAT_LOAD_AP;
    else if (bmc_link_active()) flags |= BAT_LOAD_STA;
    if (ble_debug_connected() || bmc_hci_active()) flags |= BAT_LOAD_BLE;
    if (bmc_pass_scan_active()) flags |= BAT_LOAD_SCAN;
    bool streaming;
    if (bmc_files_activity(&streaming)) flags |= streaming ? BAT_LOAD_STREAM : BAT_LOAD_FILE;
    return flags;
}

void bmc_runtime_pocket_battery(int *soc_pct, bool *vbus_present, bool *valid)
{
    int64_t age_ms = -1;
    bat_gauge_snapshot_t snap = read_battery(&age_ms);
    bool v = battery_valid(&snap, age_ms);
    if (soc_pct) *soc_pct = v ? snap.soc_pct : 0;
    if (vbus_present) *vbus_present = snap.valid && age_ms >= 0 && age_ms < 6000 && snap.chg.power_good;
    if (valid) *valid = v;
}

static bat_gauge_snapshot_t read_battery(int64_t *age_ms)
{
    portENTER_CRITICAL(&battery_lock);
    bat_gauge_snapshot_t snapshot = battery;
    int64_t sampled = battery_at;
    bool present = battery_sampled;
    portEXIT_CRITICAL(&battery_lock);
    *age_ms = present ? (esp_timer_get_time() - sampled) / 1000 : -1;
    return snapshot;
}

static bool battery_valid(const bat_gauge_snapshot_t *snapshot, int64_t age_ms)
{
    /* An open ADC input must not become a believable 0% battery reading. */
    return snapshot->valid && age_ms >= 0 && age_ms < 6000 &&
        snapshot->vbat_mv >= 1800 && snapshot->vbat_mv <= 4700 &&
        snapshot->vbat_filt_mv >= 1800 && snapshot->vbat_filt_mv <= 4700 &&
        snapshot->soc_pct >= 0 && snapshot->soc_pct <= 100;
}

static int battery_ttf(const bat_gauge_snapshot_t *snapshot, bool valid)
{
    if (valid && snapshot->power == BAT_POWER_FULL) return 0;
    if (valid && snapshot->power == BAT_POWER_CHARGING && snapshot->time_to_full_s > 0)
        return snapshot->time_to_full_s;
    return -1;
}

static int battery_tte(const bat_gauge_snapshot_t *snapshot, bool valid)
{
    if (!valid || snapshot->power != BAT_POWER_BATTERY || snapshot->chg.power_good ||
        snapshot->estimated_ma <= 0 || snapshot->time_to_empty_s < 0 ||
        snapshot->time_to_empty_s > 86400) return -1;
    return snapshot->time_to_empty_s;
}

void bmc_runtime_reset(void)
{
    bmc_hci_cancel();
    charge_deadline_ms = 0;
    /* A lost commit/rollback reply can force a D1 watchdog restart. Let that
     * boot reach Linux at the default rate even if the SPI fault persists. */
    if (uart_attempted && !lifecycle.armed) uart_skip_until_ready = true;
    uart_attempted = false;
    uart_declined = !restore_boot_uart();
    bmc_file_bench_cancel();
    bmc_files_cancel();
    bmc_pm_boot(true);
    portENTER_CRITICAL(&battery_lock);
    backlight_until_ms = 0;
    battery_sampled = false;
    ++battery_generation;
    portEXIT_CRITICAL(&battery_lock);
    if (!incoming) return;
    uint32_t epoch = esp_random();
    if (!epoch || epoch == lifecycle.epoch) epoch = lifecycle.epoch + 1;
    bmc_lifecycle_reset(&lifecycle, epoch);
    bmc_files_epoch(epoch);
    xQueueReset(incoming);
    portENTER_CRITICAL(&wire_lock);
    published = NULL;
    boot_seen = false;
    fel_sequence = 0;
    fel_delivered = false;
    fel_at = fel_expires = 0;
    portEXIT_CRITICAL(&wire_lock);
    ESP_LOGI(TAG, "boot epoch=%lu: power cuts locked until APP READY", (unsigned long)lifecycle.epoch);
}

void IRAM_ATTR bmc_runtime_boot_seen(void)
{
    bmc_pm_boot(true);
    portENTER_CRITICAL_ISR(&wire_lock);
    bmc_debug_uart_brom_reset();
    boot_seen = true;
    portEXIT_CRITICAL_ISR(&wire_lock);
}

const uint8_t *IRAM_ATTR bmc_runtime_spi_done(const uint8_t *rx, size_t bits)
{
    if (!incoming || bits != FRAME_SIZE * 8) return NULL;
    const uint32_t *words = (const uint32_t *)rx;
    if (words[0] != MAGIC && words[0] != 0) return NULL;
    if (!words[0])
        for (unsigned i = 1; i < FRAME_SIZE / 4; ++i) if (words[i]) return NULL;
    if (words[0] == MAGIC) {
        BaseType_t wake = pdFALSE;
        xQueueSendFromISR(incoming, rx, &wake);
        if (wake) portYIELD_FROM_ISR();
    }
    portENTER_CRITICAL_ISR(&wire_lock);
    if (!words[0] && dma_active && fel_sequence &&
        dma_active[2] == fel_sequence && dma_active[3] == 0x80000005u && !dma_active[5])
        fel_delivered = true;
    dma_active = published;
    const uint8_t *result = (const uint8_t *)dma_active;
    portEXIT_CRITICAL_ISR(&wire_lock);
    return result;
}

static bool AcceptBootScreen(void)
{
    if (lifecycle.state != BMC_APP_RECOVERY || spl_nand_is_fel() || fel_sequence)
        return false;
    if (!lifecycle.charge_display)
        return true;

    /* A queued report from before a BROM reset must not cancel the new timeout.
     * Retries in the same epoch must not restart the normal READY timer. */
    portENTER_CRITICAL(&wire_lock);
    bool current = !boot_seen;
    if (current) {
        lifecycle.charge_display = false;
        charge_deadline_ms = 0;
        lifecycle.released = false; /* Consume this hold until key-up. */
    }
    portEXIT_CRITICAL(&wire_lock);
    if (current)
        BmcDebugChargeHandoff();
    return current;
}

static void receive(uint64_t now)
{
    /* The ISR only arms published slots, so the third slot can hold both sides of this exchange. */
    uint32_t *reply = NULL;
    portENTER_CRITICAL(&wire_lock);
    for (unsigned i = 0; i < 3; ++i)
        if (replies[i] != published && replies[i] != dma_active) { reply = replies[i]; break; }
    portEXIT_CRITICAL(&wire_lock);
    const uint32_t *request = reply;
    if (!reply || xQueueReceive(incoming, reply, 0) != pdTRUE) return;
    if (request[0] != MAGIC || request[1] != 1 || !request[2] ||
        request[3] < 1 || request[3] > BMC_OP_HCI ||
        esp_rom_crc32_le(0, (const uint8_t *)request, FRAME_SIZE - 4) != request[512]) return;
    if (request[3] == 4) {
        if (!request[5] || request[5] > 200 ||
            memchr((char *)&request[24], 0, request[5])) return;
        const uint8_t *bytes = (const uint8_t *)request;
        for (unsigned i = 24; i < 96; ++i) if (bytes[i]) return;
        for (unsigned i = 96 + request[5]; i < 2048; ++i) if (bytes[i]) return;
    } else if (request[3] == 8) {
        for (unsigned i = 6; i < 512; ++i) if (request[i]) return;
    } else if (request[3] == 7 || request[3] == BMC_OP_HCI) {
        bool hci = request[3] == BMC_OP_HCI;
        if (request[5] < (hci ? BMC_HCI_HEADER : 4) ||
            request[5] > (hci ? BMC_HCI_MAX : BMC_FILES_WIRE_SIZE)) return;
        const uint8_t *bytes = (const uint8_t *)request;
        for (unsigned i = 24; i < 96; ++i) if (bytes[i]) return;
        for (unsigned i = 96 + request[5]; i < 2048; ++i) if (bytes[i]) return;
    } else {
        for (unsigned i = 5; i < 512; ++i) if (request[i]) return;
    }

    uint32_t op = request[3], sequence = request[2];
    bool was_armed = lifecycle.armed;
    unsigned result;
    size_t payload_length = 0;
    if (op == 2) {
        /* A BootROM IRQ invalidates the epoch before poll can reset it.
         * Commit READY and its RTC/PM effects together or reject it as stale. */
        portENTER_CRITICAL(&wire_lock);
        struct bmc_lifecycle next = lifecycle;
        result = boot_seen ? 1 : bmc_lifecycle_request(&next, op, request[4], now);
        if (!result && bmc_pm_boot(false) != ESP_OK) result = 2;
        if (!result) {
            lifecycle = next;
            charge_deadline_ms = 0;
            bmc_recovery_mark_app_ready();
        }
        portEXIT_CRITICAL(&wire_lock);
        if (!result) {
            bmc_pass_note_app_awake();
            uart_skip_until_ready = false;
            bmc_debug_uart_boot_finished();
        }
    } else if (request[3] <= 3) {
        result = bmc_lifecycle_request(&lifecycle, request[3], request[4], now);
        if (op == 1) {
            /* srgnboot can keep showing charge status without arming READY.
             * Linux GETs carry PWM + 1 (or zero) and cannot extend this wait. */
            uint32_t hint = request[4];
            if (hint == CHARGE_HEARTBEAT && charge_deadline_ms && lifecycle.charge_display)
                charge_deadline_ms = now + CHARGE_TIMEOUT_MS;
            portENTER_CRITICAL(&battery_lock);
            backlight_pwm = hint && hint <= 256 ? (int)hint - 1 : -1;
            backlight_until_ms = now + 6000;
            portEXIT_CRITICAL(&battery_lock);
        }
    } else if (request[4] != lifecycle.epoch) {
        result = 1;
    } else if (op == BMC_OP_CHARGE_DONE) {
        /* A BROM reset invalidates the queued epoch. Never synthesize APP READY. */
        result = 2;
        if (BmcDebugChargeAllowed() && !spl_nand_is_fel()) {
            portENTER_CRITICAL(&wire_lock);
            if (!boot_seen && !fel_sequence) {
                result = bmc_lifecycle_request(&lifecycle, op, request[4], now);
                if (!result) charge_deadline_ms = 0;
            }
            portEXIT_CRITICAL(&wire_lock);
        }
    } else if (!control_handler || app_ota_pending() || lifecycle.state == BMC_APP_STOPPING) {
        result = 2;
    } else if (op == BMC_OP_HCI) {
        result = 2;
        if (bmc_runtime_app_ready() && !fel_sequence && bmc_debug_hci_allowed()) {
            payload_length = bmc_hci_exchange((uint8_t *)&reply[24], request[5], now);
            result = payload_length ? 0 : 3;
        }
    } else if (op == 8) {
        result = 2;
#ifdef EPASS_TOUCH_PAYLOAD
        extern const uint8_t _binary_fr4_start[], _binary_fr4_end[];
        size_t offset = request[5], size = _binary_fr4_end - _binary_fr4_start;
        if (lifecycle.state == BMC_APP_RECOVERY && !lifecycle.armed && !fel_sequence && offset < size) {
            payload_length = size - offset;
            if (payload_length > 1952) payload_length = 1952;
            memcpy(&reply[24], _binary_fr4_start + offset, payload_length);
            result = 0;
        }
#endif
    } else if (request[3] >= 6) {
        if (!lifecycle.armed || fel_sequence) result = 2;
        else if (request[3] == 6) {
            payload_length = bmc_files_poll((uint8_t *)&reply[24]);
            result = 0;
        } else result = bmc_files_reply((const uint8_t *)&request[24], request[5]) ? 0 : 3;
    } else if (request[3] == 4) {
        char command[201];
        memcpy(command, &request[24], request[5]);
        command[request[5]] = 0;
        char *control_reply = (char *)&reply[24];
        memset(control_reply, 0, CONTROL_REPLY_SIZE);
        if (!strncmp(command, "boot-uart-", 10)) {
            result = boot_uart_command(command, control_reply, CONTROL_REPLY_SIZE, now);
        } else if (!strcmp(command, "boot-grow-start") || !strcmp(command, "boot-grow-done")) {
            result = lifecycle.state == BMC_APP_RECOVERY && !lifecycle.armed &&
                     !lifecycle.charge_display && !fel_sequence && !spl_nand_is_fel() &&
                     BmcDebugDataGrowth(!strcmp(command, "boot-grow-start")) ? 0 : 2;
        } else if (!strcmp(command, "boot-screen-lit") || !strcmp(command, "boot-screen-unavailable")) {
            if (!AcceptBootScreen()) {
                result = 2;
            } else {
                bool lit = !strcmp(command, "boot-screen-lit");
                if (key_boot_active && key_boot_screen != KEY_BOOT_SCREEN_LIT)
                    key_boot_screen = lit ? KEY_BOOT_SCREEN_LIT : KEY_BOOT_NO_SPLASH;
                ESP_LOGI(TAG, "boot screen: %s", lit ? "lit" : "unavailable");
                result = 0;
            }
        } else if (!strcmp(command, "file-bench-status")) {
            bmc_file_bench_status(control_reply, CONTROL_REPLY_SIZE);
            result = 0;
        } else if (!strcmp(command, "file-bench-write-samples") || !strcmp(command, "file-bench-read-samples")) {
            bmc_file_bench_samples(!strcmp(command, "file-bench-write-samples"), control_reply, CONTROL_REPLY_SIZE);
            result = 0;
        } else if (!strcmp(command, "file-bench-cancel")) {
            bmc_file_bench_cancel();
            result = 0;
        } else if (!strcmp(command, "file-bench")) {
            result = !lifecycle.armed || fel_sequence ? 2 :
                bmc_file_bench_start() == ESP_OK ? 0 : 3;
        } else if (!strncmp(command, "net-", 4)) {
            bool tcp = !strncmp(command, "net-tcp ", 8);
            result = !lifecycle.armed || fel_sequence ? 2 :
                bmc_link_network_command(command, control_reply, tcp ? FRAME_SIZE - 100 : CONTROL_REPLY_SIZE) == ESP_OK ? 0 : 3;
            if (!result && tcp && control_reply[0] == '@') {
                payload_length = 3 + (uint8_t)control_reply[1] + ((uint8_t)control_reply[2] << 8);
                if (payload_length > FRAME_SIZE - 100) { result = 3; payload_length = 0; }
            }
        } else if (!strcmp(command, "stream-close")) {
            bmc_files_set_stream_session(0);
            snprintf(control_reply, CONTROL_REPLY_SIZE, "{\"stream\":\"closed\"}");
            result = 0;
        } else if (!strncmp(command, "stream-open ", 12)) {
            char *end = NULL;
            unsigned long s = strtoul(command + 12, &end, 10);
            if (!lifecycle.armed || fel_sequence) {
                result = 2;
            } else if (!command[12] || *end || !s || s > UINT32_MAX) {
                result = 3;
            } else if (!bmc_files_set_stream_session((uint32_t)s)) {
                result = 2;
            } else {
                snprintf(control_reply, CONTROL_REPLY_SIZE, "{\"stream\":\"open\",\"session\":%lu}", s);
                result = 0;
            }
        } else if (strcmp(command, "rescue-bridge") && strcmp(command, "otg-on") && strcmp(command, "otg-off") &&
            strcmp(command, "wifi-ap") && strcmp(command, "wifi-stop") &&
            strcmp(command, "wifi-status") && strncmp(command, "wifi-sta ", 9) &&
            strncmp(command, "bootinfo-set ", 13) && strncmp(command, "ble-", 4) &&
            strcmp(command, "time-status") && strncmp(command, "date ", 5) &&
            strncmp(command, "time ", 5) && strncmp(command, "time-policy ", 12)) {
            result = 2;
        } else {
            result = control_handler(command, control_reply, CONTROL_REPLY_SIZE) == ESP_OK ? 0 : 3;
        }
        if (!payload_length) {
            control_reply[CONTROL_REPLY_SIZE - 1] = 0;
            payload_length = strlen(control_reply);
        }
    } else if (fel_sequence) {
        result = 2;
    } else {
        result = 0;
        portENTER_CRITICAL(&wire_lock);
        fel_sequence = request[2];
        fel_delivered = false;
        fel_expires = now + 3000;
        portEXIT_CRITICAL(&wire_lock);
    }
    if (!was_armed && lifecycle.armed && key_stable) lifecycle.released = false;
    int64_t age_ms;
    bat_gauge_snapshot_t snapshot = read_battery(&age_ms);
    bool fresh = snapshot.valid && age_ms >= 0 && age_ms < 6000;
    bool valid = battery_valid(&snapshot, age_ms);
    memset(reply, 0, 96);
    memset((uint8_t *)reply + 96 + payload_length, 0, FRAME_SIZE - 96 - payload_length);
    reply[0] = MAGIC;
    reply[1] = 1;
    reply[2] = sequence;
    reply[3] = op | 0x80000000u;
    reply[4] = lifecycle.epoch;
    reply[5] = result;
    reply[6] = lifecycle.state;
    reply[7] = lifecycle.armed | (valid << 1) |
        ((valid && snapshot.power == BAT_POWER_CHARGING) << 2) |
        ((valid && snapshot.power == BAT_POWER_FULL) << 3) |
        ((fresh && snapshot.chg.power_good) << 4);
    reply[8] = valid ? snapshot.vbat_filt_mv : 0;
    reply[9] = valid ? (uint32_t)snapshot.soc_pct : 0;
    reply[10] = now / 1000;
    if (op == 6 || op == 8 || op == BMC_OP_HCI) reply[11] = payload_length;
    /* Reserved zero means no estimate (also for older firmware). */
    reply[12] = (uint32_t)(battery_ttf(&snapshot, valid) + 1);
    reply[13] = bmc_pass_unread_count();
    reply[14] = (uint32_t)(battery_tte(&snapshot, valid) + 1);
    /* Remaining freshness at reply time, in ms. Older peers send zero. */
    reply[15] = valid ? (uint32_t)(6000 - age_ms) : 0;
    snprintf((char *)&reply[16], 32, "%.31s", esp_app_get_description()->version);
    reply[512] = esp_rom_crc32_le(0, (const uint8_t *)reply, FRAME_SIZE - 4);
    portENTER_CRITICAL(&wire_lock);
    published = reply;
    portEXIT_CRITICAL(&wire_lock);
}

esp_err_t bmc_runtime_power_on(void)
{
    bmc_runtime_reset();
    esp_err_t err = bmc_mainsys_set(true);
    if (err == ESP_OK) err = gpio_set_level(BMC_PIN_APP_CORE_DIS, 0);
    if (err == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(20) + 1);
        err = gpio_set_direction(BMC_PIN_SPI_MISO, GPIO_MODE_INPUT_OUTPUT);
    }
    if (err == ESP_OK) {
        /* gpio_output_enable() clears GPIO-matrix routing in ESP-IDF. */
        esp_rom_gpio_connect_out_signal(BMC_PIN_SPI_MISO,
            spi_periph_signal[SPI2_HOST].spiq_out, false, false);
        err = uart_set_pin(UART_NUM_0, BMC_PIN_UART_TX, BMC_PIN_UART_RX,
                           UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    }
    return err;
}

static void cut_power(bool forced)
{
    /* Stop Wi-Fi before removing its rail; a stop failure leaves rescue powered. */
    esp_err_t err = bmc_mainsys_prepare_off();
    if (forced) err = ESP_OK;
    if (err != ESP_OK) {
        /* Linux can already be halted. Retry an accepted shutdown locally
         * without bypassing the Wi-Fi interlock or requiring a new request. */
        if (lifecycle.state == BMC_APP_STOPPING)
            lifecycle.shutdown_at = esp_timer_get_time() / 1000 + BMC_SHUTDOWN_DELAY_MS;
        ESP_LOGE(TAG, "Wi-Fi stop failed: %s; soft poweroff deferred", esp_err_to_name(err));
        return;
    }
    BmcSleepRecordPowerOff();
    bmc_sleep_mark_off(key_raw);
    err = spl_nand_hold();
    /* Avoid back-powering the unpowered APP through idle-high signal pins. */
    if (err == ESP_OK) err = gpio_set_direction(BMC_PIN_UART_TX, GPIO_MODE_INPUT);
    if (err == ESP_OK) err = gpio_set_direction(BMC_PIN_SPI_MISO, GPIO_MODE_INPUT);
    if (err == ESP_OK) err = gpio_set_level(BMC_PIN_APP_CORE_DIS, 1);
    if (err == ESP_OK) err = forced ? bmc_mainsys_force_off() : bmc_mainsys_set(false);
    if (err == ESP_OK) {
        lifecycle.state = BMC_APP_OFF;
        key_boot_active = false;
        lifecycle.armed = false;
        lifecycle.released = false;
        lifecycle.shutdown_at = 0;
        next_cable_check_ms = 0;
        ESP_LOGI(TAG, "APP powered off; waiting for key release before deep sleep");
    } else {
        bmc_sleep_mark_awake();
        bmc_runtime_power_on();
        ESP_LOGE(TAG, "power cut failed: %s; power restored for recovery", esp_err_to_name(err));
    }
}

bool BmcRuntimeChargePending(void)
{
    return charge_deadline_ms != 0;
}

esp_err_t BmcRuntimeBootCharge(void)
{
    /* srgnboot handles key release and decides whether to start Linux. */
    key_boot_active = false;
    bmc_sleep_mark_awake();
    esp_err_t err = ESP_OK;
    if (lifecycle.state == BMC_APP_OFF) {
        err = bmc_runtime_power_on();
        if (err == ESP_OK) app_ota_normal_boot();
    }
    if (err == ESP_OK) err = SplNandBootCharge();
    if (err == ESP_OK) {
        lifecycle.charge_display = true;
        charge_deadline_ms = esp_timer_get_time() / 1000 + CHARGE_TIMEOUT_MS;
        ESP_LOGI(TAG, "charge boot; waiting for heartbeat, CHARGE_DONE or boot screen");
    } else {
        ESP_LOGE(TAG, "charge boot: %s", esp_err_to_name(err));
        cut_power(false);
    }
    return err;
}

void bmc_runtime_resume_key_boot(void)
{
    key_changed = esp_timer_get_time() / 1000;
    key_raw = key_stable = gpio_get_level(BMC_PIN_ESP_WAKE) == 0;
    key_boot_pressed_at = (int64_t)key_changed - (int64_t)bmc_sleep_key_elapsed_ms();
    key_boot_screen = KEY_BOOT_WAIT_SCREEN;
    key_boot_active = true;
}

static enum bmc_button_action poll_key_boot(uint64_t now)
{
    if (!key_stable) {
        bool confirmed = key_boot_screen == KEY_BOOT_SCREEN_LIT ||
            (key_boot_screen == KEY_BOOT_NO_SPLASH &&
             (int64_t)key_changed - key_boot_pressed_at >= BMC_KEY_NO_SPLASH_MS);
        key_boot_active = false;
        lifecycle.released = true;
        if (!confirmed) return BMC_BUTTON_CUT;
        /* Key-up confirms intent. Only the READY timeout counts a failed boot. */
        bmc_sleep_mark_awake();
    } else if (key_raw && (int64_t)now - key_boot_pressed_at >= BMC_KEY_RESCUE_MS) {
        key_boot_active = false;
        bmc_sleep_mark_awake();
        return BMC_BUTTON_RESCUE;
    }
    return BMC_BUTTON_NONE;
}

void bmc_runtime_poll(void)
{
    if (!incoming) return;
    portENTER_CRITICAL(&wire_lock);
    bool rebooted = boot_seen;
    portEXIT_CRITICAL(&wire_lock);
    if (rebooted) {
        /* The BootROM's SPI reset starts the new epoch, including the first
         * reset of a charge boot. Keep its charge heartbeat deadline. */
        uint64_t deadline = charge_deadline_ms;
        bool display = lifecycle.charge_display && deadline;
        uint64_t cut_at = lifecycle.charge_display && lifecycle.state == BMC_APP_STOPPING
            ? lifecycle.shutdown_at : 0;
        bmc_runtime_reset();
        charge_deadline_ms = deadline;
        lifecycle.charge_display = display;
        /* CHARGE_DONE commits the power cut even if the ROM starts a new epoch. */
        if (cut_at) {
            lifecycle.state = BMC_APP_STOPPING;
            lifecycle.charge_display = true;
            lifecycle.shutdown_at = cut_at;
        } else if (!deadline) {
            /* A standalone D1s reset after READY has no GPIO boot command. */
            bmc_debug_watch_boot();
        }
    }
    uint64_t now = esp_timer_get_time() / 1000;
    if (uart_trial_until && now >= uart_trial_until) uart_declined = true;
    if (uart_declined && boot_uart_baud != UART_BOOT_DEFAULT) restore_boot_uart();
    receive(now);
    if (bmc_hci_active() && (!bmc_runtime_app_ready() || fel_sequence || !bmc_debug_hci_allowed()))
        bmc_hci_cancel();
    if (charge_deadline_ms && now >= charge_deadline_ms && BmcDebugChargeAllowed()) {
        ESP_LOGW(TAG, "charge display timed out before boot handoff, returning to sleep");
        cut_power(false);
        return;
    }
    bmc_files_allow(bmc_runtime_app_ready() &&
                    !app_ota_pending() && !fel_sequence);
    portENTER_CRITICAL(&wire_lock);
    bool delivered = fel_delivered;
    portEXIT_CRITICAL(&wire_lock);
    if (delivered && !fel_at) fel_at = now + 1000;
    if (fel_at && now >= fel_at) {
        char response[512];
        fel_at = fel_expires = 0;
        portENTER_CRITICAL(&wire_lock);
        fel_sequence = 0;
        fel_delivered = false;
        portEXIT_CRITICAL(&wire_lock);
        esp_err_t err = control_handler("fel", response, sizeof(response));
        ESP_LOGI(TAG, "APP requested FEL: %s", esp_err_to_name(err));
        return;
    } else if (!delivered && fel_expires && now >= fel_expires) {
        portENTER_CRITICAL(&wire_lock);
        fel_sequence = 0;
        fel_expires = 0;
        portEXIT_CRITICAL(&wire_lock);
    }
    bool pressed = gpio_get_level(BMC_PIN_ESP_WAKE) == 0;
    if (pressed != key_raw) {
        key_raw = pressed;
        key_changed = now;
        ++key_edges;
        ESP_LOGI(TAG, "power key GPIO%d level=%d state=%u", BMC_PIN_ESP_WAKE,
                 !pressed, (unsigned)lifecycle.state);
    }
    if (now - key_changed >= BMC_KEY_DEBOUNCE_MS) key_stable = key_raw;
    bool rescue = bmc_debug_in_rescue();
    bool bridge_ready = lifecycle.state != BMC_APP_OFF && !gpio_get_level(BMC_PIN_TO_APP_IRQ);
    if (rescue || bridge_ready) {
        if (!rescue_tracking) {
            rescue_tracking = true;
            rescue_key_released = !key_stable;
            rescue_key_pressed = false;
            rescue_last_activity = now;
        }
        if (rescue) {
            int64_t age_ms = -1;
            bat_gauge_snapshot_t snap = read_battery(&age_ms);
            bool vbus_pg = snap.valid && age_ms >= 0 && age_ms < 6000 && snap.chg.power_good;
            if (vbus_pg || !bmc_debug_rescue_idle_eligible()) {
                rescue_last_activity = now;
            } else if (now - rescue_last_activity >= 600000u) {
                rescue_tracking = false;
                bmc_debug_exit_rescue();
                cut_power(true);
                return;
            }
        }
        if (!key_stable) {
            if (rescue && rescue_key_released && rescue_key_pressed) {
                uint64_t dur = now - rescue_press_at;
                if (dur >= BMC_KEY_DEBOUNCE_MS && dur < 1500u) {
                    bmc_debug_note_rescue_key();
                    rescue_last_activity = now;
                }
            }
            rescue_key_released = true;
            rescue_key_pressed = false;
        } else if (rescue_key_released) {
            if (!rescue_key_pressed) {
                rescue_key_pressed = true;
                rescue_press_at = now;
                rescue_last_activity = now;
            } else if (now - rescue_press_at >= 2000u) {
                rescue_tracking = false;
                if (rescue) bmc_debug_exit_rescue();
                cut_power(true);
                return;
            }
        }
        return;
    }
    rescue_tracking = false;
    enum bmc_button_action action = key_boot_active ? poll_key_boot(now) :
        bmc_lifecycle_button(&lifecycle, key_stable, now);
    /* Also cover the interval between cutting both rails and entering sleep. */
    if (lifecycle.state == BMC_APP_OFF && lifecycle.released &&
        (action == BMC_BUTTON_BOOT || (!key_raw && now >= next_cable_check_ms)) &&
        BmcDebugChargeAllowed()) {
        next_cable_check_ms = now + 200;
        if (BmcSleepChargeRequested(action == BMC_BUTTON_BOOT)) {
            (void)BmcRuntimeBootCharge();
            return;
        }
    }
    if (action == BMC_BUTTON_RESCUE) {
#ifdef EPASS_DISPLAY_RESCUE
        esp_err_t err = bmc_debug_key_rescue();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "display rescue failed: %s; entering ROM rescue", esp_err_to_name(err));
            bmc_recovery_request_rescue();
        }
#else
        bmc_recovery_request_rescue();
#endif
    } else if (action == BMC_BUTTON_BOOT && !app_ota_pending()) {
        bmc_sleep_start_key_boot();
        key_boot_pressed_at = key_changed;
        key_boot_screen = KEY_BOOT_WAIT_SCREEN;
        key_boot_active = true;
        esp_err_t err = bmc_runtime_power_on();
        if (err == ESP_OK) {
            app_ota_normal_boot();
            err = spl_nand_boot(false);
            if (err == ESP_OK) bmc_debug_watch_boot();
        }
        ESP_LOGI(TAG, "power button boot: %s", esp_err_to_name(err));
    } else if (action == BMC_BUTTON_CUT ||
               (lifecycle.shutdown_at && now >= lifecycle.shutdown_at &&
                (!lifecycle.charge_display || BmcDebugChargeAllowed()))) {
        cut_power(action == BMC_BUTTON_CUT);
    }
}

bool bmc_runtime_can_sleep(void)
{
    return lifecycle.state == BMC_APP_OFF && lifecycle.released &&
        !key_raw && !key_stable && !bmc_mainsys_enabled();
}

bool bmc_runtime_app_ready(void)
{
    portENTER_CRITICAL(&wire_lock);
    bool ready = !boot_seen && lifecycle.armed && lifecycle.state == BMC_APP_RUNNING;
    portEXIT_CRITICAL(&wire_lock);
    return ready;
}

void bmc_runtime_status(char *out, size_t size)
{
    int64_t age_ms;
    bat_gauge_snapshot_t snapshot = read_battery(&age_ms);
    bool valid = battery_valid(&snapshot, age_ms);
    snprintf(out, size, "epoch=%lu state=%u armed=%u mainsys=%u boot_attempts=%u key_gpio=%d key_level=%d key_stable=%u key_released=%u key_edges=%u bat_valid=%u bat_mv=%lu bat_filt_mv=%lu bat_soc=%d bat_age_ms=%lld bat_ttf_s=%d bat_tte_s=%d bat_est_ma=%d bat_load=%u bat_adj_mv=%d",
             (unsigned long)lifecycle.epoch, (unsigned)lifecycle.state,
             lifecycle.armed, bmc_mainsys_enabled(), bmc_recovery_boot_attempts(),
             BMC_PIN_ESP_WAKE, gpio_get_level(BMC_PIN_ESP_WAKE), key_stable,
             lifecycle.released, key_edges, valid,
             (unsigned long)(valid ? snapshot.vbat_mv : 0),
             (unsigned long)(valid ? snapshot.vbat_filt_mv : 0),
             valid ? snapshot.soc_pct : 0, (long long)age_ms, battery_ttf(&snapshot, valid),
             battery_tte(&snapshot, valid), valid ? snapshot.estimated_ma : 0,
             valid ? snapshot.load_flags : 0, valid ? snapshot.correction_mv : 0);
}

esp_err_t bmc_runtime_init(void)
{
    esp_err_t file_err = bmc_files_init();
    if (file_err != ESP_OK) return file_err;
    gpio_config_t inputs = {.pin_bit_mask = (1ULL << BMC_PIN_ESP_WAKE) | (1ULL << BMC_PIN_TO_APP_IRQ),
        .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE};
    esp_err_t err = gpio_config(&inputs);
    if (err != ESP_OK) return err;
    err = gpio_set_level(BMC_PIN_APP_CORE_DIS, 0);
    if (err != ESP_OK) return err;
    gpio_config_t core = {.pin_bit_mask = 1ULL << BMC_PIN_APP_CORE_DIS,
        .mode = GPIO_MODE_INPUT_OUTPUT};
    err = gpio_config(&core);
    if (err != ESP_OK) return err;
    incoming = xQueueCreate(2, FRAME_SIZE);
    if (!incoming) return ESP_ERR_NO_MEM;
    key_raw = key_stable = gpio_get_level(BMC_PIN_ESP_WAKE) == 0;
    key_boot_active = false;
    key_changed = esp_timer_get_time() / 1000;
    published = replies[0];
    bmc_runtime_reset();
    return ESP_OK;
}
