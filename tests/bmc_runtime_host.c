#include "bmc_runtime_stub.h"
#include "../main/bmc_files.c"
#include "../main/bmc_lifecycle.c"
#define EPASS_TOUCH_PAYLOAD 1
const uint8_t _binary_fr4_start[2000] = {[0]=0x42,[1952]=0x21,[1999]=0x75};
__asm__(".global _binary_fr4_end\n.set _binary_fr4_end, _binary_fr4_start + 2000");
#include "../main/bmc_runtime.c"

bool bmc_mainsys_enabled(void) { return mainsys; }
static bool mock_ap, mock_sta, mock_ble;
static bool mock_scan;
bool bmc_link_ap_active(void) { return mock_ap; }
bool bmc_link_active(void) { return mock_ap || mock_sta; }
bool ble_debug_connected(void) { return mock_ble; }
bool bmc_pass_scan_active(void) { return mock_scan; }
esp_err_t bmc_link_network_command(const char *cmd, char *response, size_t capacity)
{
    if (strcmp(cmd, "net-info")) return ESP_ERR_INVALID_ARG;
    snprintf(response, capacity, "wifi 0 0 0 - - - -");
    return ESP_OK;
}
static bool boot_performance;
static bool fail_release;
esp_err_t bmc_pm_boot(bool active)
{
    if (!active && fail_release) return 77;
    boot_performance = active;
    return ESP_OK;
}
static unsigned ready_marks, awake_notes;
void bmc_recovery_mark_app_ready(void) { ready_marks++; }
static unsigned hardware_baud = 115200;
static esp_err_t baud_error;
static bool uart_reset_during_change, in_fel;
esp_err_t bmc_debug_set_uart_baud(unsigned baud)
{
    if (baud_error) return baud_error;
    if (uart_reset_during_change) {
        uart_reset_during_change = false;
        bmc_runtime_boot_seen();
    }
    hardware_baud = baud;
    return ESP_OK;
}
void bmc_debug_uart_brom_reset(void) { hardware_baud = 115200; }
void bmc_debug_uart_boot_finished(void) {}
static bool fake_in_rescue;
static unsigned rescue_key_confirmations;
bool bmc_debug_in_rescue(void) { return fake_in_rescue; }
void bmc_debug_exit_rescue(void) { fake_in_rescue = false; }
void bmc_debug_note_rescue_key(void) { ++rescue_key_confirmations; }
bool bmc_debug_rescue_idle_eligible(void) { return true; }
bool spl_nand_is_fel(void) { return in_fel; }
static unsigned rescue_requests;
void bmc_recovery_request_rescue(void) { rescue_requests++; }
unsigned bmc_recovery_boot_attempts(void) { return 0; }
static unsigned confirmed_boots;
static uint64_t fake_key_age_ms;
static unsigned charge_boots, charge_handoffs;
static unsigned boot_watches;
void bmc_debug_watch_boot(void) { ++boot_watches; }
void BmcDebugChargeHandoff(void) { ++charge_handoffs; }
static bool growing;
bool BmcDebugDataGrowth(bool active) { growing = active; return true; }
static esp_err_t charge_error;
static bool external_power, previous_power, maintenance;
bool BmcDebugChargeAllowed(void) { return !maintenance && !ota_active && !fake_in_rescue; }
void BmcSleepRecordPowerOff(void) { previous_power = external_power; }
bool BmcSleepChargeRequested(bool key)
{
    bool inserted = external_power && !previous_power;
    previous_power = external_power;
    return inserted || (key && external_power);
}
esp_err_t SplNandBootCharge(void)
{
    assert(mainsys && !fake_core);
    ++charge_boots;
    bmc_runtime_reset();
    return charge_error;
}
void bmc_sleep_mark_off(bool wait_release) { (void)wait_release; }
void bmc_sleep_mark_awake(void)
{
    if (lifecycle.state != BMC_APP_OFF && lifecycle.released) ++confirmed_boots;
}
void bmc_sleep_start_key_boot(void) {}
uint64_t bmc_sleep_key_elapsed_ms(void) { return fake_key_age_ms; }
esp_err_t bmc_mainsys_prepare_off(void) { return stop_error; }
esp_err_t bmc_mainsys_force_off(void)
{
    cuts++;
    mainsys = false;
    return ESP_OK;
}
esp_err_t bmc_mainsys_set(bool enabled)
{
    if (!enabled && stop_error) return stop_error;
    if (!enabled) cuts++;
    mainsys = enabled;
    return ESP_OK;
}
esp_err_t spl_nand_hold(void)
{
    holds++;
    if (!hold_error) bmc_runtime_reset();
    return hold_error;
}
esp_err_t spl_nand_boot(bool fel)
{
    assert(!fel);
    assert(uart_routed && spi_routed);
    boots++;
    bmc_runtime_reset();
    return ESP_OK;
}
bool app_ota_pending(void) { return ota_active; }
void app_ota_normal_boot(void) {}
static uint32_t fake_pass_unread;
void bmc_pass_note_app_awake(void) { ++awake_notes; }
uint32_t bmc_pass_unread_count(void) { return fake_pass_unread; }

static uint32_t sequence;
static uint32_t frame[513], zero[513], response[513];

static void advance(unsigned milliseconds)
{
    fake_us += (int64_t)milliseconds * 1000;
    bmc_runtime_poll();
}
static void fresh(void)
{
    fake_key = 1;
    fake_bridge_ready = false;
    fake_core = 0;
    mainsys = true;
    ota_active = false;
    stop_error = hold_error = 0;
    cuts = holds = boots = 0;
    charge_boots = 0;
    charge_error = ESP_OK;
    external_power = previous_power = maintenance = false;
    rescue_requests = confirmed_boots = 0;
    fake_us += 100000;
    assert(bmc_runtime_init() == ESP_OK);
    advance(50);
}
static void sign_frame(void)
{
    frame[512] = esp_rom_crc32_le(0, (const uint8_t *)frame, 2048);
}
static void make_frame(unsigned op, uint32_t epoch)
{
    memset(frame, 0, sizeof(frame));
    frame[0] = 0x31434d42;
    frame[1] = 1;
    frame[2] = ++sequence;
    frame[3] = op;
    frame[4] = epoch;
    sign_frame();
}
static void send_frame(void)
{
    bmc_runtime_spi_done((const uint8_t *)frame, sizeof(frame) * 8);
    advance(20);
}
static void transact(unsigned op, uint32_t epoch)
{
    make_frame(op, epoch);
    send_frame();
    const uint8_t *reply = bmc_runtime_spi_done((const uint8_t *)zero, sizeof(zero) * 8);
    assert(reply);
    memcpy(response, reply, sizeof(response));
    assert(response[0] == 0x31434d42 && response[1] == 1);
    assert(response[2] == sequence && response[3] == (op | 0x80000000u));
    assert(response[512] == esp_rom_crc32_le(0, (const uint8_t *)response, 2048));
}
static void press(void)
{
    fake_key = 0;
    advance(1);
    advance(40);
}
static void release(void)
{
    fake_key = 1;
    advance(1);
    advance(40);
}

static esp_err_t runtime_control(const char *command, char *output, size_t size);

static void send_control(const char *command, uint32_t epoch)
{
    make_frame(4, epoch);
    frame[5] = strlen(command);
    memcpy(&frame[24], command, frame[5]);
    sign_frame();
    send_frame();
    memcpy(response, published, sizeof(response));
}

static void test_protocol(void)
{
    fresh();
    assert(esp_rom_crc32_le(0, (const uint8_t *)"123456789", 9) == 0xcbf43926);
    bat_gauge_snapshot_t sample = {.valid = true, .vbat_mv = 3871, .vbat_filt_mv = 3871,
        .soc_pct = 67, .power = BAT_POWER_CHARGING, .time_to_full_s = 2159, .chg = {.power_good = true}};
    bmc_runtime_battery(&sample, bmc_runtime_battery_generation());
    transact(1, 0);
    assert(response[4] == lifecycle.epoch && !response[5] && response[6] == 0);
    assert(response[7] == (2 | 4 | 16) && response[8] == 3871 && response[9] == 67);
    assert(response[12] == 2160);
    assert(!strcmp((char *)&response[16], "runtime-host-v1"));
    assert(response[10] == (uint32_t)(fake_us / 1000000));
    sample.vbat_mv = 17;
    bmc_runtime_battery(&sample, bmc_runtime_battery_generation());
    transact(1, 0);
    assert(!(response[7] & 2) && !response[8] && !response[9]);
    assert(response[12] == 0);
    assert(response[7] & 16);
    sample.vbat_mv = 3871;
    bmc_runtime_battery(&sample, bmc_runtime_battery_generation());
    transact(3, lifecycle.epoch);
    assert(response[5] == 2 && !cuts && !lifecycle.shutdown_at);
    transact(2, lifecycle.epoch - 1);
    assert(response[5] == 1 && !lifecycle.armed);
    assert(boot_performance);
    for (unsigned field = 0; field < 6; field++) {
        uint32_t previous = published[2];
        make_frame(2, lifecycle.epoch);
        if (field == 0) frame[512] ^= 1;
        if (field == 1) { frame[1] = 2; sign_frame(); }
        if (field == 2) { frame[2] = 0; sign_frame(); }
        if (field == 3) { frame[3] = 4; sign_frame(); }
        if (field == 4) { frame[5] = 1; sign_frame(); }
        if (field == 5) { frame[511] = 1; sign_frame(); }
        send_frame();
        assert(published[2] == previous && !lifecycle.armed);
    }
    assert(!bmc_runtime_spi_done((const uint8_t *)frame, 16));
    uint32_t bad[513] = {0x12345678};
    assert(!bmc_runtime_spi_done((const uint8_t *)bad, sizeof(bad) * 8));
    bad[0] = 0;
    bad[511] = 1;
    assert(!bmc_runtime_spi_done((const uint8_t *)bad, sizeof(bad) * 8));
    advance(6001);
    transact(1, 0);
    assert(!(response[7] & 2) && !response[8] && !response[9]);
    unsigned marks = ready_marks;
    fail_release = true;
    transact(2, lifecycle.epoch);
    assert(response[5] == 2 && !lifecycle.armed && boot_performance && ready_marks == marks);
    fail_release = false;
    transact(2, lifecycle.epoch);
    assert(!response[5] && lifecycle.armed && !boot_performance && ready_marks == marks + 1);
    puts("READY rejected on PM failure, retry committed");
}

