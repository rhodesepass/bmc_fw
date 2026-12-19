#include "bmc_sleep_stub.h"
#include "../main/bmc_sleep.c"
#include <string.h>

bool bmc_debug_prepare_sleep(void) { return ready; }
esp_err_t bmc_wifi_stop(void) { ++stop_calls; return wifi_error; }
esp_err_t ble_debug_stop(void) { ++stop_calls; return ble_error; }
void bmc_recovery_request_rescue(void) { longjmp(jump, 3); }
unsigned bmc_recovery_boot_attempts(void) { return bmc_recovery_decode(rtc.custom[0]); }
unsigned bmc_recovery_d1s_attempts(void) { return bmc_recovery_decode_d1s(rtc.custom[0]); }
void bmc_recovery_note_d1s_failure(void)
{
    unsigned c3 = bmc_recovery_decode(rtc.custom[0]);
    unsigned d1s = bmc_recovery_decode_d1s(rtc.custom[0]);
    if (d1s < 15u) ++d1s;
    rtc.custom[0] = bmc_recovery_encode_pair(c3, d1s);
}
esp_err_t bq25601_init(void) { ++charge_calls; return charge_error; }
esp_err_t bq25601_set_otg(bool enable) { assert(!enable); ++charge_calls; return charge_error; }

static bool pass_configured;
static bmc_pass_mode_t pass_mode = BMC_PASS_AUTO;
static uint32_t pass_pocket_ms;
static int fake_soc = 80;
static bool fake_vbus;
static bool fake_otg, plug_during_pulse;
static esp_err_t read_error;
esp_err_t Bq25601ReadExternalPower(bool *present)
{
    if (read_error) return read_error;
    *present = fake_vbus && !fake_otg;
    return ESP_OK;
}
esp_err_t bq25601_read_status(bq25601_status_t *s)
{
    *s = (bq25601_status_t){ .power_good = fake_vbus,
        .vbus = fake_otg ? BQ25601_VBUS_USB_OTG : BQ25601_VBUS_USB_SDP };
    return charge_error;
}
static unsigned pulse_calls;
static bool press_key_during_pulse, release_during_pulse;

void bmc_pass_init(bool fast_wake) { (void)fast_wake; }
void bmc_pass_advance_time(uint32_t delta_ms, bool in_pocket)
{
    if (in_pocket) pass_pocket_ms += delta_ms;
}
bool bmc_pass_is_configured(void) { return pass_configured; }
bmc_pass_mode_t bmc_pass_get_mode(void) { return pass_mode; }
bool bmc_pass_pocket_allowed(int bat_soc_pct, bool vbus_present, bool bat_valid)
{
    if (!pass_configured || pass_mode != BMC_PASS_AUTO || pass_pocket_ms >= BMC_PASS_POCKET_LIMIT_MS)
        return false;
    if (!vbus_present && bat_valid && bat_soc_pct < BMC_PASS_MIN_SOC_PCT)
        return false;
    return true;
}
uint64_t bmc_pass_next_pocket_sleep_us(uint32_t random_word)
{
    return (25000ULL + (random_word % 6001u)) * 1000ULL;
}
esp_err_t bat_gauge_init(void) { return ESP_OK; }
esp_err_t bat_gauge_update(bat_gauge_snapshot_t *out, int backlight_pwm, unsigned flags)
{
    assert(backlight_pwm == -1);
    assert(flags == BAT_LOAD_APP_OFF);
    memset(out, 0, sizeof(*out));
    out->valid = true;
    out->soc_pct = fake_soc;
    out->chg.power_good = fake_vbus;
    return ESP_OK;
}
void bmc_runtime_pocket_battery(int *soc_pct, bool *vbus_present, bool *valid)
{
    *soc_pct = fake_soc;
    *vbus_present = fake_vbus;
    *valid = true;
}
void ble_debug_pocket_pulse(bool (*abort_requested)(void))
{
    /* Both power rails must remain off throughout pocket BLE wakeup. */
    assert(levels[18] == 1 && levels[19] == 1 && levels[3] == 0);
    ++pulse_calls;
    now_ms += 260;
    if (plug_during_pulse) fake_vbus = true;
    if (press_key_during_pulse) {
        levels[0] = 0;
        assert(abort_requested && abort_requested());
        if (release_during_pulse) levels[0] = 1;
    }
}

