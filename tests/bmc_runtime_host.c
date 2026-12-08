#include "bmc_runtime_stub.h"
#include "../main/bmc_files.c"
#include "../main/bmc_lifecycle.c"
#include "../main/bmc_runtime.c"

bool bmc_mainsys_enabled(void) { return mainsys; }
static bool boot_performance;
esp_err_t bmc_pm_boot(bool active) { boot_performance = active; return ESP_OK; }
static unsigned ready_marks;
void bmc_recovery_mark_app_ready(void) { ready_marks++; }
static unsigned rescue_requests;
void bmc_recovery_request_rescue(void) { rescue_requests++; }
unsigned bmc_recovery_boot_attempts(void) { return 0; }
static unsigned confirmed_boots;
static uint64_t fake_key_age_ms;
void bmc_sleep_mark_off(bool wait_release) { (void)wait_release; }
void bmc_sleep_mark_awake(void) {}
void bmc_sleep_start_key_boot(void) {}
uint64_t bmc_sleep_key_elapsed_ms(void) { return fake_key_age_ms; }
void bmc_sleep_confirm_key_boot(bool app_ready) { (void)app_ready; ++confirmed_boots; }
esp_err_t bmc_wifi_stop(void) { return stop_error; }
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
esp_err_t spl_nand_boot_slot(unsigned slot)
{
    assert(slot == CONFIG_BMC_SPL_SLOT);
    assert(uart_routed && spi_routed);
    boots++;
    bmc_runtime_reset();
    return ESP_OK;
}
bool app_ota_pending(void) { return ota_active; }
void app_ota_normal_boot(void) {}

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
    fake_core = 0;
    mainsys = true;
    ota_active = false;
    stop_error = hold_error = 0;
    cuts = holds = boots = 0;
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