static void test_load_and_runtime(void)
{
    fresh();
    transact(2, lifecycle.epoch);
    assert(bmc_runtime_sample_load() == 0);
    mock_ble = true;
    mock_scan = true;
    assert(bmc_runtime_sample_load() == (BAT_LOAD_BLE | BAT_LOAD_SCAN));
    mock_scan = false;
    mock_sta = true;
    assert(bmc_runtime_sample_load() == (BAT_LOAD_STA | BAT_LOAD_BLE));
    mock_sta = mock_ble = false;
    mock_ap = true;
    ++serial;
    assert(bmc_runtime_sample_load() == (BAT_LOAD_AP | BAT_LOAD_FILE));
    bmc_files_set_stream_session(55);
    assert(bmc_runtime_sample_load() == BAT_LOAD_AP);
    ++serial;
    assert(bmc_runtime_sample_load() == (BAT_LOAD_AP | BAT_LOAD_STREAM));
    fake_core = 1;
    assert(bmc_runtime_sample_load() == BAT_LOAD_APP_OFF);
    fake_core = 0;
    mock_ap = false;
    mock_scan = false;
    bmc_files_set_stream_session(0);
    bat_gauge_snapshot_t sample = {.valid = true, .vbat_mv = 3656, .vbat_filt_mv = 3656,
        .soc_pct = 60, .estimated_ma = 340, .time_to_empty_s = 9586};
    bmc_runtime_battery(&sample, bmc_runtime_battery_generation());
    transact(1, 256);
    assert(response[14] == 9587 && response[12] == 0);
    char status[492];
    bmc_runtime_status(status, sizeof(status));
    assert(strstr(status, "bat_tte_s=9586 bat_est_ma=340"));
    assert(response[15] == 5980);
    advance(5959);
    transact(1, 256);
    assert(response[14] == 9587 && response[15] == 1);
    transact(1, 256);
    assert(!response[14] && !response[15]);
    uint32_t old = bmc_runtime_battery_generation();
    bmc_runtime_battery(&sample, old);
    bmc_runtime_reset();
    bmc_runtime_battery(&sample, old); /* sample started before reset */
    transact(1, 0);
    assert(!(response[7] & 2) && !response[14] && !response[15]);
    bmc_runtime_battery(&sample, bmc_runtime_battery_generation());
    transact(1, 256);
    assert(response[14] == 9587 && response[15] == 5980);
    puts("battery TTL, reset and stale publisher rejected");
    sample.chg.power_good = true;
    bmc_runtime_battery(&sample, bmc_runtime_battery_generation());
    transact(1, 256);
    assert(!response[14]);
}

static void test_backlight_hint(void)
{
    fresh();
    assert(bmc_runtime_backlight_pwm() == -1);
    transact(1, 1);
    assert(!response[5] && response[4] == lifecycle.epoch && bmc_runtime_backlight_pwm() == 0);
    transact(1, 256);
    assert(bmc_runtime_backlight_pwm() == 255);
    make_frame(1, 17);
    frame[512] ^= 1;
    send_frame();
    transact(2, lifecycle.epoch);
    assert(bmc_runtime_backlight_pwm() == 255);
    advance(5960);
    assert(bmc_runtime_backlight_pwm() == -1);
    transact(1, 17);
    assert(bmc_runtime_backlight_pwm() == 16);
    transact(1, 0);
    assert(bmc_runtime_backlight_pwm() == -1);
    transact(1, 257);
    assert(bmc_runtime_backlight_pwm() == -1);
    transact(1, 65);
    bmc_runtime_reset();
    assert(bmc_runtime_backlight_pwm() == -1);
}

static void test_shutdown_and_reset(void)
{
    fresh();
    assert(boot_performance);
    transact(2, lifecycle.epoch);
    assert(lifecycle.armed && response[6] == 1);
    assert(!boot_performance);
    transact(3, lifecycle.epoch);
    uint64_t deadline = lifecycle.shutdown_at;
    assert(deadline == (uint64_t)(fake_us / 1000) + 300);
    advance(100);
    transact(3, lifecycle.epoch);
    assert(lifecycle.shutdown_at == deadline);
    transact(2, lifecycle.epoch);
    assert(response[5] == 2 && lifecycle.shutdown_at == deadline);
    advance((unsigned)(deadline - fake_us / 1000 - 1));
    assert(!cuts);
    advance(1);
    assert(cuts == 1 && holds == 1 && fake_core == 1 && !mainsys);
    assert(lifecycle.state == BMC_APP_OFF && !lifecycle.armed);
    assert(uart_direction == GPIO_MODE_INPUT && miso_direction == GPIO_MODE_INPUT);
    advance(10000);
    assert(cuts == 1 && !boots);
    release();
    press();
    assert(boots == 1 && mainsys);
    advance(100);
    release();
    assert(boots == 1 && cuts == 2 && !mainsys && !confirmed_boots);
    advance(1);
    press();
    assert(boots == 2 && mainsys);
    bmc_runtime_set_control(runtime_control);
    send_control("boot-screen-lit", lifecycle.epoch);
    assert(!response[5]);
    release();
    assert(boots == 2 && mainsys && !fake_core && !lifecycle.armed && confirmed_boots == 1);
    assert(uart_direction == GPIO_MODE_OUTPUT && miso_direction == GPIO_MODE_INPUT_OUTPUT);
    assert(uart_routed && spi_routed);
    advance(10000);
    assert(boots == 2 && cuts == 2);
    bmc_runtime_set_control(NULL);

    fresh();
    uint32_t epoch = lifecycle.epoch;
    make_frame(2, epoch);
    bmc_runtime_spi_done((const uint8_t *)frame, sizeof(frame) * 8);
    bmc_runtime_reset();
    advance(20);
    assert(lifecycle.epoch != epoch && !lifecycle.armed && !published);
    transact(2, epoch);
    assert(response[5] == 1 && !lifecycle.armed);
    transact(2, lifecycle.epoch);
    transact(3, lifecycle.epoch);
    epoch = lifecycle.epoch;
    bmc_runtime_boot_seen();
    assert(boot_performance);
    advance(300);
    assert(!cuts && !lifecycle.armed && !lifecycle.shutdown_at && lifecycle.epoch != epoch);
}

static void test_reset_during_ready(void)
{
    fresh();
    unsigned watches = boot_watches;
    unsigned notes = awake_notes, marks = ready_marks;
    uint32_t old_epoch = lifecycle.epoch;
    receive_hook = bmc_runtime_boot_seen;
    transact(2, old_epoch);
    receive_hook = NULL;
    assert(response[5] == 1 && response[6] == BMC_APP_RECOVERY && !(response[7] & 1));
    assert(!lifecycle.armed && !file_allowed && !bmc_runtime_app_ready() && boot_performance);
    assert(awake_notes == notes && ready_marks == marks);
    advance(20);
    assert(lifecycle.epoch != old_epoch && !file_allowed && !bmc_runtime_app_ready());
    assert(boot_watches == watches + 1);
    transact(2, lifecycle.epoch);
    assert(!boot_performance && file_allowed && bmc_runtime_app_ready());
    unsigned previous_marks = ready_marks;
    receive_hook = bmc_runtime_boot_seen;
    transact(2, lifecycle.epoch);
    receive_hook = NULL;
    assert(boot_seen && boot_performance && ready_marks == previous_marks);
    assert(response[5] == 1 && !file_allowed && !bmc_runtime_app_ready());
    advance(20);
    assert(!lifecycle.armed && boot_performance);
    assert(boot_watches == watches + 2);
    transact(2, lifecycle.epoch);
    assert(lifecycle.armed && !boot_performance && ready_marks == previous_marks + 1);
    bmc_runtime_boot_seen();
    advance(1);
    assert(boot_watches == watches + 3 && !bmc_runtime_app_ready());
}

