#include "bat_gauge.h"
#include "bat_adc.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static uint32_t voltage_mv;
static bq25601_status_t charger;
static esp_err_t adc_error, charger_error;
static int64_t now_us;
int64_t esp_timer_get_time(void) { return now_us; }

esp_err_t bat_adc_init(void) { return ESP_OK; }

esp_err_t bat_adc_read_mv(uint32_t *out)
{
    *out = voltage_mv;
    return adc_error;
}

esp_err_t bq25601_read_status(bq25601_status_t *out)
{
    *out = charger;
    return charger_error;
}

static bat_gauge_snapshot_t sample_load(unsigned mv, int pwm, unsigned flags)
{
    voltage_mv = mv;
    now_us += 2000000;
    bat_gauge_snapshot_t s;
    esp_err_t expected = mv < 1800 || mv > 4700 ? ESP_ERR_INVALID_RESPONSE : ESP_OK;
    assert(bat_gauge_update(&s, pwm, flags) == expected);
    return s;
}

static bat_gauge_snapshot_t sample_pwm(unsigned mv, int pwm)
{
    return sample_load(mv, pwm, 0);
}

static bat_gauge_snapshot_t sample(unsigned mv)
{
    return sample_pwm(mv, -1);
}

static void test_runtime(void)
{
    const int pwm[] = {4, 16, 64, 255};
    const int ma[] = {149, 165, 180, 340};
    for (unsigned i = 0; i < 4; ++i) {
        assert(bat_gauge_init() == ESP_OK);
        bat_gauge_snapshot_t s = sample_pwm(4200, pwm[i]);
        assert(s.soc_pct == 100 && s.estimated_ma == ma[i]);
        assert(s.time_to_empty_s == 1509 * 3600 / ma[i] && s.time_to_full_s == -1);
        int full = s.time_to_empty_s;
        now_us += 6000000;
        s = sample_pwm(4200, pwm[i]);
        assert(full - s.time_to_empty_s >= 6 && full - s.time_to_empty_s <= 8);
        now_us += 1800000000;
        assert(sample_pwm(4200, pwm[i]).time_to_empty_s == full);
    }
    assert(sample_load(3656, 255, BAT_LOAD_APP_OFF).time_to_empty_s == -1);
    assert(sample(3656).time_to_empty_s == -1);
    assert(sample_pwm(3656, 256).time_to_empty_s == -1);
    assert(bat_gauge_init() == ESP_OK);
    bat_gauge_snapshot_t s = sample_pwm(3656, 255);
    assert(s.soc_pct == 60 && s.time_to_empty_s == 9586);
    assert(bat_gauge_init() == ESP_OK);
    assert(sample_pwm(3000, 255).time_to_empty_s == 0);
}

static void test_power_edges(void)
{
    assert(bat_gauge_init() == ESP_OK);
    assert(sample_pwm(3559, 255).soc_pct == 40);
    charger.power_good = true;
    charger.chg = BQ25601_CHG_FAST;
    charger.input_limit_ma = 1000;
    for (int i = 0; i < 45; ++i) {
        bat_gauge_snapshot_t s = sample_pwm(3880, 255);
        assert(s.soc_pct == 40 && s.time_to_empty_s == -1 && s.time_to_full_s > 0);
    }
    charger = (bq25601_status_t){0};
    for (int i = 0; i < 100; ++i) assert(sample_pwm(3559, 255).soc_pct == 40);

    assert(bat_gauge_init() == ESP_OK);
    charger.power_good = true;
    charger.chg = BQ25601_CHG_FAST;
    charger.input_limit_ma = 1000;
    assert(sample_pwm(3900, 255).soc_pct == 60);
    charger = (bq25601_status_t){0};
    for (int i = 0; i < 60; ++i) {
        bat_gauge_snapshot_t s = sample_pwm(3656, 255);
        assert(s.vbat_filt_mv == 3656 && s.soc_pct == 60 && s.time_to_full_s == -1);
    }
    charger.power_good = true;
    assert(sample_pwm(4100, 255).soc_pct == 60);
    charger = (bq25601_status_t){0};
    for (int i = 0; i < 30; ++i) assert(sample_pwm(3800, 255).soc_pct == 60);
    charger.chg = BQ25601_CHG_FAST;
    charger.power_good = true;
    assert(sample_pwm(4100, 255).soc_pct == 60);
    charger = (bq25601_status_t){0};
    assert(sample_pwm(3300, 255).soc_pct < 60);
}