static void fresh(void)
{
    memset(&rtc, 0, sizeof(rtc));
    memset(held, 0, sizeof(held));
    memset(modes, 0, sizeof(modes));
    memset(levels, 0, sizeof(levels));
    levels[0] = levels[2] = 1;
    reason = ESP_RST_DEEPSLEEP;
    cause = 1;
    pins = 1ULL << 2;
    ready = deep_hold = false;
    charge_error = wifi_error = ble_error = config_error = 0;
    retries = charge_calls = stop_calls = 0;
    timer_us = wake_mask = 0;
    now_ms = 0;
    key_release_ms = retry_exit_ms = UINT64_MAX;
    pass_configured = false;
    pass_mode = BMC_PASS_AUTO;
    pass_pocket_ms = 0;
    fake_soc = 80;
    fake_vbus = fake_otg = plug_during_pulse = false;
    read_error = ESP_OK;
    BmcSleepRecordPowerOff();
    pulse_calls = 0;
    press_key_during_pulse = release_during_pulse = false;
    pocket_rtc_tick = pocket_rtc_tick_inv = 0;
    rtc.custom[0] = bmc_recovery_encode(0);
    rtc.custom[3] = BMC_SLEEP_BOOTLOADER_MAGIC;
    bootloader_ready = true;
    bmc_sleep_retain(rtc.custom, true);
}

static void wake(void) { assert(!bmc_sleep_boot()); }

static void expect_sleep(void (*fn)(void))
{
    int event = setjmp(jump);
    if (!event) { fn(); assert(!"expected sleep"); }
    assert(event == 1);
    assert(bmc_sleep_retained(rtc.custom));
    assert(levels[18] && levels[19] && !levels[3]);
    assert(held[18] && held[19] && held[3] && deep_hold);
    assert(held[21] && modes[21] == GPIO_MODE_INPUT);
    assert(held[7] && modes[7] == GPIO_MODE_INPUT);
    assert(bmc_recovery_decode(rtc.custom[0]) == 0);
    assert(wake_mask & 1);
}