static void test_button(void)
{
    fresh();
    press();
    advance(6000);
    assert(!cuts && !lifecycle.armed);
    transact(2, lifecycle.epoch);
    advance(6000);
    assert(!cuts);
    release();
    press();
    advance(4999);
    assert(!cuts);
    advance(1);
    assert(cuts == 1 && lifecycle.state == BMC_APP_OFF);
    assert(!bmc_runtime_can_sleep());
    advance(10000);
    assert(cuts == 1 && !boots);
    release();
    assert(bmc_runtime_can_sleep());
    unsigned prior_rescues = rescue_requests;
    press();
    assert(boots == 1 && mainsys && !fake_core);
    advance((unsigned)(key_boot_pressed_at + 4999 - fake_us / 1000));
    assert(rescue_requests == prior_rescues);
    advance(1);
    assert(rescue_requests == prior_rescues + 1 && !fake_key);

    fresh();
    transact(2, lifecycle.epoch);
    fake_key = 0;
    advance(1);
    advance(39);
    fake_key = 1;
    advance(1);
    advance(6000);
    assert(!cuts);
}

static void test_protected_rescue(void)
{
    fresh();
    rescue_requests = 0;
    press();
    advance(2000);
    assert(!rescue_requests && !cuts);
    release();
    assert(!rescue_requests && !cuts);
    press();
    advance(5100);
    assert(rescue_requests == 1 && !cuts);
    release();
    assert(rescue_requests == 1 && !cuts && mainsys);
    advance(10000);
    assert(rescue_requests == 1);
    press();
    advance(8100);
    release();
    assert(rescue_requests == 2 && !cuts);
}

static void test_usb_bridge_poweroff(void)
{
    fresh();
    unsigned confirmations = rescue_key_confirmations;
    press();
    fake_bridge_ready = true;
    advance(2500);
    assert(!cuts);
    release();
    press();
    advance(200);
    release();
    assert(!cuts && rescue_key_confirmations == confirmations);
    press();
    advance(1999);
    assert(!cuts);
    advance(1);
    assert(cuts == 1 && lifecycle.state == BMC_APP_OFF);
    release();
    assert(bmc_runtime_can_sleep());
    fake_bridge_ready = false;
}

static void test_wake_key(void)
{
    fresh();
    bmc_runtime_set_control(runtime_control);
    fake_key = 0;
    fake_key_age_ms = 250;
    bmc_runtime_resume_key_boot();
    uint32_t previous_epoch = lifecycle.epoch;
    bmc_runtime_boot_seen();
    advance(1);
    assert(lifecycle.epoch != previous_epoch);
    send_control("boot-screen-lit", previous_epoch);
    assert(response[5] == 1);
    advance(1000);
    release();
    assert(cuts == 1 && !mainsys && !confirmed_boots);

    fresh();
    fake_key = 0;
    fake_key_age_ms = 400;
    bmc_runtime_resume_key_boot();
    fake_key = 1;
    advance(1);
    send_control("boot-screen-lit", lifecycle.epoch);
    assert(!response[5] && !confirmed_boots);
    advance(20);
    assert(!cuts && confirmed_boots == 1);

    fresh();
    fake_key = 0;
    fake_key_age_ms = 200;
    bmc_runtime_resume_key_boot();
    send_control("boot-screen-lit", lifecycle.epoch);
    assert(!response[5]);
    transact(2, lifecycle.epoch);
    assert(lifecycle.armed);
    advance(4759);
    assert(!rescue_requests && !cuts);
    advance(1);
    assert(rescue_requests == 1 && !cuts);

    fresh();
    fake_key = 0;
    fake_key_age_ms = 0;
    bmc_runtime_resume_key_boot();
    send_control("boot-screen-lit", lifecycle.epoch);
    assert(!response[5]);
    advance(4978);
    fake_key = 1;
    advance(1);
    advance(1);
    assert(!rescue_requests);
    advance(39);
    assert(!cuts && confirmed_boots == 1);

    for (unsigned hold_ms = BMC_KEY_NO_SPLASH_MS - 1; hold_ms <= BMC_KEY_NO_SPLASH_MS; ++hold_ms) {
        fresh();
        fake_key = 0;
        fake_key_age_ms = 0;
        bmc_runtime_resume_key_boot();
        send_control("boot-screen-unavailable", lifecycle.epoch);
        assert(!response[5]);
        advance(hold_ms - 21);
        release();
        assert(confirmed_boots == (hold_ms == BMC_KEY_NO_SPLASH_MS));
        assert(cuts == (hold_ms < BMC_KEY_NO_SPLASH_MS));
    }
    bmc_runtime_set_control(NULL);
}

static void PowerDown(void)
{
    transact(2, lifecycle.epoch);
    transact(3, lifecycle.epoch);
    advance(301);
    advance(1);
    assert(bmc_runtime_can_sleep() && !mainsys && fake_core);
}

static void TestChargeHeartbeat(void)
{
    const uint32_t heartbeat = 0x47524843u;
    fresh();
    transact(1, heartbeat);
    assert(!BmcRuntimeChargePending() && !lifecycle.armed);
    assert(BmcRuntimeBootCharge() == ESP_OK);
    uint32_t epoch = lifecycle.epoch;
    unsigned marks = ready_marks;
    /* Keep the display up past the original 30 s timeout without READY. */
    for (unsigned i = 0; i < 128; ++i) {
        advance(230);
        transact(1, heartbeat); // send_frame advances the other 20 ms
        assert(!response[5] && response[4] == epoch && !(response[7] & 1));
        assert(charge_deadline_ms == (uint64_t)(fake_us / 1000) + 30000);
    }
    assert(!cuts && mainsys && ready_marks == marks && boot_performance);
    assert(bmc_runtime_backlight_pwm() == -1);

    uint64_t deadline = charge_deadline_ms;
    transact(1, 0);
    transact(1, 65);
    make_frame(1, heartbeat);
    frame[512] ^= 1;
    send_frame();
    make_frame(1, heartbeat);
    frame[5] = 1;
    sign_frame();
    send_frame();
    assert(charge_deadline_ms == deadline && bmc_runtime_backlight_pwm() == 64);
    advance((unsigned)(deadline - fake_us / 1000 - 1));
    assert(!cuts && mainsys);
    advance(1);
    assert(cuts == 1 && !mainsys && !BmcRuntimeChargePending());
}

static void TestChargeDone(void)
{
    fresh();
    bmc_runtime_set_control(runtime_control);
    unsigned marks = ready_marks, notes = awake_notes;
    transact(9, lifecycle.epoch);
    assert(response[5] == 2 && !lifecycle.shutdown_at);
    assert(BmcRuntimeBootCharge() == ESP_OK);
    uint32_t epoch = lifecycle.epoch;
    transact(9, epoch - 1);
    assert(response[5] == 1 && !lifecycle.shutdown_at);

    uint32_t previous = published[2];
    const unsigned corrupt[] = {5, 511, 512}; // first and last reserved words, CRC
    for (size_t i = 0; i < sizeof(corrupt) / sizeof(corrupt[0]); ++i) {
        make_frame(9, epoch);
        frame[corrupt[i]] ^= 1;
        if (corrupt[i] != 512) sign_frame();
        send_frame();
        assert(published[2] == previous && !lifecycle.shutdown_at);
    }
    bool *blocked[] = {&maintenance, &ota_active, &fake_in_rescue, &in_fel};
    for (size_t i = 0; i < sizeof(blocked) / sizeof(blocked[0]); ++i) {
        *blocked[i] = true;
        transact(9, epoch);
        *blocked[i] = false;
        assert(response[5] == 2 && !lifecycle.shutdown_at);
    }
    transact(5, epoch);
    assert(!response[5] && fel_sequence);
    transact(9, epoch);
    assert(response[5] == 2 && !lifecycle.shutdown_at);

    assert(BmcRuntimeBootCharge() == ESP_OK);
    epoch = lifecycle.epoch;
    make_frame(9, epoch);
    receive_hook = bmc_runtime_boot_seen;
    send_frame();
    receive_hook = NULL;
    assert(boot_seen && !lifecycle.shutdown_at && (!published || published[5]));
    advance(1);
    assert(lifecycle.epoch != epoch && BmcRuntimeChargePending());

    epoch = lifecycle.epoch;
    transact(9, epoch);
    assert(!response[5] && response[4] == epoch && response[6] == BMC_APP_STOPPING);
    assert(!(response[7] & 1) && !lifecycle.armed);
    uint64_t deadline = lifecycle.shutdown_at;
    assert(deadline == (uint64_t)(fake_us / 1000) + 300);
    advance(100);
    transact(9, epoch);
    assert(!response[5] && lifecycle.shutdown_at == deadline);
    transact(2, epoch);
    assert(response[5] == 2 && !lifecycle.armed && lifecycle.shutdown_at == deadline);
    assert(ready_marks == marks && awake_notes == notes);
    advance((unsigned)(deadline - fake_us / 1000 - 1));
    assert(!cuts && mainsys);
    advance(1);
    assert(cuts == 1 && !mainsys && lifecycle.state == BMC_APP_OFF);
    fresh();
    assert(BmcRuntimeBootCharge() == ESP_OK);
    epoch = lifecycle.epoch;
    transact(9, epoch);
    assert(!response[5]);
    deadline = lifecycle.shutdown_at;
    advance(100);
    bmc_runtime_boot_seen();
    advance(1);
    assert(lifecycle.epoch != epoch && lifecycle.state == BMC_APP_STOPPING);
    assert(lifecycle.shutdown_at == deadline && !BmcRuntimeChargePending());
    transact(2, lifecycle.epoch);
    assert(response[5] == 2 && !lifecycle.armed);
    advance((unsigned)(deadline - fake_us / 1000 - 1));
    assert(!cuts && mainsys);
    advance(1);
    assert(cuts == 1 && !mainsys && lifecycle.state == BMC_APP_OFF);
    bmc_runtime_set_control(NULL);
}