static void test_protocol(void)
{
    fresh();
    assert(esp_rom_crc32_le(0, (const uint8_t *)"123456789", 9) == 0xcbf43926);
    bat_gauge_snapshot_t sample = {.valid = true, .vbat_mv = 3871, .vbat_filt_mv = 3871,
        .soc_pct = 67, .power = BAT_POWER_CHARGING, .chg = {.power_good = true}};
    bmc_runtime_battery(&sample);
    transact(1, 0);
    assert(response[4] == lifecycle.epoch && !response[5] && response[6] == 0);
    assert(response[7] == (2 | 4 | 16) && response[8] == 3871 && response[9] == 67);
    assert(!strcmp((char *)&response[16], "runtime-host-v1"));
    assert(response[10] == (uint32_t)(fake_us / 1000000));
    sample.vbat_mv = 17;
    bmc_runtime_battery(&sample);
    transact(1, 0);
    assert(!(response[7] & 2) && !response[8] && !response[9]);
    assert(response[7] & 16);
    sample.vbat_mv = 3871;
    bmc_runtime_battery(&sample);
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
    advance((unsigned)(key_boot_pressed_at + 999 - fake_us / 1000));
    release();
    assert(boots == 2 && mainsys && !fake_core && !lifecycle.armed && confirmed_boots == 1);
    assert(uart_direction == GPIO_MODE_OUTPUT && miso_direction == GPIO_MODE_INPUT_OUTPUT);
    assert(uart_routed && spi_routed);
    advance(10000);
    assert(boots == 2 && cuts == 2);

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
    transact(2, lifecycle.epoch);
    assert(!boot_performance);
    unsigned previous_marks = ready_marks;
    receive_hook = bmc_runtime_boot_seen;
    transact(2, lifecycle.epoch);
    receive_hook = NULL;
    assert(boot_seen && boot_performance && ready_marks == previous_marks);
    advance(20);
    assert(!lifecycle.armed && boot_performance);
    transact(2, lifecycle.epoch);
    assert(lifecycle.armed && !boot_performance && ready_marks == previous_marks + 1);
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

static void test_wake_key(void)
{
    fresh();
    fake_key = 0;
    fake_key_age_ms = 250;
    bmc_runtime_resume_key_boot();
    bmc_runtime_boot_seen();
    advance(1);
    transact(2, lifecycle.epoch);
    assert(lifecycle.armed);
    advance((unsigned)(key_boot_pressed_at + 998 - fake_us / 1000));
    release();
    assert(cuts == 1 && !mainsys && !confirmed_boots);

    fresh();
    fake_key = 0;
    fake_key_age_ms = 0;
    bmc_runtime_resume_key_boot();
    advance(4998);
    fake_key = 1;
    advance(1);
    advance(1);
    assert(!rescue_requests);
    advance(39);
    assert(!cuts && confirmed_boots == 1);

    fresh();
    fake_key = 0;
    fake_key_age_ms = 200;
    bmc_runtime_resume_key_boot();
    transact(2, lifecycle.epoch);
    advance(4779);
    assert(!rescue_requests && !cuts);
    advance(1);
    assert(rescue_requests == 1 && !cuts);
}

static void test_failed_cut(void)
{
    fresh();
    transact(2, lifecycle.epoch);
    stop_error = ESP_FAIL;
    transact(3, lifecycle.epoch);
    advance(300);
    assert(!cuts && !holds && mainsys && !fake_core && !lifecycle.shutdown_at);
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
    bmc_runtime_battery(&sample);
    bmc_runtime_status(status, sizeof(status));
    assert(strstr(status, "bat_valid=1 bat_mv=3871 bat_filt_mv=3860 bat_soc=67 bat_age_ms=0"));
    fake_us = 5999999;
    bmc_runtime_status(status, sizeof(status));
    assert(strstr(status, "bat_valid=1"));
    fake_us = 6000000;
    bmc_runtime_status(status, sizeof(status));
    assert(strstr(status, "bat_valid=0 bat_mv=0 bat_filt_mv=0 bat_soc=0 bat_age_ms=6000"));
    for (unsigned invalid = 0; invalid < 4; invalid++) {
        bat_gauge_snapshot_t bad = sample;
        if (invalid == 0) bad.valid = false;
        if (invalid == 1) bad.vbat_mv = 17;
        if (invalid == 2) bad.vbat_filt_mv = 4701;
        if (invalid == 3) bad.soc_pct = 101;
        bmc_runtime_battery(&bad);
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

static esp_err_t runtime_control(const char *command, char *output, size_t size)
{
    ++control_calls;
    if (!strcmp(command, "fel")) ++fel_calls;
    snprintf(output, size, "{\"state\":\"ready\"}");
    return ESP_OK;
}

static void send_control(const char *command, uint32_t epoch)
{
    make_frame(4, epoch);
    frame[5] = strlen(command);
    memcpy(&frame[24], command, frame[5]);
    sign_frame();
    send_frame();
    memcpy(response, published, sizeof(response));
}

static void test_runtime_control(void)
{
    fresh();
    bmc_runtime_set_control(runtime_control);
    control_calls = fel_calls = 0;
    send_control("wifi-ap", lifecycle.epoch);
    assert(!response[5] && control_calls == 1);
    assert(!strcmp((char *)&response[24], "{\"state\":\"ready\"}"));
    send_control("wifi-status", lifecycle.epoch - 1);
    assert(response[5] == 1 && control_calls == 1);
    send_control("fel", lifecycle.epoch);
    assert(response[5] == 2 && !fel_calls);
    ota_active = true;
    send_control("wifi-ap", lifecycle.epoch);
    assert(response[5] == 2 && control_calls == 1);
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

static void fast_file_worker(void)
{
    delay_hook = NULL;
    uint32_t message[513] = {BMC_FILES_MAGIC, 1, 0, 1};
    message[4] = lifecycle.epoch;
    message[512] = esp_rom_crc32_le(0, (const uint8_t *)message, 2048);
    const uint8_t *next = NULL;
    assert(bmc_files_spi_done((const uint8_t *)message, sizeof(message)*8, &next));
    assert(next && ((const uint32_t *)next)[5] == 8);
    assert(!memcmp(next+100,"read",4));
    uint32_t id = ((const uint32_t *)next)[2];
    message[2] = id; message[3] = 2; message[5] = 8;
    message[24] = id;
    memcpy(&message[25],"done",4);
    message[512] = esp_rom_crc32_le(0, (const uint8_t *)message, 2048);
    message[512] ^= 1;
    assert(bmc_files_spi_done((const uint8_t *)message, sizeof(message)*8, &next));
    assert(!completed && !next);
    message[512] ^= 1;
    message[4]++;
    message[512] = esp_rom_crc32_le(0, (const uint8_t *)message, 2048);
    assert(bmc_files_spi_done((const uint8_t *)message, sizeof(message)*8, &next));
    assert(!completed);
    message[4]--;
    message[512] = esp_rom_crc32_le(0, (const uint8_t *)message, 2048);
    assert(bmc_files_spi_done((const uint8_t *)message, sizeof(message)*8, &next));
    assert(completed && !next && !pending_length);
    assert(bmc_files_spi_done((const uint8_t *)message, sizeof(message)*8, &next));
    assert(!next && !memcmp(file_response,"done",4));
}

static const uint8_t *cancelled_dma;
static uint8_t cancelled_frame[BMC_FILES_FRAME_SIZE];
static void cancel_dma_worker(void)
{
    delay_hook = NULL;
    uint32_t poll_frame[513] = {BMC_FILES_MAGIC,1,0,1};
    poll_frame[4] = lifecycle.epoch;
    poll_frame[512] = esp_rom_crc32_le(0,(const uint8_t *)poll_frame,2048);
    assert(bmc_files_spi_done((const uint8_t *)poll_frame,sizeof(poll_frame)*8,&cancelled_dma));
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

static void test_file_channel(void)
{
    fresh();
    bmc_runtime_set_control(runtime_control);
    transact(2, lifecycle.epoch);
    uint8_t reply[16]; size_t capacity = sizeof(reply);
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
    capacity = sizeof(reply);
    assert(bmc_files_call((const uint8_t *)"read", 4, reply, &capacity) == ESP_ERR_TIMEOUT);
    assert(!bmc_files_reply(file_transaction, 8));
    delay_hook = cancel_file_worker;
    assert(bmc_files_call((const uint8_t *)"read", 4, reply, &capacity) == ESP_ERR_INVALID_STATE);
    assert(!bmc_files_poll(reply));
    bmc_runtime_set_control(NULL);
}

int main(void)
{
    test_battery_status();
    test_protocol();
    test_shutdown_and_reset();
    test_reset_during_ready();
    test_button();
    test_protected_rescue();
    test_wake_key();
    test_failed_cut();
    test_dma_and_queue();
    test_runtime_control();
    test_file_channel();
    puts("BMC runtime: protocol, telemetry, readiness, shutdown, button and recovery passed");
    return 0;
}
