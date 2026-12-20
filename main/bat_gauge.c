#include "bat_gauge.h"

#include "bat_adc.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"

typedef struct {
    uint16_t light_mv, heavy_mv;
    uint8_t pct;
} soc_point_t;

/* P0.1 levels 3 and 9, aligned by remaining mAh to 3.00 V. Keep the
 * original low end so load compensation cannot delay the 5% warning. */
static const soc_point_t discharge_curve[] = {
    {4200, 4200, 100}, {4123, 4114, 99}, {4048, 4029, 95}, {3978, 3961, 90},
    {3863, 3837, 80},  {3767, 3738, 70}, {3690, 3656, 60}, {3626, 3600, 50},
    {3598, 3559, 40},  {3578, 3546, 35}, {3562, 3531, 30}, {3548, 3516, 25},
    {3521, 3487, 20},  {3484, 3460, 15}, {3433, 3415, 10}, {3405, 3405, 8},
    {3368, 3368, 5},   {3324, 3324, 3},  {3272, 3272, 2},  {3179, 3179, 1},
    {3000, 3000, 0},
};

/* Minutes to DONE on R0.5, backlight 9, input limit 1 A. Entries below
 * 3.70 V extend the voltage coordinate for cold starts and slope tracking;
 * they cannot supply an absolute time prediction. */
static const struct { uint16_t mv, minutes; } charge_reference[] = {
    {3000, 210}, {3400, 204}, {3500, 198}, {3550, 192}, {3650, 180},
    {3700, 175}, {3750, 153}, {3800, 131}, {3850, 110}, {3900, 96},
    {3950, 85}, {4000, 74}, {4050, 63}, {4100, 54}, {4150, 44},
    {4180, 39}, {4200, 36},
};

#define CURVE_SIZE(curve) (sizeof(curve) / sizeof((curve)[0]))
#define FILTER_SCALE 8
#define LIGHT_PWM 16
#define HEAVY_PWM 255
#define MID_PWM ((LIGHT_PWM + HEAVY_PWM) / 2)
#define DISCHARGE_CONFIRM_S 20
#define CAPACITY_MAH 1509
#define CAPACITY_MAS (CAPACITY_MAH * 3600)
#define CORRECTION_MS 60000
#define MAX_GAP_MS 10000
#define TAPER_S  (36 * 60)
#define TAPER_START_PERMILLE 920
#define RATE_WINDOW_S  (15 * 60)

static const char *TAG = "bat_gauge";

static int s_filt_scaled, s_pwm_scaled;
static int s_soc = -1;
static bool s_inited;
static enum { FLOW_UNKNOWN, FLOW_BATTERY, FLOW_INPUT } flow;
static int64_t last_ms;
static int charge_ceiling_mas;
static struct {
    int step;
    int64_t since_s;
    int64_t no_rise_until_ms;
    int remaining_mas;
    int current_ma;
    int correction_scaled;
    bool provisional;
} discharge;
static struct {
    unsigned input_ma;
    int64_t last_s, window_s, taper_s;
    int window_ref, rate_permille;
    bool saw_bulk;
} charge;

static void reset_charge(void)
{
    charge.input_ma = 0;
    charge.rate_permille = 0;
    charge.taper_s = -1;
    charge.saw_bulk = false;
}

static int reference_seconds(uint32_t mv)
{
    if (mv <= charge_reference[0].mv) return charge_reference[0].minutes * 60;
    for (size_t i = 1; i < CURVE_SIZE(charge_reference); ++i) {
        int high = charge_reference[i].mv;
        if (mv <= (unsigned)high) {
            int low = charge_reference[i - 1].mv;
            int span_s = 60 * (charge_reference[i - 1].minutes - charge_reference[i].minutes);
            return 60 * charge_reference[i].minutes + (high - (int)mv) * span_s / (high - low);
        }
    }
    return TAPER_S;
}