static void TestChargeHandoff(void)
{
    const char *reports[] = {"boot-screen-lit", "boot-screen-unavailable"};
    for (unsigned i = 0; i < 2; ++i) {
        fresh();
        bmc_runtime_set_control(runtime_control);
        unsigned handoffs = charge_handoffs, marks = ready_marks;
        send_control(reports[i], lifecycle.epoch);
        assert(!response[5] && charge_handoffs == handoffs);
        assert(BmcRuntimeBootCharge() == ESP_OK);
        receive_hook = bmc_runtime_boot_seen;
        send_control(reports[i], lifecycle.epoch);
        receive_hook = NULL;
        assert(response[5] && charge_handoffs == handoffs && BmcRuntimeChargePending());
        advance(1);

        uint32_t epoch = lifecycle.epoch;
        send_control(reports[i], epoch - 1);
        assert(response[5] == 1 && BmcRuntimeChargePending() && charge_handoffs == handoffs);
        press();
        advance(1500);
        transact(1, 0x47524843u);
        uint64_t old_deadline = charge_deadline_ms;
        advance(350); /* panel restart */
        send_control(reports[i], epoch);
        assert(!response[5] && charge_handoffs == handoffs + 1 && !BmcRuntimeChargePending());
        assert(!lifecycle.charge_display && !lifecycle.armed && lifecycle.epoch == epoch);
        advance(4000); /* same press must not trigger rescue at five seconds */
        assert(!rescue_requests && !cuts);
        release();
        send_control(reports[i], epoch);
        assert(!response[5] && charge_handoffs == handoffs + 1);
        transact(1, 0x47524843u);
        transact(9, epoch);
        assert(response[5] == 2 && !lifecycle.shutdown_at && !BmcRuntimeChargePending());
        /* Cross the old sleep deadline while still inside the normal READY window. */
        advance((unsigned)(old_deadline - fake_us / 1000 + 1));
        assert(mainsys && !cuts && !boots && ready_marks == marks && !lifecycle.armed);
        transact(2, epoch);
        assert(!response[5] && ready_marks == marks + 1 && bmc_runtime_app_ready());
        bmc_runtime_set_control(NULL);
    }
}

static void TestChargeBoot(void)
{
    fresh();
    bmc_runtime_set_control(runtime_control);
    external_power = true;
    advance(1000);
    assert(!charge_boots && !boots); // plugging into a running system
    PowerDown();
    advance(1000);
    assert(!charge_boots && cuts == 1);
    press();
    assert(charge_boots == 1 && !key_boot_active && !boots);
    unsigned watches = boot_watches;
    bmc_runtime_boot_seen();
    advance(1);
    assert(BmcRuntimeChargePending() && boot_watches == watches);
    release();
    assert(mainsys && !fake_core && cuts == 1 && !confirmed_boots);
    press();
    advance(1600); // srgnboot continues into Linux in the same epoch
    release();
    unsigned marks = ready_marks, notes = awake_notes;
    send_control("boot-screen-unavailable", lifecycle.epoch);
    assert(!response[5]);
    transact(9, lifecycle.epoch);
    assert(response[5] == 2 && !lifecycle.shutdown_at && !lifecycle.armed);
    transact(2, lifecycle.epoch);
    assert(!response[5] && ready_marks == marks + 1 && awake_notes == notes + 1);
    transact(9, lifecycle.epoch);
    assert(response[5] == 2 && bmc_runtime_app_ready() && !lifecycle.shutdown_at);
    transact(1, 0x47524843u);
    assert(lifecycle.armed && !charge_deadline_ms);
    advance(31000);
    assert(charge_boots == 1 && !boots && cuts == 1 && lifecycle.armed);
    PowerDown();
    external_power = false;
    advance(250);
    external_power = true;
    advance(250);
    assert(mainsys && charge_boots == 2 && !boots);
    bmc_runtime_boot_seen();
    advance(1);
    assert(charge_deadline_ms);
    advance(30000);
    assert(!mainsys && !boots && cuts == 3 && !rescue_requests);
    advance(1000);
    assert(charge_boots == 2 && bmc_runtime_can_sleep());

    fresh();
    PowerDown();
    external_power = maintenance = true;
    advance(500);
    assert(!charge_boots);
    maintenance = false;
    ota_active = true;
    advance(500);
    assert(!charge_boots);
    ota_active = false;
    charge_error = ESP_FAIL;
    advance(500);
    assert(charge_boots == 1 && !boots && !mainsys && cuts == 2);
    advance(500);
    assert(charge_boots == 1);

    fresh();
    assert(BmcRuntimeBootCharge() == ESP_OK && charge_deadline_ms);
    bmc_runtime_reset(); // explicit normal reset cancels the charge timeout
    advance(31000);
    assert(!charge_deadline_ms && mainsys && !cuts);
    bmc_runtime_set_control(NULL);
}

static void test_failed_cut(void)
{
    fresh();
    assert(BmcRuntimeBootCharge() == ESP_OK);
    uint32_t epoch = lifecycle.epoch;
    unsigned marks = ready_marks, notes = awake_notes;
    transact(9, epoch);
    assert(!response[5] && !lifecycle.armed);
    stop_error = ESP_FAIL;
    advance(300);
    uint64_t retry_at = (uint64_t)(fake_us / 1000) + 300;
    assert(!cuts && !holds && mainsys && lifecycle.shutdown_at == retry_at);
    assert(lifecycle.state == BMC_APP_STOPPING && !lifecycle.armed);
    stop_error = ESP_OK;
    transact(9, epoch);
    assert(!response[5] && lifecycle.shutdown_at == retry_at);
    assert(!lifecycle.armed && ready_marks == marks && awake_notes == notes);
    advance(300);
    assert(cuts == 1 && holds == 1 && !mainsys && fake_core);

    for (unsigned resend = 0; resend < 2; ++resend) {
        fresh();
        transact(2, lifecycle.epoch);
        stop_error = ESP_FAIL;
        transact(3, lifecycle.epoch);
        advance(310);
        retry_at = (uint64_t)(fake_us / 1000) + 300;
        assert(!cuts && !holds && mainsys && !fake_core && lifecycle.shutdown_at == retry_at);
        assert(lifecycle.state == BMC_APP_STOPPING && !file_allowed);
        stop_error = ESP_OK;
        if (resend) {
            transact(3, lifecycle.epoch);
            assert(!response[5] && lifecycle.shutdown_at == retry_at);
        }
        advance((unsigned)(retry_at - fake_us / 1000 - 1));
        assert(!cuts && mainsys);
        advance(1);
        advance(2000);
        assert(cuts == 1 && holds == 1 && !mainsys && fake_core && !lifecycle.shutdown_at);
    }
    fresh();
    transact(2, lifecycle.epoch);
    transact(3, lifecycle.epoch);
    stop_error = ESP_FAIL;
    for (int i = 0; i < 3; ++i) {
        advance(300);
        assert(!cuts && !holds && mainsys && lifecycle.shutdown_at == (uint64_t)(fake_us / 1000) + 300);
    }
    bmc_runtime_boot_seen();
    stop_error = ESP_OK;
    advance(310);
    assert(!cuts && mainsys && !lifecycle.shutdown_at && !lifecycle.armed);
    fresh();
    transact(2, lifecycle.epoch);
    transact(3, lifecycle.epoch);
    stop_error = ESP_FAIL;
    advance(300);
    press();
    for (int i = 0; i < 49; ++i) advance(100);
    assert(!cuts && !holds && mainsys && lifecycle.shutdown_at);
    advance(100);
    assert(cuts == 1 && holds == 1 && !mainsys && fake_core);
    fresh();
    transact(2, lifecycle.epoch);
    hold_error = ESP_FAIL;
    transact(3, lifecycle.epoch);
    advance(300);
    assert(holds == 1 && mainsys && !fake_core && !lifecycle.shutdown_at);
    fresh();
    transact(2, lifecycle.epoch);
    stop_error = ESP_FAIL;
    press();
    advance(5000);
    assert(cuts == 1 && fake_core && !mainsys);
}