static void TestChargeWake(void)
{
    fresh();
    reason = ESP_RST_POWERON;
    fake_vbus = true;
    assert(bmc_sleep_boot() == BMC_BOOT_DEFAULT);

    fresh();
    fake_vbus = true;
    assert(bmc_sleep_boot() == BMC_BOOT_CHARGE);
    assert(!held[18] && !held[19] && !held[3]);
    assert(!bmc_sleep_key_pending(rtc.custom) && !bmc_sleep_retained(rtc.custom));
    assert(!bmc_recovery_d1s_attempts());

    // Screen timeout, still plugged. Further charger interrupts stay dark.
    BmcSleepRecordPowerOff();
    bmc_sleep_mark_off(false);
    expect_sleep(wake);
    expect_sleep(wake);
    fake_vbus = false;
    expect_sleep(wake);
    fake_vbus = true;
    assert(bmc_sleep_boot() == BMC_BOOT_CHARGE);

    // A short press may be gone before bootloader or application sampling.
    fresh();
    fake_vbus = true;
    BmcSleepRecordPowerOff();
    pins = 1;
    assert(levels[0] && bmc_sleep_boot() == BMC_BOOT_CHARGE);
    fresh();
    fake_vbus = true;
    BmcSleepRecordPowerOff();
    bmc_sleep_retain_key(rtc.custom, 0);
    pins = 0;
    assert(bmc_sleep_boot() == BMC_BOOT_CHARGE && !bmc_sleep_key_pending(rtc.custom));
    fresh();
    fake_vbus = true;
    BmcSleepRecordPowerOff();
    levels[0] = 0;
    assert(bmc_sleep_boot() == BMC_BOOT_CHARGE && !bmc_sleep_key_pending(rtc.custom));

    fresh();
    fake_vbus = true;
    BmcSleepRecordPowerOff();
    bmc_sleep_mark_off(true);
    pins = 1;
    levels[0] = 0;
    key_release_ms = 80;
    expect_sleep(wake);

    fresh();
    fake_otg = fake_vbus = true;
    expect_sleep(wake);
    fresh();
    fake_vbus = true;
    BmcSleepRecordPowerOff();
    read_error = ESP_FAIL;
    assert(!BmcSleepChargeRequested(false));
    read_error = ESP_OK;
    assert(!BmcSleepChargeRequested(false));
    assert(BmcSleepChargeRequested(true));

    // Plugged between the cut and deep sleep. Do not consume the edge.
    fresh();
    ready = fake_vbus = true;
    expect_sleep(bmc_sleep_poll);
    assert(timer_us == 10000);
    cause = 1u << ESP_SLEEP_WAKEUP_TIMER;
    pins = 0;
    assert(bmc_sleep_boot() == BMC_BOOT_CHARGE);

    fresh();
    pass_configured = plug_during_pulse = true;
    cause = 1u << ESP_SLEEP_WAKEUP_TIMER;
    pins = 0;
    expect_sleep(wake);
    assert(timer_us == 10000 && pulse_calls == 1);
    assert(bmc_sleep_boot() == BMC_BOOT_CHARGE && pulse_calls == 1);

    fresh();
    fake_vbus = pass_configured = true;
    BmcSleepRecordPowerOff();
    cause = 1u << ESP_SLEEP_WAKEUP_TIMER;
    pins = 0;
    press_key_during_pulse = release_during_pulse = true;
    int event = setjmp(jump);
    if (!event) { bmc_sleep_boot(); assert(!"expected a retained tap"); }
    assert(event == 4 && bmc_sleep_key_pending(rtc.custom) && levels[0]);
    assert(bmc_sleep_boot() == BMC_BOOT_CHARGE);

    fresh();
    fake_vbus = ready = true;
    BmcSleepRecordPowerOff();
    ble_error = ESP_ERR_NOT_FINISHED;
    levels[0] = 0;
    event = setjmp(jump);
    if (!event) { bmc_sleep_poll(); assert(!"expected a retained BLE-stop tap"); }
    assert(event == 4 && bmc_sleep_key_pending(rtc.custom));
    levels[0] = 1;
    pins = 0;
    assert(bmc_sleep_boot() == BMC_BOOT_CHARGE);
}