static int charging_target(bat_gauge_snapshot_t *snap, int64_t now_s)
{
    uint32_t mv = snap->vbat_filt_mv;
    unsigned limit = snap->chg.input_limit_ma;
    int ref = reference_seconds(mv);
    /* 480 mA nominal bulk current and 1,509 mAh usable capacity. There
     * is no measured charge current; this is a display estimate. */
    int target = TAPER_START_PERMILLE - (ref - TAPER_S) * 480 * 100 / (360 * CAPACITY_MAH);
    if (target < 0) target = 0;
    if (!snap->chg.power_good || snap->chg.chg != BQ25601_CHG_FAST ||
        snap->chg.therm_regulation || snap->chg.vsys_min_hit || !limit) {
        reset_charge();
        return target;
    }

    if (charge.input_ma != limit || now_s - charge.last_s > 10) {
        reset_charge();
        charge.input_ma = limit;
        charge.window_s = now_s;
        charge.window_ref = ref;
    }
    charge.last_s = now_s;
    if (mv < 4190) {
        charge.saw_bulk = true;
        charge.taper_s = -1;
    }
    if (mv >= 4200 && charge.taper_s < 0) charge.taper_s = now_s;
    if (charge.taper_s >= 0) {
        int64_t elapsed = now_s - charge.taper_s;
        if (elapsed >= TAPER_S) return 990;
        if (charge.saw_bulk) snap->time_to_full_s = TAPER_S - (int)elapsed;
        return TAPER_START_PERMILLE + 70 * (int)elapsed / TAPER_S;
    }

    int64_t window = now_s - charge.window_s;
    if (window >= RATE_WINDOW_S) {
        int delta = charge.window_ref - ref;
        charge.rate_permille = delta >= 30 ? (int)(1000 * delta / window) : 0;
        charge.window_ref = ref;
        charge.window_s = now_s;
    }
    if (limit == 1000 && mv >= 3700) {
        snap->time_to_full_s = ref;
    } else if (charge.rate_permille >= 50 && charge.rate_permille <= 2000) {
        snap->time_to_full_s = (ref - TAPER_S) * 1000 / charge.rate_permille + TAPER_S;
    }
    return target;
}

static int filter_sample(int *scaled, int sample)
{
    if (!*scaled) *scaled = sample * FILTER_SCALE;
    else *scaled += sample - (*scaled + FILTER_SCALE / 2) / FILTER_SCALE;
    return (*scaled + FILTER_SCALE / 2) / FILTER_SCALE;
}

static int discharge_permille(int mv, int pwm)
{
    const int span = HEAVY_PWM - LIGHT_PWM;
    int high = discharge_curve[0].light_mv;
    if (mv >= high) return 1000;
    for (size_t i = 1; i < CURVE_SIZE(discharge_curve); ++i) {
        const soc_point_t *point = &discharge_curve[i];
        int drop = (point->light_mv - point->heavy_mv) * (pwm - LIGHT_PWM);
        int low = point->light_mv - (drop + span / 2) / span;
        if (mv >= low) {
            int step = discharge_curve[i - 1].pct - point->pct;
            return 10 * point->pct + (mv - low) * step * 10 / (high - low);
        }
        high = low;
    }
    return 0;
}

static int settle_soc(int prev, int permille)
{
    if (prev < 0) {
        return (permille + 5) / 10;
    }
    /* Sub-percent hysteresis still allows convergence to either endpoint. */
    if (permille >= 10 * prev + 8) {
        return prev + 1;
    }
    if (permille <= 10 * prev - 8) {
        return prev - 1;
    }
    return prev;
}

static int settle_discharge(int target, int64_t now_s)
{
    int next = settle_soc(s_soc, target);
    int step = next - s_soc;
    /* PWM and ADC are sampled by independent clocks. A single mismatched
     * pair must not move the icon across a percentage boundary. */
    if (s_soc < 0 || target <= 80 || !step) {
        discharge.step = 0;
        return next;
    }
    if (step != discharge.step) {
        discharge.step = step;
        discharge.since_s = now_s;
    }
    if (now_s - discharge.since_s < DISCHARGE_CONFIRM_S) return s_soc;
    discharge.since_s = now_s;
    return next;
}

static int expected_drop(int pct)
{
    for (size_t i = 1; i < CURVE_SIZE(discharge_curve); ++i) {
        const soc_point_t hi = discharge_curve[i - 1], lo = discharge_curve[i];
        if (pct >= lo.pct) {
            int a = hi.light_mv - hi.heavy_mv, b = lo.light_mv - lo.heavy_mv;
            return b + (a - b) * (pct - lo.pct) / (hi.pct - lo.pct);
        }
    }
    return 0;
}

static void pause_discharge(void)
{
    bat_load_interrupt();
    discharge.current_ma = 0;
    discharge.correction_scaled = 0;
    s_pwm_scaled = 0;
}