static void test_dma_and_queue(void)
{
    fresh();
    transact(1, 0);
    const uint32_t *active = dma_active;
    uint32_t preserved[513];
    memcpy(preserved, active, sizeof(preserved));
    make_frame(1, 0);
    bmc_runtime_spi_done((const uint8_t *)frame, sizeof(frame) * 8);
    advance(20);
    assert(!memcmp(active, preserved, sizeof(preserved)));
    assert(published != active);

    make_frame(1, 0);
    bmc_runtime_spi_done((const uint8_t *)frame, sizeof(frame) * 8);
    make_frame(1, 0);
    bmc_runtime_spi_done((const uint8_t *)frame, sizeof(frame) * 8);
    make_frame(2, lifecycle.epoch);
    bmc_runtime_spi_done((const uint8_t *)frame, sizeof(frame) * 8);
    advance(20);
    advance(20);
    advance(20);
    assert(!lifecycle.armed);
    transact(2, lifecycle.epoch);
    assert(lifecycle.armed);
}

static void test_battery_status(void)
{
    char status[512];
    bmc_runtime_status(status, sizeof(status));
    assert(strstr(status, "bat_valid=0 bat_mv=0 bat_filt_mv=0 bat_soc=0 bat_age_ms=-1"));
    bat_gauge_snapshot_t sample = {.valid = true, .vbat_mv = 3871, .vbat_filt_mv = 3860, .soc_pct = 67};
    fake_us = 0;
    bmc_runtime_battery(&sample, bmc_runtime_battery_generation());
    bmc_runtime_status(status, sizeof(status));
    assert(strstr(status, "bat_valid=1 bat_mv=3871 bat_filt_mv=3860 bat_soc=67 bat_age_ms=0"));
    assert(strstr(status, "bat_ttf_s=-1"));
    sample.power = BAT_POWER_FULL;
    bmc_runtime_battery(&sample, bmc_runtime_battery_generation());
    bmc_runtime_status(status, sizeof(status));
    assert(strstr(status, "bat_ttf_s=0"));
    fake_us = 5999999;
    bmc_runtime_status(status, sizeof(status));
    assert(strstr(status, "bat_valid=1"));
    fake_us = 6000000;
    bmc_runtime_status(status, sizeof(status));
    assert(strstr(status, "bat_valid=0 bat_mv=0 bat_filt_mv=0 bat_soc=0 bat_age_ms=6000"));
    assert(strstr(status, "bat_ttf_s=-1"));
    for (unsigned invalid = 0; invalid < 4; invalid++) {
        bat_gauge_snapshot_t bad = sample;
        if (invalid == 0) bad.valid = false;
        if (invalid == 1) bad.vbat_mv = 17;
        if (invalid == 2) bad.vbat_filt_mv = 4701;
        if (invalid == 3) bad.soc_pct = 101;
        bmc_runtime_battery(&bad, bmc_runtime_battery_generation());
        bmc_runtime_status(status, sizeof(status));
        assert(strstr(status, "bat_valid=0 bat_mv=0 bat_filt_mv=0 bat_soc=0"));
    }
    fake_us = INT64_MAX;
    bmc_runtime_status(status, sizeof(status));
    assert(strlen(status) < 360);
    char small[16];
    bmc_runtime_status(small, sizeof(small));
    assert(small[sizeof(small) - 1] == 0);
    fake_us = 10000000;
}

static unsigned control_calls, fel_calls;
static unsigned bench_starts, bench_cancels;
esp_err_t bmc_file_bench_start(void) { ++bench_starts; return ESP_OK; }
void bmc_file_bench_cancel(void) { ++bench_cancels; }
void bmc_file_bench_status(char *out, size_t len) { snprintf(out, len, "state=idle"); }
void bmc_file_bench_samples(bool write, char *out, size_t len) { snprintf(out, len, "%d", write); }

static esp_err_t runtime_control(const char *command, char *output, size_t size)
{
    ++control_calls;
    if (!strcmp(command, "fel")) ++fel_calls;
    snprintf(output, size, "{\"state\":\"ready\"}");
    return ESP_OK;
}

static void test_boot_uart(void)
{
    fresh();
    bmc_runtime_set_control(runtime_control);
    in_fel = true;
    send_control("boot-uart-probe", lifecycle.epoch);
    assert(response[5] && hardware_baud == 115200);
    in_fel = false;
    send_control("boot-uart-probe", lifecycle.epoch);
    assert(!response[5] && !strcmp((char *)&response[24], "500000") && hardware_baud == 115200);
    send_control("boot-uart-fast", lifecycle.epoch);
    assert(!response[5] && hardware_baud == 500000);
    advance(100);
    send_control("boot-uart-fast", lifecycle.epoch);
    assert(!response[5]);
    advance(81);
    assert(hardware_baud == 115200);
    send_control("boot-uart-keep", lifecycle.epoch);
    assert(response[5] && hardware_baud == 115200);
    send_control("boot-uart-default", lifecycle.epoch);
    assert(!response[5] && !strcmp((char *)&response[24], "115200"));
    transact(2, lifecycle.epoch);
    send_control("boot-uart-fast", lifecycle.epoch);
    assert(response[5] && hardware_baud == 115200);

    bmc_runtime_reset();
    send_control("boot-uart-fast", lifecycle.epoch);
    assert(!response[5]);
    send_control("boot-uart-keep", lifecycle.epoch);
    assert(!response[5]);
    advance(250);
    assert(hardware_baud == 500000);
    bmc_runtime_boot_seen();
    assert(hardware_baud == 115200);
    advance(0);
    bmc_runtime_reset();
    send_control("boot-uart-probe", lifecycle.epoch);
    assert(response[5]);
    transact(2, lifecycle.epoch);
    bmc_runtime_reset();
    send_control("boot-uart-probe", lifecycle.epoch);
    assert(!response[5]);
    baud_error = ESP_ERR_NO_MEM;
    send_control("boot-uart-fast", lifecycle.epoch);
    assert(response[5] && hardware_baud == 115200);
    baud_error = ESP_OK;
    transact(2, lifecycle.epoch);
    bmc_runtime_reset();
    uart_reset_during_change = true;
    send_control("boot-uart-fast", lifecycle.epoch);
    assert(response[5] && hardware_baud == 115200);
    advance(0);
    transact(2, lifecycle.epoch);
    bmc_runtime_reset();
}

static void test_runtime_control(void)
{
    fresh();
    bmc_runtime_set_control(runtime_control);
    control_calls = fel_calls = 0;
    send_control("boot-grow-start", lifecycle.epoch - 1);
    assert(response[5] && !growing);
    send_control("boot-grow-start", lifecycle.epoch);
    assert(!response[5] && growing && !lifecycle.armed);
    send_control("boot-grow-done", lifecycle.epoch);
    assert(!response[5] && !growing && !lifecycle.armed);
    send_control("wifi-ap", lifecycle.epoch);
    assert(!response[5] && control_calls == 1);
    assert(!strcmp((char *)&response[24], "{\"state\":\"ready\"}"));
    const uint32_t *previous = published;
    uint32_t previous_crc = previous[512];
    make_frame(4, lifecycle.epoch);
    frame[5] = 160;
    memcpy(frame + 24, "wifi-sta ", 9);
    memset((uint8_t *)(frame + 24) + 9, 'a', frame[5] - 9);
    sign_frame();
    send_frame();
    assert(previous == dma_active && previous != published && previous_crc == previous[512] &&
           previous_crc == esp_rom_crc32_le(0, (const uint8_t *)previous, 2048));
    size_t end = 96 + strlen((const char *)&published[24]);
    for (size_t i = end; i < 2048; ++i) assert(!((const uint8_t *)published)[i]);
    send_control("wifi-status", lifecycle.epoch - 1);
    assert(response[5] == 1 && control_calls == 2);
    send_control("file-bench", lifecycle.epoch);
    assert(response[5] == 2 && !bench_starts);
    transact(2, lifecycle.epoch);
    send_control("boot-grow-start", lifecycle.epoch);
    assert(response[5] && !growing);
    send_control("file-bench", lifecycle.epoch);
    assert(!response[5] && bench_starts == 1 && control_calls == 2);
    send_control("file-bench-status", lifecycle.epoch);
    assert(!response[5] && !strcmp((char *)&response[24], "state=idle"));
    send_control("file-bench-write-samples", lifecycle.epoch);
    assert(!response[5] && !strcmp((char *)&response[24], "1"));
    send_control("file-bench-read-samples", lifecycle.epoch);
    assert(!response[5] && !strcmp((char *)&response[24], "0"));
    unsigned cancels = bench_cancels;
    send_control("file-bench-cancel", lifecycle.epoch);
    assert(!response[5] && bench_cancels == cancels + 1);
    bmc_files_allow(true);
    send_control("stream-open 0", lifecycle.epoch);
    assert(response[5] == 3 && !bmc_files_stream_session());
    send_control("stream-open 42", lifecycle.epoch);
    assert(!response[5] && bmc_files_stream_session() == 42);
    send_control("stream-close", lifecycle.epoch);
    assert(!response[5] && !bmc_files_stream_session());
    bmc_files_allow(false);
    send_control("fel", lifecycle.epoch);
    assert(response[5] == 2 && !fel_calls);
    ota_active = true;
    send_control("wifi-ap", lifecycle.epoch);
    assert(response[5] == 2 && control_calls == 2);
    ota_active = false;
    make_frame(5, lifecycle.epoch);
    send_frame();
    assert(!published[5] && fel_sequence);
    advance(3001);
    assert(!fel_calls && !fel_sequence);
    transact(5, lifecycle.epoch);
    assert(!response[5] && !fel_delivered);
    bmc_runtime_spi_done((const uint8_t *)zero, sizeof(zero) * 8);
    assert(fel_delivered);
    advance(1);
    advance(999);
    assert(!fel_calls);
    advance(1);
    assert(fel_calls == 1);
    advance(2000);
    assert(fel_calls == 1);
    make_frame(5, lifecycle.epoch);
    send_frame();
    bmc_runtime_reset();
    advance(5000);
    assert(fel_calls == 1 && !fel_sequence);
    bmc_runtime_set_control(NULL);
}

