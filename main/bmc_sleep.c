#include "bmc_sleep.h"
#include "bmc_debug.h"
#include "bmc_pass.h"
#include "bmc_power.h"
#include "bmc_recovery.h"
#include "bmc_runtime.h"
#include "bat_gauge.h"
#include "ble_debug.h"
#include "board_pins.h"
#include "bq25601.h"
#include "bootloader_common.h"
#include "esp_attr.h"
#include "esp_random.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "esp_private/esp_clk.h"
#include "soc/rtc.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "../bootloader_components/bmc_rescue/power_key.h"
#include "../bootloader_components/bmc_rescue/recovery_state.h"
#include "../bootloader_components/bmc_rescue/sleep_state.h"
#include <stdio.h>
#include <stdatomic.h>

_Static_assert(CONFIG_BOOTLOADER_CUSTOM_RESERVE_RTC_SIZE >= 16,
               "sleep and rescue share the custom RTC area");

static const char *TAG = "bmc_sleep";
static const uint64_t key_handoff_limit_ms = 3000;
static _Atomic(const char *) phase = "awake";
static _Atomic esp_err_t last_error;
static bool bootloader_ready;
static unsigned wake_cause;
static uint64_t wake_pins;
static const gpio_num_t quiet_pins[] = {
    BMC_PIN_SPI_SCLK, BMC_PIN_SPI_CS, BMC_PIN_SPI_MOSI, BMC_PIN_SPI_MISO,
    BMC_PIN_UART_RX, BMC_PIN_UART_TX, BMC_PIN_TO_APP_IRQ,
};
static const gpio_num_t output_pins[] = {
    BMC_PIN_APP_RESET, BMC_PIN_APP_CORE_DIS, BMC_PIN_MAINSYS_DIS,
};
static RTC_NOINIT_ATTR uint32_t pocket_rtc_tick;
static RTC_NOINIT_ATTR uint32_t pocket_rtc_tick_inv;
/* The charger IRQ also reports faults and charge completion. Only a known
 * absent -> present transition may wake D1s without a button press. */
enum { CABLE_OUT = 0x4f555421u, CABLE_IN = 0x504c5547u };
static RTC_NOINIT_ATTR uint32_t off_cable;

void BmcSleepRecordPowerOff(void)
{
    bool present;
    if (Bq25601ReadExternalPower(&present) == ESP_OK)
        off_cable = present ? CABLE_IN : CABLE_OUT;
    else
        off_cable = 0;
}

static bool ChargeRequested(bool present, bool key)
{
    bool inserted = off_cable == CABLE_OUT && present;
    off_cable = present ? CABLE_IN : CABLE_OUT;
#if CONFIG_BMC_BLE_DEBUG
    return inserted || (present && key);
#else
    (void)key;
    (void)inserted;
    return false;
#endif
}

bool BmcSleepChargeRequested(bool key)
{
    bool present;
    return Bq25601ReadExternalPower(&present) == ESP_OK && ChargeRequested(present, key);
}

static bool power_key_down(void)
{
    return gpio_get_level(BMC_PIN_ESP_WAKE) == 0;
}

static bool pocket_key_seen;
static bool ObservePocketKey(void)
{
    pocket_key_seen |= power_key_down();
    return pocket_key_seen;
}

static volatile uint32_t *retained(void)
{
    return (volatile uint32_t *)bootloader_common_get_rtc_retain_mem()->custom;
}

void bmc_sleep_mark_off(bool wait_release)
{
    if (wait_release) {
        retained()[1] = BMC_SLEEP_WAIT_RELEASE_MAGIC;
        retained()[2] = ~BMC_SLEEP_WAIT_RELEASE_MAGIC;
    } else {
        bmc_sleep_retain(retained(), true);
    }
    __sync_synchronize();
}

void bmc_sleep_mark_awake(void)
{
    bmc_sleep_retain(retained(), false);
    __sync_synchronize();
}

void bmc_sleep_start_key_boot(void)
{
    bmc_sleep_retain_key(retained(), rtc_time_get());
    __sync_synchronize();
}