static int discharge_soc(bat_gauge_snapshot_t *snap, int pwm, int64_t now_ms, int dt_ms)
{
    int mv = snap->vbat_filt_mv;
    int reference_pct = s_soc >= 0 ? s_soc : discharge_permille(mv, MID_PWM) / 10;
    bat_load_estimate_t load = bat_load_sample(snap->vbat_mv, pwm, snap->load_flags,
                                               expected_drop(reference_pct));
    if (!load.current_ma) {
        pause_discharge();
        int target = discharge_permille(mv, MID_PWM);
        if (now_ms < discharge.no_rise_until_ms && s_soc >= 0 && target > 10 * s_soc)
            target = 10 * s_soc;
        return settle_discharge(target, now_ms / 1000);
    }
    if (pwm < LIGHT_PWM) pwm = LIGHT_PWM;
    pwm = filter_sample(&s_pwm_scaled, pwm);
    /* Use the same lag as the voltage filter, including when a load ends. */
    discharge.correction_scaled += load.correction_mv - discharge.correction_scaled / FILTER_SCALE;
    int correction = discharge.correction_scaled / FILTER_SCALE;
    if (mv <= 3405) correction = 0;
    else if (mv < 3485) correction = correction * (mv - 3405) / 80;
    snap->estimated_ma = load.current_ma;
    snap->correction_mv = correction;
    int target = discharge_permille(mv + correction, pwm);
    bool first = discharge.provisional;
    if (first) {
        /* Before Linux reports its first PWM, the board may be nearly unloaded. */
        target = discharge_permille(snap->vbat_mv + correction, pwm);
        discharge.provisional = false;
        discharge.step = 0;
    }
    int observed = (int)((int64_t)target * CAPACITY_MAS / 1000);
    if (first || target <= 80 || s_soc < 0 || !discharge.current_ma) {
        discharge.remaining_mas = observed;
    } else {
        /* Integrate the previous interval's estimated load, then converge
         * slowly to the voltage curve to bound long-term model error. */
        int predicted = discharge.remaining_mas - discharge.current_ma * dt_ms / 1000;
        if (predicted < 0) predicted = 0;
        discharge.remaining_mas = predicted +
            (int)((int64_t)(observed - predicted) * dt_ms / (CORRECTION_MS + dt_ms));
    }
    discharge.current_ma = load.current_ma;
    if (s_soc >= 0 && now_ms < discharge.no_rise_until_ms) {
        int ceiling = s_soc * CAPACITY_MAS / 100;
        if (discharge.remaining_mas > ceiling) discharge.remaining_mas = ceiling;
    }
    snap->time_to_empty_s = discharge.remaining_mas / load.current_ma;
    int estimate = (int)(((int64_t)discharge.remaining_mas * 1000 + CAPACITY_MAS / 2) / CAPACITY_MAS);
    if (first) return settle_soc(-1, estimate);
    /* The integrator already suppresses sub-percent noise. Retain the
     * time guard without applying an additional rounding dead band. */
    if (estimate >= 85) estimate = ((estimate + 5) / 10) * 10;
    return settle_discharge(estimate, now_ms / 1000);
}

static void reset_estimate(void)
{
    s_filt_scaled = 0;
    pause_discharge();
    s_soc = -1;
    flow = FLOW_UNKNOWN;
    last_ms = -1;
    charge_ceiling_mas = CAPACITY_MAS;
    discharge.no_rise_until_ms = 0;
    discharge.step = 0;
    discharge.provisional = true;
}

esp_err_t bat_gauge_init(void)
{
    ESP_RETURN_ON_ERROR(bat_adc_init(), TAG, "adc");

    bat_load_init();
    reset_estimate();
    reset_charge();
    s_inited = true;
    return ESP_OK;
}