static uint8_t file_transaction[BMC_FILES_WIRE_SIZE];
static void file_worker(void)
{
    delay_hook = NULL;
    transact(6, lifecycle.epoch);
    assert(!response[5] && response[11] == 8);
    memcpy(file_transaction, &response[24], 8);
    assert(!memcmp(file_transaction + 4, "read", 4));
    transact(6, lifecycle.epoch);
    assert(!memcmp(file_transaction, &response[24], 8));
    make_frame(7, lifecycle.epoch + 1);
    frame[5] = 8;
    memcpy(&frame[24], file_transaction, 8);
    sign_frame(); send_frame();
    assert(!completed);
    memcpy(file_transaction + 4, "done", 4);
    make_frame(7, lifecycle.epoch);
    frame[5] = 8;
    memcpy(&frame[24], file_transaction, 8);
    sign_frame(); send_frame();
    assert(completed);
    assert(bmc_files_reply(file_transaction, 8));
}

static void cancel_file_worker(void) { delay_hook = NULL; bmc_runtime_reset(); }

static void file_probe(uint32_t *probe)
{
    probe[0] = 0x32465342;
    probe[1] = lifecycle.epoch;
    probe[2] = 0;
    probe[3] = esp_rom_crc32_le(0, (const uint8_t *)probe, 12);
}

static void file_sign(uint32_t *words, size_t size)
{
    words[size / 4 - 1] = esp_rom_crc32_le(0, (const uint8_t *)words, size - 4);
}

static const uint8_t *file_exchange(const uint32_t *words, size_t size)
{
    const uint8_t *next = NULL;
    assert(bmc_files_spi_done((const uint8_t *)words, size * 8, &next));
    return next;
}

static void fast_file_worker(void)
{
    delay_hook = NULL;
    uint32_t message[7] = {0};
    file_probe(message);
    message[3] ^= 1;
    assert(!file_exchange(message, 16));
    file_probe(message);
    message[1]++;
    file_sign(message, 16);
    assert(!file_exchange(message, 16));
    file_probe(message);
    const uint32_t *request = (const uint32_t *)file_exchange(message, 16);
    assert(request && request[0] == 0x32465342 && request[1] == lifecycle.epoch);
    uint32_t id = request[2];
    assert(id && request[3] == 8 && request[4] == id);
    assert(!memcmp(request + 5, "read", 4));
    assert(request[6] == esp_rom_crc32_le(0, (const uint8_t *)request, 24));
    message[5] = 1;
    assert(!file_exchange(message, sizeof(message)));
    message[5] = 0;
    assert(file_exchange(message, sizeof(message)) == (const uint8_t *)request);
    assert(file_exchange(message, 16) == (const uint8_t *)request);

    message[0] = 0x32525342;
    message[2] = message[4] = id;
    message[3] = 8;
    memcpy(message + 5, "done", 4);
    file_sign(message, sizeof(message));
    message[6] ^= 1;
    assert(!file_exchange(message, sizeof(message)) && !completed);
    message[1]++;
    file_sign(message, sizeof(message));
    assert(!file_exchange(message, sizeof(message)) && !completed);
    message[1]--;
    message[4]++;
    file_sign(message, sizeof(message));
    assert(!file_exchange(message, sizeof(message)) && !completed);
    message[2]++;
    file_sign(message, sizeof(message));
    assert(!file_exchange(message, sizeof(message)) && !completed);
    message[2] = message[4] = id;
    message[3] = 7;
    file_sign(message, sizeof(message));
    assert(!file_exchange(message, sizeof(message)) && !completed);
    message[3] = 8;
    file_sign(message, sizeof(message));
    assert(!file_exchange(message, sizeof(message) - 4) && !completed);
    const uint8_t *next = NULL;
    assert(bmc_files_spi_done((const uint8_t *)message, sizeof(message) * 8 - 1, &next));
    assert(!next && !completed);
    assert(!file_exchange(message, sizeof(message)) && completed && !pending_length);
    assert(!file_exchange(message, sizeof(message)) && !memcmp(file_response, "done", 4));
}

static void compact_full_file_worker(void)
{
    delay_hook = NULL;
    uint32_t message[493] = {0};
    file_probe(message);
    const uint32_t *request = (const uint32_t *)file_exchange(message, 16);
    assert(request && request[3] == 1951 && request[2] == request[4]);
    for (size_t i = 20; i < 1967; ++i) assert(((const uint8_t *)request)[i] == 0x5a);
    assert(!((const uint8_t *)request)[1967]);
    assert(request[492] == esp_rom_crc32_le(0, (const uint8_t *)request, 1968));
    assert(file_exchange(message, sizeof(message)) == (const uint8_t *)request);
    message[0] = 0x32525342;
    message[2] = message[4] = request[2];
    message[3] = 1952;
    memset(message + 5, 0xa5, 1948);
    file_sign(message, sizeof(message));
    assert(!file_exchange(message, sizeof(message)) && completed);
}

static const uint8_t *cancelled_dma;
static uint8_t cancelled_frame[BMC_FILES_FRAME_SIZE];
static void cancel_dma_worker(void)
{
    delay_hook = NULL;
    uint32_t poll_frame[4];
    file_probe(poll_frame);
    cancelled_dma = file_exchange(poll_frame, sizeof(poll_frame));
    assert(cancelled_dma);
    memcpy(cancelled_frame,cancelled_dma,sizeof(cancelled_frame));
    bmc_files_cancel();
}

static void preserve_dma_worker(void)
{
    assert((const uint8_t *)pending_frame != cancelled_dma);
    assert(!memcmp(cancelled_frame,cancelled_dma,sizeof(cancelled_frame)));
    fast_file_worker();
}

static void full_file_worker(void)
{
    delay_hook = NULL;
    transact(6, lifecycle.epoch);
    assert(!response[5] && response[11] == BMC_FILES_WIRE_SIZE);
    memcpy(file_transaction, &response[24], BMC_FILES_WIRE_SIZE);
    for (unsigned i = 4; i < BMC_FILES_WIRE_SIZE; ++i) assert(file_transaction[i] == 0x5a);
    memset(file_transaction + 4, 0xa5, BMC_FILES_SIZE);
    make_frame(7, lifecycle.epoch);
    frame[5] = BMC_FILES_WIRE_SIZE;
    memcpy(&frame[24], file_transaction, BMC_FILES_WIRE_SIZE);
    sign_frame(); send_frame();
    assert(completed);
}

static uint32_t wifi_generation = 1;
uint32_t bmc_link_ready_epoch(void) { return wifi_generation; }
bool bmc_link_session_valid(uint32_t link) { return link && link == wifi_generation; }

static void test_stream_link(void)
{
    fresh();
    bmc_runtime_set_control(runtime_control);
    transact(2, lifecycle.epoch);
    bmc_files_allow(true);
    wifi_generation = 0;
    send_control("stream-open 77", lifecycle.epoch);
    assert(response[5] == 2 && !bmc_files_stream_session());
    wifi_generation = 3;
    send_control("stream-open 77", lifecycle.epoch);
    assert(!response[5] && bmc_files_stream_session() == 77);
    wifi_generation = 4;
    assert(!bmc_files_stream_session()); /* even before the cancel reaches the file lock */
    send_control("stream-open 78", lifecycle.epoch);
    assert(!response[5] && bmc_files_stream_session() == 78);
    bmc_files_cancel_link(3);
    assert(bmc_files_stream_session() == 78);
    bmc_files_cancel_link(4);
    assert(!bmc_files_stream_session());
    wifi_generation = 1;
    bmc_runtime_set_control(NULL);
    puts("network change retires old receiver immediately, delayed cancel preserves new stream");
}

static void cancel_wifi_file(void)
{
    delay_hook = NULL;
    uint8_t data[BMC_FILES_WIRE_SIZE];
    bmc_files_cancel_link(2);
    assert(bmc_files_poll(data) == 8);
    bmc_files_cancel_link(wifi_generation++);
    assert(!bmc_files_poll(data));
}