uint64_t bmc_sleep_key_elapsed_ms(void)
{
    uint32_t elapsed_ticks = (uint32_t)rtc_time_get() - retained()[3];
    uint64_t elapsed_ms = rtc_time_slowclk_to_us(elapsed_ticks, esp_clk_slowclk_cal_get()) / 1000;
    if (elapsed_ms < key_handoff_limit_ms) return elapsed_ms;
    /* Require a fresh timing window if wakeup resets invalidated the RTC timestamp. */
    ESP_LOGW(TAG, "ignoring stale key timestamp: %llu ms", (unsigned long long)elapsed_ms);
    return 0;
}

void bmc_sleep_confirm_key_boot(bool app_ready)
{
    if (!app_ready) {
        bmc_recovery_note_d1s_failure();
    }
    bmc_sleep_mark_awake();
}

static esp_err_t off_pins(void)
{
    for (unsigned i = 0; i < sizeof(output_pins) / sizeof(output_pins[0]); ++i) {
        gpio_num_t pin = output_pins[i];
        esp_err_t err = gpio_set_level(pin, pin != BMC_PIN_APP_RESET);
        if (err != ESP_OK) return err;
        gpio_config_t cfg = {.pin_bit_mask = 1ULL << pin,
            .mode = pin == BMC_PIN_APP_RESET ? GPIO_MODE_INPUT_OUTPUT_OD : GPIO_MODE_INPUT_OUTPUT};
        err = gpio_config(&cfg);
        if (err != ESP_OK) return err;
        err = gpio_hold_en(pin);
        if (err != ESP_OK) return err;
    }
    for (unsigned i = 0; i < sizeof(quiet_pins) / sizeof(quiet_pins[0]); ++i) {
        gpio_config_t cfg = {.pin_bit_mask = 1ULL << quiet_pins[i], .mode = GPIO_MODE_INPUT};
        esp_err_t err = gpio_config(&cfg);
        if (err != ESP_OK) return err;
        err = gpio_hold_en(quiet_pins[i]);
        if (err != ESP_OK) return err;
    }
    gpio_deep_sleep_hold_en();
    gpio_config_t inputs = {
        .pin_bit_mask = (1ULL << BMC_PIN_ESP_WAKE) | (1ULL << BMC_PIN_CHRG_IRQ),
        .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    return gpio_config(&inputs);
}

static void release_pins(void)
{
    /* Program the off state before unholding: reset defaults enable both rails. */
    ESP_ERROR_CHECK(off_pins());
    gpio_deep_sleep_hold_dis();
    for (unsigned i = 0; i < sizeof(quiet_pins) / sizeof(quiet_pins[0]); ++i)
        ESP_ERROR_CHECK(gpio_hold_dis(quiet_pins[i]));
    for (unsigned i = 0; i < sizeof(output_pins) / sizeof(output_pins[0]); ++i)
        ESP_ERROR_CHECK(gpio_hold_dis(output_pins[i]));
}

static esp_err_t enter_sleep(bool pocket_allowed)
{
    phase = "charger";
    esp_err_t err = bq25601_set_otg(false);
    if (err != ESP_OK) return err;
    bq25601_status_t status;
    err = bq25601_read_status(&status);
    if (err != ESP_OK) return err;
    phase = "gpio";
    err = off_pins();
    if (err != ESP_OK) return err;
    phase = "wake_config";
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    uint64_t mask = 1ULL << BMC_PIN_ESP_WAKE;
    bool chrg_high = gpio_get_level(BMC_PIN_CHRG_IRQ) != 0;
    if (chrg_high) mask |= 1ULL << BMC_PIN_CHRG_IRQ;
    /* BLE shutdown or a pocket pulse can straddle an insertion. Re-enter via
     * deep sleep so the full BLE stack starts with a clean controller. */
    bool present = status.power_good && status.vbus != BQ25601_VBUS_USB_OTG;
    bool inserted = off_cable == CABLE_OUT && present;
    if (!inserted) off_cable = present ? CABLE_IN : CABLE_OUT;
    if (inserted) {
        err = esp_sleep_enable_timer_wakeup(10000ULL);
        if (err != ESP_OK) return err;
    } else if (pocket_allowed) {
        err = esp_sleep_enable_timer_wakeup(bmc_pass_next_pocket_sleep_us(esp_random()));
        if (err != ESP_OK) return err;
    } else if (!chrg_high) {
        err = esp_sleep_enable_timer_wakeup(60000000ULL);
        if (err != ESP_OK) return err;
    }
    err = esp_sleep_enable_gpio_wakeup_on_hp_periph_powerdown(mask, ESP_GPIO_WAKEUP_GPIO_LOW);
    if (err != ESP_OK) return err;
    uint32_t tick = (uint32_t)rtc_time_get();
    pocket_rtc_tick = tick;
    pocket_rtc_tick_inv = ~tick;
    bmc_sleep_mark_off(false);
    phase = "sleep";
    /* A key pressed during preparation must cause immediate wake, not be lost. */
    esp_deep_sleep_start();
    return ESP_FAIL;
}

static void request_key_boot(void)
{
    if (gpio_get_level(BMC_PIN_ESP_WAKE)) return;
    bmc_sleep_start_key_boot();
    esp_restart();
}

static void retry(esp_err_t err)
{
    last_error = err;
    ESP_LOGE(TAG, "%s: %s; APP remains off", phase, esp_err_to_name(err));
    int64_t retry_at = esp_timer_get_time() + 2000000;
    do {
        request_key_boot();
        ESP_ERROR_CHECK(esp_task_wdt_reset());
        vTaskDelay(pdMS_TO_TICKS(10) + 1);
    } while (esp_timer_get_time() < retry_at);
}

bmc_boot_t bmc_sleep_boot(void)
{
    bool key_boot = bmc_sleep_key_pending(retained());
    bool wait_release = bmc_sleep_wait_release(retained());
    bootloader_ready = key_boot || retained()[3] == BMC_SLEEP_BOOTLOADER_MAGIC;
    wake_cause = esp_sleep_get_wakeup_causes();
    wake_pins = esp_sleep_get_gpio_wakeup_status();
    esp_reset_reason_t reset_reason = esp_reset_reason();
    bool resume = key_boot || (bootloader_ready && (bmc_sleep_retained(retained()) || wait_release) &&
        (reset_reason == ESP_RST_DEEPSLEEP || reset_reason == ESP_RST_BROWNOUT));
    if (!resume) {
        /* Clear stale holds after a maintenance crash or a corrupted RTC marker. */
        if (reset_reason != ESP_RST_POWERON) release_pins();
        bmc_sleep_mark_awake();
        return BMC_BOOT_DEFAULT;
    }
    ESP_ERROR_CHECK(off_pins());
    if (wait_release) {
        int64_t released_at = -1;
        for (;;) {
            int64_t now = esp_timer_get_time() / 1000;
            if (gpio_get_level(BMC_PIN_ESP_WAKE)) {
                if (released_at < 0) released_at = now;
                if (now - released_at >= BMC_KEY_DEBOUNCE_MS) break;
            } else {
                released_at = -1;
            }
            ESP_ERROR_CHECK(esp_task_wdt_reset());
            vTaskDelay(pdMS_TO_TICKS(10) + 1);
        }
        bmc_sleep_mark_off(false);
    }
    /* GPIO0 may be high again by the time the application runs. Only use
     * that latched press for charge display, never for a normal key boot. */
    bool tapped = !wait_release && (key_boot || (reset_reason == ESP_RST_DEEPSLEEP &&
                   (wake_pins & (1ULL << BMC_PIN_ESP_WAKE))));
    for (;;) {
        bool pressed = power_key_down();
        if (pressed && !key_boot) bmc_sleep_start_key_boot();
        phase = "charger_init";
        esp_err_t err = bq25601_init();
        bool present = false;
        if (err == ESP_OK) err = Bq25601ReadExternalPower(&present);
        if (err == ESP_OK && ChargeRequested(present, tapped || pressed)) {
            if (bmc_recovery_boot_attempts() >= BMC_RECOVERY_FAILED_BOOTS)
                bmc_recovery_request_rescue();
            bmc_sleep_mark_awake();
            release_pins();
            phase = "awake";
            return BMC_BOOT_CHARGE;
        }
        if (pressed) break;
        key_boot = false;
        bmc_sleep_mark_off(false);
        if (err != ESP_OK) { retry(err); continue; }
        tapped = false;
        bmc_pass_init(true);
        uint32_t cur_tick = (uint32_t)rtc_time_get();
        if (pocket_rtc_tick_inv == ~pocket_rtc_tick) {
            uint64_t dt_ms = rtc_time_slowclk_to_us(cur_tick - pocket_rtc_tick,
                                                    esp_clk_slowclk_cal_get()) / 1000;
            if (dt_ms > 0 && dt_ms < 3600000ULL)
                bmc_pass_advance_time((uint32_t)dt_ms, true);
        }
        pocket_rtc_tick = cur_tick;
        pocket_rtc_tick_inv = ~cur_tick;

        bool pocket = false;
        if (bmc_pass_is_configured() && bmc_pass_get_mode() == BMC_PASS_AUTO) {
            bat_gauge_snapshot_t snap = {0};
            if (bat_gauge_init() == ESP_OK && bat_gauge_update(&snap, -1, BAT_LOAD_APP_OFF) == ESP_OK)
                pocket = bmc_pass_pocket_allowed(snap.soc_pct, snap.chg.power_good, snap.valid);
            else
                pocket = bmc_pass_pocket_allowed(0, false, false);
        }
        if (pocket && (wake_cause & (1u << ESP_SLEEP_WAKEUP_TIMER))) {
            phase = "pocket_ble";
            pocket_key_seen = false;
            ble_debug_pocket_pulse(ObservePocketKey);
            uint32_t after_tick = (uint32_t)rtc_time_get();
            uint64_t pulse_ms = rtc_time_slowclk_to_us(after_tick - pocket_rtc_tick,
                                                       esp_clk_slowclk_cal_get()) / 1000;
            if (pulse_ms > 0 && pulse_ms < 60000ULL)
                bmc_pass_advance_time((uint32_t)pulse_ms, true);
            pocket_rtc_tick = after_tick;
            pocket_rtc_tick_inv = ~after_tick;
            if (ObservePocketKey()) {
                /* Pocket BLE disabled the controller. Retain even a released
                 * tap through the C3 restart before initializing full BLE. */
                if (BmcSleepChargeRequested(true)) {
                    bmc_sleep_start_key_boot();
                    esp_restart();
                }
                if (power_key_down()) continue;
            }
            pocket = bmc_pass_pocket_allowed(0, false, false) && pocket;
        }
        retry(enter_sleep(pocket));
    }
    if (bmc_recovery_boot_attempts() >= BMC_RECOVERY_FAILED_BOOTS) bmc_recovery_request_rescue();
    release_pins();
    phase = "awake";
    return BMC_BOOT_KEY;
}

void bmc_sleep_poll(void)
{
#if CONFIG_BMC_BLE_DEBUG
    if (!bootloader_ready) { phase = "bootloader_required"; return; }
    if (!bmc_debug_prepare_sleep()) return;
    phase = "wifi_stop";
    esp_err_t err = bmc_wifi_stop();
    if (err != ESP_OK) { retry(err); return; }
    phase = "ble_stop";
    /* A short tap must not fall between the main task's two-second polls. */
    int64_t until = esp_timer_get_time() + 2000000;
    while ((err = ble_debug_stop()) == ESP_ERR_NOT_FINISHED) {
        request_key_boot();
        ESP_ERROR_CHECK(esp_task_wdt_reset());
        if (esp_timer_get_time() >= until) return;
        vTaskDelay(pdMS_TO_TICKS(10) + 1);
    }
    if (err != ESP_OK) { retry(err); return; }
    int soc = 0;
    bool vbus = false, bat_ok = false;
    bmc_runtime_pocket_battery(&soc, &vbus, &bat_ok);
    bool pocket = bmc_pass_pocket_allowed(soc, vbus, bat_ok);
    for (;;) retry(enter_sleep(pocket));
#endif
}

void bmc_sleep_status(char *out, size_t size)
{
    snprintf(out, size, " sleep=%s sleep_error=%d wake=%u wake_pins=0x%llx",
             phase, (int)last_error, wake_cause, (unsigned long long)wake_pins);
}