int main(void)
{
    TestChargeWake();
    fresh();
    expect_sleep(wake);
    assert(charge_calls == 2 && !stop_calls && wake_mask == 5 && !timer_us);
    fresh();
    levels[2] = 0;
    expect_sleep(wake);
    assert(wake_mask == 1 && timer_us == 60000000);
    fresh();
    pins = 5;
    expect_sleep(wake);
    fresh();
    reason = ESP_RST_BROWNOUT;
    pins = 0;
    expect_sleep(wake);
    fresh();
    pins = 1;
    bmc_sleep_retain_key(rtc.custom, 0);
    now_ms = 500;
    expect_sleep(wake);
    fresh();
    reason = ESP_RST_BROWNOUT;
    levels[0] = 0;
    key_release_ms = 100;
    bmc_sleep_mark_off(true);
    expect_sleep(wake);
    assert(now_ms >= 100);
    fresh();
    pins = 5;
    reason = ESP_RST_BROWNOUT;
    levels[0] = 0;
    now_ms = 500;
    bmc_sleep_retain_key(rtc.custom, 200);
    assert(bmc_sleep_boot());
    assert(charge_calls == 1 && bmc_sleep_key_pending(rtc.custom));
    assert(bmc_sleep_key_elapsed_ms() == 300 && bmc_recovery_boot_attempts() == 0);
    now_ms = 2700;
    assert(bmc_sleep_key_elapsed_ms() == 2500);
    now_ms = 3200;
    assert(bmc_sleep_key_elapsed_ms() == 0);
    now_ms = 500;
    bmc_sleep_retain_key(rtc.custom, 700);
    assert(bmc_sleep_key_elapsed_ms() == 0);
    assert(!held[18] && !held[19] && !held[21]);
    bmc_sleep_confirm_key_boot(false);
    assert(!bmc_sleep_key_pending(rtc.custom) && bmc_recovery_d1s_attempts() == 1 &&
           bmc_recovery_boot_attempts() == 0);
    fresh();
    levels[0] = 0;
    assert(bmc_sleep_boot());
    assert(bmc_sleep_key_pending(rtc.custom) && bmc_recovery_boot_attempts() == 0);
    assert(!held[18] && !held[19]);
    fresh();
    rtc.custom[2] ^= 1;
    bmc_sleep_boot();
    assert(!charge_calls && !bmc_sleep_retained(rtc.custom) && !deep_hold);
    fresh();
    bmc_sleep_poll();
    assert(!stop_calls && !charge_calls);
    ready = true;
    expect_sleep(bmc_sleep_poll);
    assert(stop_calls == 2);
    fresh();
    ready = true;
    levels[0] = 0;
    expect_sleep(bmc_sleep_poll);
    fresh();
    ready = true;
    wifi_error = ESP_FAIL;
    retry_exit_ms = 2000;
    int event = setjmp(jump);
    if (!event) { bmc_sleep_poll(); assert(!"expected retry"); }
    assert(event == 2 && retries == 1 && !charge_calls);
    levels[0] = 0;
    event = setjmp(jump);
    if (!event) { bmc_sleep_poll(); assert(!"expected user-requested boot"); }
    assert(event == 4 && bmc_sleep_key_pending(rtc.custom));
    fresh();
    ready = true;
    ble_error = ESP_ERR_NOT_FINISHED;
    bmc_sleep_poll();
    assert(!charge_calls && !retries);
    fresh();
    charge_error = ESP_FAIL;
    retry_exit_ms = 2000;
    event = setjmp(jump);
    if (!event) { bmc_sleep_boot(); assert(!"expected retry"); }
    assert(event == 2 && !wake_mask && levels[18] && levels[19]);
    fresh();
    pins = 1;
    levels[0] = 0;
    bmc_sleep_retain_key(rtc.custom, 0);
    rtc.custom[0] = bmc_recovery_encode(3);
    event = setjmp(jump);
    if (!event) { bmc_sleep_boot(); assert(!"expected rescue"); }
    assert(event == 3);
    fresh();
    rtc.custom[3] = 0;
    bmc_sleep_boot();
    ready = true;
    bmc_sleep_poll();
    assert(!stop_calls && !charge_calls && !strcmp(phase, "bootloader_required"));

    /* StreetPass 24h pocket mode tests */
    fresh();
    pass_configured = true;
    ready = true;
    expect_sleep(bmc_sleep_poll);
    assert(timer_us == 28000000ULL && pulse_calls == 0);

    /* Timer wake runs BLE pulse with rails off and re-arms timer */
    cause = 1u << ESP_SLEEP_WAKEUP_TIMER;
    now_ms = 28000;
    expect_sleep(wake);
    assert(pulse_calls == 1 && timer_us == 28000000ULL && pass_pocket_ms == 28260);

    /* Low battery (<15%) disables pocket timer wakeup */
    fake_soc = 12;
    now_ms += 28000;
    expect_sleep(wake);
    assert(pulse_calls == 1 && timer_us == 0);

    /* Power button pressed mid-pulse immediately transitions into D1s key boot */
    fresh();
    pass_configured = true;
    cause = 1u << ESP_SLEEP_WAKEUP_TIMER;
    press_key_during_pulse = true;
    assert(bmc_sleep_boot());
    assert(pulse_calls == 1 && bmc_sleep_key_pending(rtc.custom) && !held[18] && !held[19]);

    puts("sleep host: charging/key/combined wake, holds, IRQ fallback, retry, RTC, pocket BLE and rescue PASS");
}