static void test_file_channel(void)
{
    fresh();
    bmc_runtime_set_control(runtime_control);
    transact(2, lifecycle.epoch);
    uint8_t reply[16]; size_t capacity = sizeof(reply);
    delay_hook = cancel_wifi_file;
    assert(bmc_files_link_call(1, (const uint8_t *)"read", 4, reply, &capacity) == ESP_ERR_INVALID_STATE);
    assert(!busy && !pending_length && wifi_generation == 2);
    assert(bmc_files_link_call(1, (const uint8_t *)"read", 4, reply, &capacity) == ESP_ERR_INVALID_STATE);
    assert(!busy && !pending_length);
    puts("stale Wi-Fi request cancelled before delivery, delayed submit rejected");
    delay_hook = file_worker;
    assert(bmc_files_call((const uint8_t *)"read", 4, reply, &capacity) == ESP_OK);
    assert(capacity == 4 && !memcmp(reply, "done", 4));
    assert(!bmc_files_reply(file_transaction, 8));
    assert(!bmc_files_poll(reply));
    capacity = sizeof(reply);
    delay_hook = fast_file_worker;
    assert(bmc_files_call((const uint8_t *)"read",4,reply,&capacity)==ESP_OK);
    assert(capacity==4 && !memcmp(reply,"done",4));
    uint8_t *view, *other;
    size_t view_size, other_size;
    delay_hook=fast_file_worker;
    assert(bmc_files_acquire((const uint8_t *)"read",4,&view,&view_size)==ESP_OK);
    assert(view_size==4 && !memcmp(view,"done",4));
    memset(view-BMC_FILES_HEADROOM,0x5a,BMC_FILES_HEADROOM);
    memset(view+BMC_FILES_SIZE,0xa5,BMC_FILES_TAILROOM);
    uint32_t repeated[2] = {serial, 0xffffffff};
    assert(bmc_files_reply((const uint8_t *)repeated, sizeof(repeated)) && !memcmp(view, "done", 4));
#if CONFIG_BMC_FAST_SPI_SLAVE
    assert(view - BMC_FILES_HEADROOM == (uint8_t *)file_frames[0] ||
           view - BMC_FILES_HEADROOM == (uint8_t *)file_frames[1]);
#endif
    assert(bmc_files_acquire((const uint8_t *)"next",4,&other,&other_size)==ESP_ERR_INVALID_STATE);
    bmc_files_cancel();
    assert(!memcmp(view,"done",4));
    assert(bmc_files_acquire((const uint8_t *)"next",4,&other,&other_size)==ESP_ERR_INVALID_STATE);
    bmc_files_release();
    delay_hook=cancel_dma_worker;
    assert(bmc_files_call((const uint8_t *)"read",4,reply,&capacity)==ESP_ERR_INVALID_STATE);
    capacity=sizeof(reply);delay_hook=preserve_dma_worker;
    assert(bmc_files_call((const uint8_t *)"read",4,reply,&capacity)==ESP_OK);
    uint8_t large_request[BMC_FILES_SIZE], large_reply[BMC_FILES_SIZE];
    memset(large_request, 0x5a, sizeof(large_request));
    capacity = sizeof(large_reply);
    delay_hook = full_file_worker;
    assert(bmc_files_call(large_request, sizeof(large_request), large_reply, &capacity) == ESP_OK);
    assert(capacity == sizeof(large_reply));
    for (unsigned i = 0; i < capacity; ++i) assert(large_reply[i] == 0xa5);
    memset(large_reply, 0, sizeof(large_reply));
    delay_hook = compact_full_file_worker;
    assert(bmc_files_call(large_request, sizeof(large_request) - 1, large_reply, &capacity) == ESP_OK);
    assert(capacity == sizeof(large_reply));
    for (unsigned i = 0; i < capacity; ++i) assert(large_reply[i] == 0xa5);
    capacity = sizeof(reply);
    assert(bmc_files_call((const uint8_t *)"read", 4, reply, &capacity) == ESP_ERR_TIMEOUT);
    assert(!bmc_files_reply(file_transaction, 8));
    delay_hook = cancel_file_worker;
    assert(bmc_files_call((const uint8_t *)"read", 4, reply, &capacity) == ESP_ERR_INVALID_STATE);
    assert(!bmc_files_poll(reply));
    bmc_runtime_set_control(NULL);
}

static uint8_t source_message[12288], sink_message[12288];
static uint32_t burst_wire[4056 / 4], test_burst_id;
static unsigned task_crc_bytes, task_crc_pieces;
static bool reset_during_crc;

static void check_task_crc(const uint8_t *data, uint32_t length)
{
    assert(!critical_depth && busy && !burst.request);
    if (length <= 20) return;
    assert(data == source_message + task_crc_bytes);
    task_crc_bytes += length;
    task_crc_pieces++;
}

static void check_fetch_crc(const uint8_t *data, uint32_t length)
{
    assert(data == (const uint8_t *)burst_wire && length == 16);
}

static void cancel_task_crc(const uint8_t *data, uint32_t length)
{
    if (length < 64) return;
    assert(data == source_message && !critical_depth && busy && !burst.request);
    crc_hook = NULL;
    uint32_t probe[4];
    file_probe(probe);
    assert(!file_exchange(probe, sizeof(probe)));
    assert(!bmc_files_reply((const uint8_t *)&serial, sizeof(serial)));
    bmc_files_release();
    assert(busy);
    if (reset_during_crc) {
        bmc_files_epoch(file_epoch + 1);
        bmc_files_allow(true);
    } else {
        bmc_files_cancel();
    }
}

static size_t reply_piece(size_t total, size_t offset)
{
    size_t count = total - offset;
    if (count > 4032) count = 4032;
    size_t size = 24 + ((count + 3) & ~(size_t)3);
    memset(burst_wire, 0, sizeof(burst_wire));
    burst_wire[0] = 0x33524642;
    burst_wire[1] = lifecycle.epoch;
    burst_wire[2] = test_burst_id;
    burst_wire[3] = total;
    burst_wire[4] = offset;
    for (size_t i = 0; i < count; ++i)
        ((uint8_t *)(burst_wire + 5))[i] = (uint8_t)((i + offset) * 37);
    file_sign(burst_wire, size);
    return size;
}

static void check_burst_ack(const uint8_t *tx, size_t accepted)
{
    const uint32_t *ack = (const uint32_t *)tx;
    assert(ack && ack[0] == 0x33414642 && ack[1] == lifecycle.epoch);
    assert(ack[2] == test_burst_id && ack[3] == accepted);
    assert(ack[4] == esp_rom_crc32_le(0, tx, 16));
    for (size_t i = 20; i < FILE_DMA_SIZE; ++i) assert(!tx[i]);
}

static void burst_worker(void)
{
    delay_hook = NULL;
    crc_hook = NULL;
    assert(task_crc_pieces == 4 && task_crc_bytes == 12287);
    uint32_t probe[5] = {0};
    file_probe(probe);
    const uint32_t *tx = (const uint32_t *)file_exchange(probe, 16);
    assert(tx && tx[0] == 0x33514642 && tx[1] == lifecycle.epoch && tx[3] == 12287);
    test_burst_id = tx[2];
    assert(test_burst_id && !bmc_files_poll((uint8_t *)probe));
    assert(file_exchange(probe, 20) == (const uint8_t *)tx);
    size_t capacity = sizeof(sink_message);
    assert(bmc_files_burst(source_message, 32, sink_message, &capacity) == ESP_ERR_INVALID_STATE);
    assert(bmc_files_call(source_message, 32, sink_message, &capacity) == ESP_ERR_INVALID_STATE);
    for (size_t offset = 0; offset < 12287;) {
        size_t count = 12287 - offset;
        if (count > 4032) count = 4032;
        size_t size = 24 + ((count + 3) & ~(size_t)3);
        assert(tx[0] == 0x33514642 && tx[2] == test_burst_id && tx[3] == 12287 && tx[4] == offset);
        assert(!memcmp(tx + 5, source_message + offset, count));
        const uint8_t *bytes = (const uint8_t *)tx;
        for (size_t i = 20 + count; i < size - 4; ++i) assert(!bytes[i]);
        assert(tx[size / 4 - 1] == esp_rom_crc32_le(0, bytes, size - 4));
        offset += count;
        memset(burst_wire, 0, sizeof(burst_wire));
        burst_wire[0] = 0x33464642;
        burst_wire[1] = lifecycle.epoch;
        burst_wire[2] = test_burst_id;
        burst_wire[3] = offset;
        file_sign(burst_wire, 20);
        crc_hook = check_fetch_crc;
        tx = (const uint32_t *)file_exchange(burst_wire, size);
        crc_hook = NULL;
    }
    assert(!tx && file_exchange(probe, 16));

    size_t size = reply_piece(12288, 4032);
    assert(!file_exchange(burst_wire, size) && !completed);
    size = reply_piece(12288, 0);
    burst_wire[2]++;
    file_sign(burst_wire, size);
    assert(!file_exchange(burst_wire, size) && !completed);
    burst_wire[2]--;
    burst_wire[1]++;
    file_sign(burst_wire, size);
    assert(!file_exchange(burst_wire, size) && !completed);
    size = reply_piece(12288, 0);
    burst_wire[size / 4 - 1] ^= 1;
    check_burst_ack(file_exchange(burst_wire, size), 4032);
    assert(!completed && burst.received == 4032);
    size = reply_piece(12288, 0);
    check_burst_ack(file_exchange(burst_wire, size), 4032);
    size = reply_piece(12287, 4032);
    assert(!file_exchange(burst_wire, size) && !completed && burst.received == 4032);
    for (size_t offset = 0; offset < 12288;) {
        size = reply_piece(12288, offset);
        size_t count = 12288 - offset;
        if (count > 4032) count = 4032;
        offset += count;
        check_burst_ack(file_exchange(burst_wire, size), offset);
        assert(completed == (offset == 12288));
    }
}