esp_err_t bat_gauge_update(bat_gauge_snapshot_t *out, int backlight_pwm, unsigned load_flags)
{
    if (!out || !s_inited) {
        return ESP_ERR_INVALID_STATE;
    }

    bat_gauge_snapshot_t snap = {.time_to_full_s = -1, .time_to_empty_s = -1, .load_flags = load_flags};
    esp_err_t adc_err = bat_adc_read_mv(&snap.vbat_mv);
    esp_err_t bq_err = bq25601_read_status(&snap.chg);

    if (adc_err != ESP_OK || snap.vbat_mv < 1800 || snap.vbat_mv > 4700) {
        reset_charge();
        pause_discharge();
        last_ms = -1;
        discharge.step = 0;
        if (adc_err == ESP_OK) reset_estimate();
        *out = snap;
        return adc_err == ESP_OK ? ESP_ERR_INVALID_RESPONSE : adc_err;
    }

    if (bq_err == ESP_OK) {
        if (snap.chg.fault) {
            snap.power = BAT_POWER_FAULT;
        } else if (snap.chg.chg == BQ25601_CHG_DONE && snap.chg.power_good) {
            snap.power = BAT_POWER_FULL;
        } else if (snap.chg.chg == BQ25601_CHG_PRECHARGE || snap.chg.chg == BQ25601_CHG_FAST) {
            snap.power = BAT_POWER_CHARGING;
        } else {
            snap.power = BAT_POWER_BATTERY;
        }
    } else {
        snap.power = BAT_POWER_BATTERY;
        ESP_LOGW(TAG, "bq status failed: %s", esp_err_to_name(bq_err));
    }

    bool discharging = bq_err == ESP_OK && snap.power == BAT_POWER_BATTERY &&
                       !snap.chg.power_good && snap.chg.vbus == BQ25601_VBUS_NONE;
    int64_t now_ms = esp_timer_get_time() / 1000;
    int64_t elapsed = now_ms - last_ms;
    bool gap = last_ms < 0 || elapsed < 0 || elapsed > MAX_GAP_MS;
    last_ms = now_ms;
    if (gap) {
        pause_discharge();
        discharge.step = 0;
        s_filt_scaled = 0;
    }
    int dt_ms = gap ? 0 : (int)elapsed;
    if (bq_err == ESP_OK && snap.power != BAT_POWER_FAULT) {
        bool input = snap.chg.power_good || snap.power == BAT_POWER_CHARGING;
        if (discharging && flow == FLOW_INPUT) {
            discharge.no_rise_until_ms = now_ms + 60000;
            s_filt_scaled = 0;
        } else if (input && flow == FLOW_BATTERY && s_soc >= 0) {
            /* Charger voltage rises much faster than actual stored charge. */
            charge_ceiling_mas = s_soc * CAPACITY_MAS / 100;
            s_filt_scaled = 0;
        }
        if (discharging) flow = FLOW_BATTERY;
        else if (input) flow = FLOW_INPUT;
    }
    snap.vbat_filt_mv = filter_sample(&s_filt_scaled, snap.vbat_mv);
    if (!discharging) {
        pause_discharge();
        discharge.step = 0;
        discharge.provisional = false;
    }

    if (snap.power != BAT_POWER_CHARGING) reset_charge();
    if (snap.power == BAT_POWER_FULL) {
        s_soc = 100;
        charge_ceiling_mas = CAPACITY_MAS;
        snap.time_to_full_s = 0;
    } else if (snap.power == BAT_POWER_CHARGING) {
        int target = charging_target(&snap, now_ms / 1000);
        int ma = snap.chg.chg == BQ25601_CHG_PRECHARGE ? 120 : 480;
        if (snap.chg.power_good && charge_ceiling_mas < CAPACITY_MAS)
            charge_ceiling_mas += ma * dt_ms / 1000;
        int ceiling = (int)((int64_t)charge_ceiling_mas * 1000 / CAPACITY_MAS);
        if (target > ceiling) target = ceiling;
        int next = settle_soc(s_soc, target);
        if (next > s_soc) {
            s_soc = next;
        }
        if (s_soc == 100) s_soc = 99;
    } else if (discharging) {
        s_soc = discharge_soc(&snap, backlight_pwm, now_ms, dt_ms);
    } else if (snap.chg.power_good && bq_err == ESP_OK && snap.power != BAT_POWER_FAULT && s_soc >= 0) {
        /* Input present with charging paused has no discharge voltage reference. */
        charge_ceiling_mas = s_soc * CAPACITY_MAS / 100;
    } else {
        int target = discharge_permille(snap.vbat_filt_mv, MID_PWM);
        int next = settle_soc(s_soc, target);
        if (bq_err != ESP_OK || snap.power == BAT_POWER_FAULT) {
            if (s_soc >= 0 && next > s_soc) next = s_soc;
            if (next == 100) next = 99;
        }
        s_soc = next;
    }

    snap.soc_pct = s_soc;
    snap.valid = true;
    *out = snap;
    return ESP_OK;
}

const char *bat_power_str(bat_power_t p)
{
    switch (p) {
    case BAT_POWER_BATTERY:  return "batt";
    case BAT_POWER_CHARGING: return "chg";
    case BAT_POWER_FULL:     return "full";
    case BAT_POWER_FAULT:    return "fault";
    default:                 return "?";
    }
}