static bat_load_estimate_t plateau(int mv, int pwm, unsigned flags)
{
    bat_load_estimate_t estimate;
    for (int i = 0; i < 10; ++i) estimate = bat_load_sample(mv, pwm, flags, 39);
    return estimate;
}

static void test_learning(void)
{
    bat_load_init();
    for (int i = 0; i < 6; ++i) {
        assert(plateau(3598, 16, 0).correction_mv == 0);
        bat_load_estimate_t heavy = plateau(3547, 255, 0);
        assert(heavy.correction_mv > 0 && heavy.correction_mv <= 15);
        if (i == 5) assert(heavy.correction_mv >= 10);
    }
    bat_load_init();
    plateau(3598, 16, 0);
    assert(plateau(3571, 255, 0).correction_mv < 0);
    bat_load_init();
    plateau(3598, 16, 0);
    assert(plateau(3500, 255, 0).correction_mv == 0);
    assert(plateau(3598, 16, BAT_LOAD_AP).current_ma == 165);
    bat_load_interrupt();
    assert(plateau(3547, 255, BAT_LOAD_AP).correction_mv == 0);
    for (int i = 0; i < 10; ++i) bat_load_sample(i % 2 ? 3570 : 3600, 16, BAT_LOAD_AP, 39);
    assert(plateau(3559, 255, BAT_LOAD_AP).correction_mv == 0);

    const unsigned modes[] = {BAT_LOAD_STA, BAT_LOAD_AP, BAT_LOAD_BLE, BAT_LOAD_SCAN,
                              BAT_LOAD_AP | BAT_LOAD_STREAM, BAT_LOAD_STA | BAT_LOAD_FILE};
    for (unsigned i = 0; i < sizeof(modes) / sizeof(modes[0]); ++i) {
        bat_load_init();
        plateau(3598, 16, 0);
        bat_load_estimate_t busy = plateau(3578, 16, modes[i]);
        assert(busy.current_ma > 240 && busy.current_ma < 270);
        assert(busy.correction_mv == 20);
        assert(plateau(3598, 16, 0).current_ma == 165);
    }
    bat_load_init();
    plateau(3598, 16, 0);
    int wifi = plateau(3578, 16, BAT_LOAD_AP).current_ma;
    assert(bat_load_sample(3563, 16, BAT_LOAD_AP | BAT_LOAD_STREAM, 39).current_ma == wifi);
    assert(plateau(3563, 16, BAT_LOAD_AP | BAT_LOAD_STREAM).current_ma > wifi);
    assert(plateau(3450, 16, BAT_LOAD_APP_OFF).current_ma == 0);
    assert(plateau(3578, 16, BAT_LOAD_AP).current_ma == wifi);
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "runtime") == 0) { test_runtime(); return 0; }
    if (argc == 2 && strcmp(argv[1], "edges") == 0) { test_power_edges(); return 0; }
    if (argc == 2 && strcmp(argv[1], "learning") == 0) { test_learning(); return 0; }
    if (argc == 2 && strcmp(argv[1], "discharge-replay") == 0) {
        unsigned mv;
        int pwm;
        assert(bat_gauge_init() == ESP_OK);
        while (scanf("%u %d", &mv, &pwm) == 2) {
            bat_gauge_snapshot_t s = sample_pwm(mv, pwm);
            printf("%d %u\n", s.soc_pct, (unsigned)s.vbat_filt_mv);
        }
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "charge-replay") == 0) {
        unsigned seconds, mv, limit, done;
        assert(bat_gauge_init() == ESP_OK);
        charger.power_good = true;
        while (scanf("%u %u %u %u", &seconds, &mv, &limit, &done) == 4) {
            now_us = (int64_t)seconds * 1000000 - 2000000;
            charger.input_limit_ma = limit;
            charger.chg = done ? BQ25601_CHG_DONE : BQ25601_CHG_FAST;
            bat_gauge_snapshot_t s = sample(mv);
            printf("%d %d\n", s.soc_pct, s.time_to_full_s);
        }
        return 0;
    }
    if (argc > 1) {
        unsigned mv;
        if (scanf("%u", &mv) != 1) return 1;
        voltage_mv = mv;
        assert(bat_gauge_init() == ESP_OK);
        do {
            printf("%d\n", sample(mv).soc_pct);
        } while (scanf("%u", &mv) == 1);
        return 0;
    }

    assert(bat_gauge_init() == ESP_OK);
    assert(!sample(0).valid);
    assert(!sample(1700).valid && !sample(4701).valid);
    assert(sample(3613).soc_pct == 50);
    for (int i = 0; i < 240; ++i) sample(3000);
    assert(sample(3000).soc_pct == 0);
    for (int i = 0; i < 240; ++i) sample(3504);
    assert(sample(3504).soc_pct == 20);
    assert(sample(3504).vbat_filt_mv == 3504);

    adc_error = ESP_FAIL;
    bat_gauge_snapshot_t s;
    assert(bat_gauge_update(&s, -1, 0) == ESP_FAIL && !s.valid);
    adc_error = ESP_OK;
    assert(!sample(5000).valid);
    assert(sample(3970).soc_pct == 90);
    charger.power_good = true;
    charger.input_limit_ma = 1000;
    charger.chg = BQ25601_CHG_FAST;
    assert(sample(4000).soc_pct == 90);
    assert(sample(4000).time_to_full_s > 0);
    for (int i = 0; i < 1200; ++i) {
        s = sample(4217);
        assert(s.soc_pct < 100);
    }
    assert(s.soc_pct == 99 && s.time_to_full_s == -1);
    charger.chg = BQ25601_CHG_DONE;
    charger.fault = 1;
    s = sample(4150);
    assert(s.power == BAT_POWER_FAULT && s.soc_pct < 100 && s.time_to_full_s == -1);
    charger.fault = 0;
    s = sample(4200);
    assert(s.soc_pct == 100 && s.time_to_full_s == 0);
    charger.chg = BQ25601_CHG_FAST;
    assert(sample(4200).soc_pct == 99);
    charger_error = ESP_FAIL;
    for (int i = 0; i < 240; ++i) sample(3368);
    assert(sample(3368).soc_pct == 5);
    charger_error = ESP_OK;
    charger.input_limit_ma = 500;
    assert(bat_gauge_init() == ESP_OK);
    assert(sample(3550).time_to_full_s == -1);
    for (int i = 0; i < 460; ++i) s = sample(3550 + i / 23);
    assert(s.time_to_full_s > 0);
    for (int i = 0; i < 920; ++i) s = sample(3570);
    assert(s.time_to_full_s == -1);
    charger.therm_regulation = true;
    assert(sample(4100).time_to_full_s == -1);
    charger.therm_regulation = false;
    assert(bat_gauge_init() == ESP_OK);
    assert(sample(4217).time_to_full_s == -1);
    charger.chg = BQ25601_CHG_NOT_CHARGING;
    assert(sample(4100).time_to_full_s == -1);
    assert(bat_gauge_init() == ESP_OK);
    assert(sample_pwm(3613, 255).soc_pct == 50);
    charger.power_good = false;
    charger.vbus = BQ25601_VBUS_USB_OTG;
    assert(bat_gauge_init() == ESP_OK);
    assert(sample_pwm(3613, 16).soc_pct == 50);
    charger.vbus = BQ25601_VBUS_NONE;
    charger.fault = 1;
    assert(bat_gauge_init() == ESP_OK);
    assert(sample_pwm(3613, 255).soc_pct == 50);
    charger.fault = 0;
    assert(bat_gauge_init() == ESP_OK);
    assert(sample_pwm(3613, 256).soc_pct == 50);
    return 0;
}