static void cancel_burst_worker(void)
{
    delay_hook = NULL;
    uint32_t probe[4];
    file_probe(probe);
    const uint32_t *active = (const uint32_t *)file_exchange(probe, sizeof(probe));
    assert(active && (active == file_frames[0] || active == file_frames[1]));
    test_burst_id = active[2];
    size_t size = reply_piece(2017, 0);
    assert(!file_exchange(burst_wire, size) && !completed && !burst.received);
    size = reply_piece(33, 0);
    ((uint8_t *)burst_wire)[53] = 1;
    file_sign(burst_wire, size);
    assert(!file_exchange(burst_wire, size) && !completed);
    bmc_files_cancel();
    size = reply_piece(33, 0);
    assert(!file_exchange(burst_wire, size) && !completed);
}

enum verify_test { REPLAY_ONCE, BAD_UNTIL_TIMEOUT, CANCEL_VERIFY, RESET_VERIFY };
static enum verify_test verify_case;
static unsigned reply_attempts;

static void only_ack_crc(const uint8_t *data, uint32_t length)
{
    assert(length == 16 && ((const uint32_t *)data)[0] == 0x33414642);
}

static void check_verify_frozen(const uint8_t *data, uint32_t length)
{
    if (length != 4032) return;
    assert(!critical_depth && data == sink_message && completed && busy);
    crc_hook = NULL;
    uint32_t probe[4];
    file_probe(probe);
    assert(!file_exchange(probe, sizeof(probe)));
    uint8_t original = sink_message[0];
    size_t size = reply_piece(4035, 0);
    ((uint8_t *)(burst_wire + 5))[0] ^= 0x9d;
    file_sign(burst_wire, size);
    check_burst_ack(file_exchange(burst_wire, size), 4035);
    assert(sink_message[0] == original && completed);
    if (verify_case == CANCEL_VERIFY) bmc_files_cancel();
    if (verify_case == RESET_VERIFY) {
        bmc_files_epoch(file_epoch + 1);
        bmc_files_allow(true);
    }
}

static void deferred_reply_worker(void)
{
    crc_hook = NULL;
    uint32_t probe[4];
    file_probe(probe);
    const uint32_t *request = (const uint32_t *)file_exchange(probe, sizeof(probe));
    assert(request && request[0] == 0x33514642 && request[1] == lifecycle.epoch);
    assert(request[3] == 65 && !memcmp(request + 5, source_message, 65));
    if (!reply_attempts) test_burst_id = request[2];
    assert(request[2] == test_burst_id && !completed && !burst.received);
    ++reply_attempts;
    assert(reply_attempts <= 4);
    for (size_t offset = 0; offset < 4035; offset += 4032) {
        size_t size = reply_piece(4035, offset);
        if (offset && (verify_case == BAD_UNTIL_TIMEOUT || (verify_case == REPLAY_ONCE && reply_attempts == 1)))
            burst_wire[size / 4 - 1] ^= 1;
        crc_hook = only_ack_crc;
        const uint8_t *ack = file_exchange(burst_wire, size);
        crc_hook = NULL;
        check_burst_ack(ack, offset ? 4035 : 4032);
    }
    assert(completed);
    fake_us += 2500000;
    crc_hook = check_verify_frozen;
}

static void test_deferred_integrity(void)
{
    for (verify_case = REPLAY_ONCE; verify_case <= RESET_VERIFY; ++verify_case) {
        fresh();
        transact(2, lifecycle.epoch);
        reply_attempts = 0;
        size_t capacity = sizeof(sink_message);
        int64_t start = fake_us;
        delay_hook = deferred_reply_worker;
        esp_err_t err = bmc_files_burst(source_message, 65, sink_message, &capacity);
        delay_hook = NULL;
        assert(!crc_hook && !busy && !burst.request && !burst.reply);
        if (verify_case == REPLAY_ONCE) {
            assert(err == ESP_OK && capacity == 4035 && reply_attempts == 2);
            for (size_t i = 0; i < capacity; ++i) assert(sink_message[i] == (uint8_t)(i * 37));
        } else if (verify_case == BAD_UNTIL_TIMEOUT) {
            assert(err == ESP_ERR_TIMEOUT && reply_attempts == 4 && fake_us - start == 10000000);
        } else {
            assert(err == ESP_ERR_INVALID_STATE && reply_attempts == 1);
        }
    }
}

static void test_burst_channel(void)
{
    assert(valid_cpu_buffer((void *)0x50000000, 8192));
    assert(!valid_cpu_buffer((void *)0x50000001, 8192));
    assert(valid_cpu_buffer((void *)0x3fcdfff0, 16));
    assert(!valid_cpu_buffer((void *)0x3fcdfff0, 17));
    assert(!valid_cpu_buffer((void *)0x42000000, 16));
    assert(!valid_cpu_buffer((void *)0x3c000000, 16));
    assert(!valid_cpu_buffer((void *)UINTPTR_MAX, 2));
    fresh();
    transact(2, lifecycle.epoch);
    for (size_t i = 0; i < sizeof(source_message); ++i) source_message[i] = (uint8_t)(i * 29);
    size_t capacity = sizeof(sink_message);
    assert(!bmc_files_spi_extended_tx(source_message));
    assert(!bmc_files_spi_extended_tx(NULL));
#if !CONFIG_BMC_FAST_SPI_SLAVE
    assert(sizeof(file_frames[0]) == 2052 && !bmc_files_spi_extended_tx((const uint8_t *)file_frames[0]));
    assert(bmc_files_burst(source_message, 32, sink_message, &capacity) == ESP_ERR_INVALID_SIZE);
    capacity = 32;
    assert(bmc_files_burst(source_message, 2029, sink_message, &capacity) == ESP_ERR_INVALID_SIZE);
    assert(bmc_files_burst(source_message, 2028, sink_message, &capacity) == ESP_ERR_TIMEOUT);
    return;
#endif
    assert(sizeof(file_frames[0]) == 4056 && bmc_files_spi_extended_tx((const uint8_t *)file_frames[0]));
    assert(bmc_files_burst(source_message, 100, source_message + 99, &capacity) == ESP_ERR_INVALID_ARG);
    crc_hook = check_task_crc;
    delay_hook = burst_worker;
    assert(bmc_files_burst(source_message, 12287, sink_message, &capacity) == ESP_OK);
    assert(capacity == 12288 && !busy && !burst.request && !burst.reply);
    for (size_t i = 0; i < capacity; ++i) assert(sink_message[i] == (uint8_t)(i * 37));
    size_t size = reply_piece(12288, 12096);
    check_burst_ack(file_exchange(burst_wire, size), capacity);
    capacity = 100;
    delay_hook = cancel_burst_worker;
    assert(bmc_files_burst(source_message, 64, sink_message, &capacity) == ESP_ERR_INVALID_STATE);
    assert(!burst.request && !burst.reply && !busy);
    assert(bmc_files_burst(source_message, 64, sink_message, &capacity) == ESP_ERR_TIMEOUT);
    assert(!file_exchange(burst_wire, size) && !burst.reply && !busy);
    for (unsigned reset = 0; reset < 2; ++reset) {
        reset_during_crc = reset;
        crc_hook = cancel_task_crc;
        assert(bmc_files_burst(source_message, 4097, sink_message, &capacity) == ESP_ERR_INVALID_STATE);
        assert(!crc_hook && !burst.request && !burst.reply && !busy && !critical_depth);
        uint32_t probe[4];
        file_probe(probe);
        assert(!file_exchange(probe, sizeof(probe)));
    }
    test_deferred_integrity();
}

static void test_embedded_touch(void)
{
    fresh();
    bmc_runtime_set_control(runtime_control);
    transact(8,lifecycle.epoch);
    assert(!response[5] && response[11]==1952 && ((uint8_t *)&response[24])[0]==0x42);
    make_frame(8,lifecycle.epoch);
    frame[5]=1952;
    sign_frame();
    send_frame();
    const uint32_t *r = (const void *)bmc_runtime_spi_done((const uint8_t *)zero, sizeof(zero)*8);
    assert(r && !r[5] && r[11]==48 && ((const uint8_t *)&r[24])[47]==0x75);
    transact(2,lifecycle.epoch);
    transact(8,lifecycle.epoch);
    assert(response[5] && !response[11]);
    bmc_runtime_set_control(NULL);
}

#include "bmc_hci_host.h"

int main(void)
{
    test_hci();
    test_embedded_touch();
    test_battery_status();
    test_protocol();
    test_backlight_hint();
    test_load_and_runtime();
    test_shutdown_and_reset();
    test_reset_during_ready();
    test_button();
    test_protected_rescue();
    test_usb_bridge_poweroff();
    test_wake_key();
    TestChargeHeartbeat();
    TestChargeDone();
    TestChargeHandoff();
    TestChargeBoot();
    test_failed_cut();
    test_dma_and_queue();
    test_runtime_control();
    test_stream_link();
    test_boot_uart();
    test_file_channel();
    test_burst_channel();
    puts("BMC runtime: protocol, telemetry, readiness, shutdown, button and recovery passed");
    return 0;
}
