#include <assert.h>
#include <stdlib.h>
#include "app_ota_stub.h"
static bool fail_staging;
static void *staging_malloc(size_t size) { return fail_staging ? NULL : malloc(size); }
#define malloc staging_malloc
#include "../main/app_ota.c"
#undef malloc
#include "../main/app_ota_wire.c"
esp_err_t spl_nand_hold(void) { mock_hold++; return ESP_OK; }
esp_err_t spl_nand_boot(bool fel) { assert(!fel); mock_slot++; return ESP_OK; }
esp_err_t bmc_mainsys_set(bool enabled) { assert(enabled); return ESP_OK; }
esp_err_t bmc_runtime_power_on(void) { return ESP_OK; }
static bool staged_bmc, committed_bmc;
static unsigned bmc_received, bmc_total, bmc_commits, bmc_reboots, bmc_attempts;
static esp_err_t bmc_end_error, bmc_commit_error;
static bool reset_during_stage_write;
esp_err_t bmc_ota_init(void) { return ESP_OK; }
esp_err_t bmc_ota_stage_begin(uint32_t total_bytes, const uint8_t hash[32])
{ (void)hash; bmc_total=total_bytes; bmc_received=0; staged_bmc=false; return ESP_OK; }
esp_err_t bmc_ota_stage_write(const uint8_t *data_bytes, size_t size_bytes)
{
    if (reset_during_stage_write) {
        app_ota_normal_boot();
        memset(outgoing, 0, sizeof(outgoing));
        assert(size_bytes == 288);
        for (size_t i = 0; i < size_bytes; ++i) assert(data_bytes[i] == (uint8_t)(i + 1));
    }
    bmc_received += size_bytes;
    return ESP_OK;
}
esp_err_t bmc_ota_stage_end(void)
{ assert(bmc_received==bmc_total); if(bmc_end_error)return bmc_end_error; staged_bmc=true; return ESP_OK; }
esp_err_t bmc_ota_stage_abort(void)
{ if(committed_bmc)return ESP_ERR_INVALID_STATE; staged_bmc=false; return ESP_OK; }
bool bmc_ota_staged(void) { return staged_bmc; }
bool bmc_ota_committed(void) { return committed_bmc; }
esp_err_t bmc_ota_commit(void)
{
    bmc_attempts++;
    if(!staged_bmc)return ESP_ERR_INVALID_STATE;
    app_ota_frame_t next={.op=10,.session=101,.seq=1,.length=40};
    uint32_t size=288,dest=7;
    memcpy(next.payload,&size,4);memcpy(next.payload+4,&dest,4);app_ota_seal(&next);
    uint8_t part[20]={0};memcpy(part+4,&next,16);
    assert(app_ota_upload(part,sizeof(part))==ESP_ERR_INVALID_STATE);
    assert(app_ota_submit_frame((const uint8_t *)&next,sizeof(next))==ESP_ERR_INVALID_STATE);
    assert(finishing && !queued && !assembled);
    assert(!mock_pending && pending);
    if (bmc_commit_error) return bmc_commit_error;
    if(!committed_bmc)bmc_commits++;
    committed_bmc=true;
    return ESP_OK;
}
esp_err_t bmc_ota_reboot(void)
{ if(!committed_bmc)return ESP_ERR_INVALID_STATE; bmc_reboots++; return ESP_OK; }
static esp_err_t upload_result(app_ota_frame_t *f)
{
    app_ota_seal(f);
    for (uint32_t off = 0; off < sizeof(*f);) {
        uint8_t fragment[20];
        size_t n = sizeof(*f) - off;
        if (n > 16) n = 16;
        memcpy(fragment, &off, 4);
        memcpy(fragment + 4, (uint8_t *)f + off, n);
        esp_err_t err = app_ota_upload(fragment, n + 4);
        if (err != ESP_OK) return err;
        off += n;
    }
    return ESP_OK;
}
static void upload(app_ota_frame_t *f)
{
    assert(upload_result(f) == ESP_OK);
}
static void ack(uint32_t seq, uint32_t consumed, uint32_t durable)
{
    app_ota_frame_t f = {.op=3, .session=42, .seq=seq, .offset=consumed, .arg=durable};
    app_ota_seal(&f); receive(&f, epoch);
}
static void enter_updater(void)
{
    app_ota_frame_t hello = {.op=1, .arg=1};
    app_ota_seal(&hello); receive(&hello, epoch);
    assert(status.stage == 0 && protocol_mode);
    hello.arg=2; app_ota_seal(&hello); receive(&hello, epoch);
    assert(status.stage == 2);
    hello.arg=1; app_ota_seal(&hello); receive(&hello, epoch);
    assert(status.stage == 2);
}

static void stage_bmc_image(bool http)
{
    char response[256];
    assert(app_ota_command("ota-bmc", response, sizeof(response)) == ESP_OK);
    assert(strstr(response, "combine=1"));
    assert(status.stage==APP_OTA_STAGE_BMC && requested && pending && local_mode);
    assert(app_ota_command("ota-finish", response, sizeof(response)) != ESP_OK);
    assert(app_ota_command("ota-reboot", response, sizeof(response)) != ESP_OK);
    app_ota_frame_t f={.op=10,.session=99,.seq=1,.length=40};
    uint32_t size=288, dest=APP_OTA_TARGET_BMC;
    memcpy(f.payload,&size,4); memcpy(f.payload+4,&dest,4); app_ota_seal(&f);
    if(http) assert(app_ota_submit_frame((const uint8_t *)&f,sizeof(f))==ESP_OK);
    else upload(&f);
    assert(queued && status.state==2 && bmc_total!=288);
    assert(app_ota_spi_done((const uint8_t *)&f, APP_OTA_SIZE*8)==NULL);
    receive_one();
    assert(!queued && status.state==3 && status.acknowledged_seq==1 && bmc_total==288);
    assert(app_ota_command("ota", response, sizeof(response))!=ESP_OK);
    f=(app_ota_frame_t){.op=11,.session=99,.seq=2,.length=288};
    app_ota_seal(&f);
    if(http) assert(app_ota_submit_frame((const uint8_t *)&f,sizeof(f))==ESP_OK);
    else upload(&f);
    receive_one();
    assert(status.consumed==288 && !status.durable && bmc_received==288);
    if(http) assert(app_ota_submit_frame((const uint8_t *)&f,sizeof(f))==ESP_OK);
    else upload(&f);
    assert(!queue_count && bmc_received==288);
    f=(app_ota_frame_t){.op=12,.session=99,.seq=3,.offset=288}; app_ota_seal(&f);
    if(http) assert(app_ota_submit_frame((const uint8_t *)&f,sizeof(f))==ESP_OK);
    else upload(&f);
    receive_one();
    assert(!bmc_commits && !bmc_reboots);
    if(bmc_end_error) assert(status.state==5 && !staged_bmc && !status.durable);
    else {
        assert(status.state==4 && status.durable==288 && staged_bmc && !committed_bmc);
        if(http) assert(app_ota_submit_frame((const uint8_t *)&f,sizeof(f))==ESP_OK);
        else upload(&f);
        assert(!queue_count);
    }
}

static void test_finish_guard(void)
{
    char msg[256];
    nvs_immediate = true;
    staged_bmc = committed_bmc = false;
    bmc_total = bmc_commits = bmc_reboots = bmc_attempts = 0;
    stage_bmc_image(false);
    const char *finish = "ota-finish";
    int holds = mock_hold;
    fail_read = 1;
    assert(app_ota_command(finish, msg, sizeof(msg)) == ESP_ERR_TIMEOUT);
    assert(mock_pending == PENDING_TAG && pending && !bmc_attempts);
    fail_write = 1;
    assert(app_ota_command(finish, msg, sizeof(msg)) == ESP_ERR_NO_MEM);
    assert(mock_pending == PENDING_TAG && pending && !bmc_attempts);
    nvs_fail_commit = true;
    assert(app_ota_command(finish, msg, sizeof(msg)) == ESP_ERR_INVALID_STATE);
    assert(mock_pending == PENDING_TAG && pending && !bmc_attempts);
    fail_remove = true;
    assert(app_ota_command(finish, msg, sizeof(msg)) == ESP_ERR_NVS_REMOVE_FAILED);
    assert(mock_pending == PENDING_TAG && pending && !bmc_attempts);
    fail_read = 2;
    assert(app_ota_command(finish, msg, sizeof(msg)) == ESP_ERR_TIMEOUT);
    assert(mock_pending == PENDING_TAG && pending && !bmc_attempts);
    puts("finish: snapshot / set / commit / remove / verification failures retained 128; slot attempts=0");

    nvs_fail_commit = true;
    fail_write = 2;
    assert(app_ota_command(finish, msg, sizeof(msg)) == ESP_ERR_INVALID_STATE);
    assert(guard_error == ESP_ERR_NO_MEM && finishing && app_ota_pending() && !mock_pending);
    assert(app_ota_command("ota-status", msg, sizeof(msg)) == ESP_OK && strstr(msg, "guard_error=3"));
    assert(app_ota_command("ota-abort", msg, sizeof(msg)) == ESP_ERR_INVALID_STATE);
    assert(app_ota_command("ota-bmc", msg, sizeof(msg)) == ESP_ERR_INVALID_STATE);
    assert(app_ota_command("ota-reboot", msg, sizeof(msg)) == ESP_ERR_INVALID_STATE);
    app_ota_frame_t *frame;
    assert(app_ota_http_acquire(&frame) == ESP_ERR_INVALID_STATE);
    fail_open = 1;
    assert(app_ota_command(finish, msg, sizeof(msg)) == ESP_ERR_TIMEOUT);
    assert(guard_error == ESP_ERR_TIMEOUT && !bmc_attempts && finishing);
    fail_read = 1;
    assert(app_ota_command(finish, msg, sizeof(msg)) == ESP_ERR_TIMEOUT);
    assert(guard_error == ESP_ERR_TIMEOUT && !bmc_attempts && finishing);
    fail_read = 2;
    assert(app_ota_command(finish, msg, sizeof(msg)) == ESP_ERR_TIMEOUT);
    assert(guard_error == ESP_ERR_TIMEOUT && !bmc_attempts && mock_pending == PENDING_TAG);
    bmc_commit_error = ESP_FAIL;
    assert(app_ota_command(finish, msg, sizeof(msg)) == ESP_FAIL);
    assert(!guard_error && !finishing && mock_pending == PENDING_TAG && pending && bmc_attempts == 1);
    fail_write = 2;
    assert(app_ota_command(finish, msg, sizeof(msg)) == ESP_FAIL);
    assert(guard_error == ESP_ERR_NO_MEM && finishing && !mock_pending && bmc_attempts == 2);
    assert(staged_bmc && status.session == 99 && mock_hold == holds && !bmc_commits);
    bmc_commit_error = ESP_OK;
    assert(app_ota_command(finish, msg, sizeof(msg)) == ESP_OK && !guard_error);
    assert(app_ota_command(finish, msg, sizeof(msg)) == ESP_OK && bmc_commits == 1 && bmc_attempts == 3);
    assert(!mock_pending && !app_ota_pending() && transaction_finished);
    assert(app_ota_command("ota-reboot", msg, sizeof(msg)) == ESP_OK && bmc_reboots == 1);
    puts("finish: failed rollback and reopens blocked writes/reboot; same session retried, one successful slot change");
    nvs_immediate = false;
}

static void test_control_fifo(void)
{
    app_ota_frame_t hello = {.op = 1, .arg = 1};
    for (unsigned bad = 0; bad < 4; ++bad) {
        memset(hello.payload, 0, sizeof(hello.payload));
        hello.length = 0;
        app_ota_seal(&hello);
        if (bad == 0) hello.crc ^= 1;
        if (bad == 1 || bad == 2) hello.payload[APP_OTA_PAYLOAD - 1] = 1;
        if (bad == 3) hello.length = 1;
        if (bad >= 2) app_ota_seal(&hello);
        app_ota_spi_done((const uint8_t *)&hello, sizeof(hello) * 8);
        receive_one();
        assert(!protocol_mode && !status.stage);
    }
    for (unsigned n = 0; n < 5; ++n) {
        hello = (app_ota_frame_t){.op = 1, .arg = n % 2 + 1};
        app_ota_seal(&hello);
        app_ota_spi_done((const uint8_t *)&hello, sizeof(hello) * 8);
        memset(&hello, 0x55, sizeof(hello));
    }
    assert(queue_count == 4 && queue_size == 44);
    for (unsigned n = 0; n < 4; ++n) {
        receive_one();
        assert(protocol_mode && status.stage == (n % 2) * 2);
    }
    assert(!queue_count);
    app_ota_normal_boot();
}

static void test_local_reset(void)
{
    char msg[128];
    app_ota_frame_t begin = {.op = 10, .session = 99, .seq = 1, .length = 40};
    uint32_t size = 288, dest = APP_OTA_TARGET_BMC;
    memcpy(begin.payload, &size, 4);
    memcpy(begin.payload + 4, &dest, 4);
    app_ota_seal(&begin);
    assert(app_ota_command("ota-bmc", msg, sizeof(msg)) == ESP_OK);
    assert(app_ota_submit_frame((uint8_t *)&begin, sizeof(begin)) == ESP_OK);
    rx_item_t old, fresh;
    assert(xQueueReceive(incoming, &old, 0));
    app_ota_normal_boot();
    assert(app_ota_command("ota-bmc", msg, sizeof(msg)) == ESP_OK);
    assert(app_ota_submit_frame((uint8_t *)&begin, sizeof(begin)) == ESP_OK);
    assert(xQueueReceive(incoming, &fresh, 0));
    assert(xQueueSend(incoming, &old, 0) && xQueueSend(incoming, &fresh, 0));
    bmc_total = 0;
    receive_one();
    assert(queued && !bmc_total);
    receive_one();
    assert(!queued && bmc_total == 288);
    app_ota_frame_t data = {.op = 11, .session = 99, .seq = 2, .length = 288};
    for (unsigned i = 0; i < data.length; ++i) data.payload[i] = (uint8_t)(i + 1);
    app_ota_seal(&data);
    assert(app_ota_submit_frame((uint8_t *)&data, sizeof(data)) == ESP_OK);
    memset(&data, 0, sizeof(data));
    reset_during_stage_write = true;
    receive_one();
    reset_during_stage_write = false;
    assert(bmc_received == 288 && !requested && !status.acknowledged_seq && !status.state);
}

static app_ota_fast_control_t fast_cmd(uint32_t op, uint32_t seq, uint32_t offset, uint32_t durable)
{
    app_ota_fast_control_t cmd = {.magic = op, .session = 42, .seq = seq, .offset = offset,
                                  .durable = durable};
    cmd.crc = app_ota_crc(&cmd, offsetof(app_ota_fast_control_t, crc));
    return cmd;
}

static const app_ota_frame_t *send_fast(app_ota_fast_control_t cmd)
{
    return (const app_ota_frame_t *)app_ota_spi_done((const uint8_t *)&cmd, sizeof(cmd) * 8);
}

static void check_fast_fetch(void)
{
    const app_ota_frame_t *frame = send_fast(fast_cmd(APP_OTA_FAST_POLL, 0, 0, 0));
    assert(frame && app_ota_valid(frame) && frame->op == APP_OTA_FAST_DATA);
    assert(frame->seq == 2 && frame->arg == 2 && frame->status == 4 && frame->payload[0] == 1);
    frame = send_fast(fast_cmd(APP_OTA_FAST_FETCH, 3, APP_OTA_PAYLOAD, 0));
    assert(frame && app_ota_valid(frame) && frame->seq == 3 && frame->payload[0] == 2);
    frame = send_fast(fast_cmd(APP_OTA_FAST_FETCH, 4, 2 * APP_OTA_PAYLOAD, 0));
    assert(frame && app_ota_valid(frame) && frame->seq == 4 && frame->length == 9 && frame->payload[0] == 3);
    assert(send_fast(fast_cmd(APP_OTA_FAST_FETCH, 4, 0, 0)) == &idle_request);
    app_ota_fast_control_t ack = fast_cmd(APP_OTA_FAST_ACK, 4, fast.end, 0);
    ack.crc ^= 1;
    send_fast(ack);
    send_fast(fast_cmd(APP_OTA_FAST_ACK, 3, fast.end, 0));
    send_fast(fast_cmd(APP_OTA_FAST_ACK, 4, fast.end - 1, 0));
    send_fast(fast_cmd(APP_OTA_FAST_ACK, 4, fast.end, 1));
    assert(status.acknowledged_seq == 1 && fast.pending);
    send_fast(fast_cmd(APP_OTA_FAST_ACK, 4, fast.end, 0));
    assert(!fast.pending && !fast.frames && status.acknowledged_seq == 4);
}

static void test_fast_ota(void)
{
    const uint32_t size = 2 * APP_OTA_PAYLOAD + 19, dest = 5;
    char msg[64];
    assert(app_ota_command("ota", msg, sizeof(msg)) == ESP_OK);
    app_ota_frame_t hello = {.op=1, .arg=2, .offset=APP_OTA_FAST_CAP};
    app_ota_seal(&hello);
    receive(&hello, epoch);
    assert(fast_capable && !app_ota_fast_available());
    receive(&hello, epoch);
    assert(fast_capable && status.stage == 2);
    app_ota_frame_t *frame;
    assert(app_ota_http_acquire(&frame) == ESP_OK);
    *frame = (app_ota_frame_t){.op=10, .session=42, .seq=1, .length=40};
    memcpy(frame->payload, &size, 4);
    memcpy(frame->payload + 4, &dest, 4);
    app_ota_seal(frame);
    assert(app_ota_submit_frame((uint8_t *)frame, sizeof(*frame)) == ESP_OK);
    ack(1, 0, 0);
    assert(app_ota_fast_available());

    app_ota_frame_t group[3];
    for (uint32_t i = 0; i < 3; ++i) {
        group[i] = (app_ota_frame_t){.op=11, .session=42, .seq=i+2, .offset=i*APP_OTA_PAYLOAD,
                                     .length=i==2 ? 9 : APP_OTA_PAYLOAD};
        memset(group[i].payload, i+1, group[i].length);
        app_ota_seal(&group[i]);
    }
    app_ota_status_t received;
    group[2].crc ^= 1;
    assert(app_ota_fast_submit(group, 3, &received) == ESP_ERR_INVALID_ARG && !fast.pending);
    group[2].crc ^= 1;
    wait_hook = check_fast_fetch;
    assert(app_ota_fast_submit(group, 3, &received) == ESP_OK);
    wait_hook = NULL;
    assert(received.consumed == size-10 && !received.durable && received.acknowledged_seq == 4);
    assert(app_ota_fast_submit(group, 3, &received) == ESP_OK);
    group[0].payload[0] ^= 1;
    app_ota_seal(group);
    assert(app_ota_fast_submit(group, 3, &received) == ESP_ERR_INVALID_ARG);

    group[0] = (app_ota_frame_t){.op=11, .session=42, .seq=5, .offset=size-10, .length=10};
    app_ota_seal(group);
    assert(app_ota_fast_submit(group, 1, &received) == ESP_ERR_TIMEOUT);
    assert(fast.pending && !fast.frames && received.acknowledged_seq == 4);
    assert(send_fast(fast_cmd(APP_OTA_FAST_POLL, 0, 0, 0)) == &idle_request);
    send_fast(fast_cmd(APP_OTA_FAST_ACK, 5, size, 0));
    assert(app_ota_fast_submit(group, 1, &received) == ESP_OK && received.consumed == size);
    *frame = (app_ota_frame_t){.op=12, .session=42, .seq=6, .offset=size};
    app_ota_seal(frame);
    assert(app_ota_submit_frame((uint8_t *)frame, sizeof(*frame)) == ESP_OK);
    ack(6, size, 0);
    assert(status.state == 4 && !completed_image);
    app_ota_http_release();
    app_ota_normal_boot();
    assert(!app_ota_fast_available());
}

static void transfer_nand(uint32_t dest, bool interrupted)
{
    char msg[256];
    uint32_t size = dest == 2 ? (128u << 10) : (256u << 10);
    assert(app_ota_command("ota", msg, sizeof(msg)) == ESP_OK);
    enter_updater();
    app_ota_frame_t f = {.op=10, .session=42, .seq=1, .length=40};
    memcpy(f.payload, &size, 4);
    memcpy(f.payload + 4, &dest, 4);
    upload(&f);
    assert(mock_pending & nand_bit(dest));
    ack(1, 0, 0);
    uint32_t sent = 0, seq = 1;
    while (sent < size) {
        uint32_t n = size - sent < 1024 ? size - sent : 1024;
        f = (app_ota_frame_t){.op=11, .session=42, .seq=++seq, .offset=sent, .length=n};
        upload(&f);
        sent += n;
        ack(seq, sent, sent & ~((128u << 10) - 1));
        if (interrupted && status.durable) return;
    }
    f = (app_ota_frame_t){.op=12, .session=42, .seq=++seq, .offset=size};
    upload(&f);
    ack(seq, size, size);
    assert(status.state == 4);
}

static void start_with_marker(bool present, uint8_t value)
{
    app_ota_normal_boot();
    assert(!guard_error && !assembly);
    transaction_finished = staged_bmc = committed_bmc = false;
    bmc_total = bmc_commits = bmc_reboots = bmc_attempts = 0;
    bmc_end_error = bmc_commit_error = ESP_OK;
    mock_hold = mock_slot = 0;
    mock_pending = value;
    mock_present = present;
    incoming = NULL;
    assert(app_ota_init() == ESP_OK);
}

static void test_prepare_guard(void)
{
    char msg[256];
    nvs_immediate = true;
    const char *commands[] = {"ota", "ota-rescue", "ota-bmc", "ota-abort"};
    const pending_record_t prior[] = {{false, 0}, {true, 0}, {true, 1}, {true, 0x85}};
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
        const char *cmd = commands[i];
        for (size_t j = 0; j < sizeof(prior) / sizeof(prior[0]); j++) {
            start_with_marker(prior[j].present, prior[j].value);
            uint8_t mask = repair_mask;
            fail_read = 1;
            assert(app_ota_command(cmd, msg, sizeof(msg)) == ESP_ERR_TIMEOUT);
            fail_write = 1;
            assert(app_ota_command(cmd, msg, sizeof(msg)) == ESP_ERR_NO_MEM);
            assert(mock_present == prior[j].present && mock_pending == prior[j].value);
            nvs_fail_commit = true;
            assert(app_ota_command(cmd, msg, sizeof(msg)) == ESP_ERR_INVALID_STATE);
            assert(mock_present == prior[j].present && mock_pending == prior[j].value);
            fail_remove = true;
            assert(app_ota_command(cmd, msg, sizeof(msg)) == ESP_ERR_NVS_REMOVE_FAILED);
            assert(mock_present == prior[j].present && mock_pending == prior[j].value);
            assert(!guard_error && app_ota_pending() == (prior[j].value != 0));
            assert(!requested && !assembly && !mock_hold && !mock_slot && repair_mask == mask);

            if (mock_pending != (PENDING_TAG | mask)) {
                nvs_fail_commit = true;
                fail_write = 2;
                assert(app_ota_command(cmd, msg, sizeof(msg)) == ESP_ERR_INVALID_STATE);
                assert(app_ota_guard_uncertain() && app_ota_pending() && guard_error == ESP_ERR_NO_MEM);
                assert(app_ota_command("ota-status", msg, sizeof(msg)) == ESP_OK);
                assert(strstr(msg, "pending=1") && strstr(msg, "guard_error=3"));
                assert(app_ota_command("ota-finish", msg, sizeof(msg)) == ESP_ERR_INVALID_STATE);
                assert(app_ota_command("ota-reboot", msg, sizeof(msg)) == ESP_ERR_INVALID_STATE);
                fail_open = 1;
                assert(app_ota_command(cmd, msg, sizeof(msg)) == ESP_ERR_TIMEOUT);
                fail_read = 1;
                assert(app_ota_command(cmd, msg, sizeof(msg)) == ESP_ERR_TIMEOUT);
                fail_read = 2;
                assert(app_ota_command(cmd, msg, sizeof(msg)) == ESP_ERR_TIMEOUT);
                assert(mock_present == prior[j].present && mock_pending == prior[j].value);
                assert(app_ota_guard_uncertain() && !requested && !assembly && !mock_hold && !mock_slot);
            }
            assert(app_ota_command(cmd, msg, sizeof(msg)) == ESP_OK);
            assert(!guard_error && mock_present && mock_pending == (PENDING_TAG | mask));
            assert(repair_mask == mask && pending && mock_hold == 1 && !bmc_attempts);
            assert(mock_slot == (i < 2) && requested == (i != 3));
        }
        printf("prepare %s: absent / zero / legacy / mask 5; snapshot, set, commit, remove, recovery and retry passed\n", cmd);
    }

    start_with_marker(true, 0);
    stage_bmc_image(true);
    char combine[96];
    snprintf(combine, sizeof(combine), "ota-combine %08x 5 %064x", 99, 0);
    const char *staged[] = {"ota-abort", "ota-bmc", combine};
    for (size_t i = 0; i < sizeof(staged) / sizeof(staged[0]); i++) {
        nvs_fail_commit = true;
        assert(app_ota_command(staged[i], msg, sizeof(msg)) == ESP_ERR_INVALID_STATE);
        assert(mock_hold == 1 && !mock_slot && staged_bmc && local_mode && status.state == 4);
    }
    assert(app_ota_command(combine, msg, sizeof(msg)) == ESP_OK && staged_bmc);
    assert(app_ota_command("ota-abort", msg, sizeof(msg)) == ESP_OK && !staged_bmc);
    puts("prepare: abort, replacement and combine errors retained staged BMC; explicit retry passed");
}

static void test_begin_guard(void)
{
    char msg[256];
    start_with_marker(true, 0);
    transfer_nand(1, false);
    assert(!repair_mask && mock_pending == 0x81);
    app_ota_frame_t f = {.op=10, .session=43, .seq=1, .length=40};
    f.payload[0] = 3;
    f.payload[4] = 3;
    nvs_fail_commit = true;
    assert(upload_result(&f) == ESP_ERR_INVALID_STATE);
    assert(!repair_mask && mock_pending == 0x81 && status.session == 42 && status.state == 4);
    assert(!queued && !ingress_busy && published == &idle_request);
    fail_remove = true;
    assert(upload_result(&f) == ESP_ERR_NVS_REMOVE_FAILED && !repair_mask && mock_pending == 0x81);
    nvs_fail_commit = true;
    fail_write = 2;
    assert(upload_result(&f) == ESP_ERR_INVALID_STATE && app_ota_guard_uncertain());
    assert(!repair_mask && mock_pending == 0x84 && !queued && !ingress_busy);
    assert(upload_result(&f) == ESP_ERR_INVALID_STATE && !app_ota_fast_available());
    assert(app_ota_command("ota-finish", msg, sizeof(msg)) == ESP_ERR_INVALID_STATE);
    fail_write = 2;
    assert(app_ota_command("ota", msg, sizeof(msg)) == ESP_ERR_NO_MEM);
    assert(mock_pending == 0x81 && !guard_error && !repair_mask && mock_hold == 1);
    upload(&f);
    assert(queued && repair_mask == 4 && mock_pending == 0x84 && published->session == 43);
    puts("NAND BEGIN: previous durable bit 1 restored, bit 4 published only after confirmed retry");

    start_with_marker(true, 0);
    assert(app_ota_command("ota-bmc", msg, sizeof(msg)) == ESP_OK);
    uint32_t size = 288;
    memcpy(f.payload, &size, 4);
    f.payload[4] = APP_OTA_TARGET_BMC;
    app_ota_seal(&f);
    assert(app_ota_submit_frame((uint8_t *)&f, sizeof(f)) == ESP_OK && queued);
    nvs_fail_commit = true;
    fail_open = 2;
    assert(app_ota_command("ota-abort", msg, sizeof(msg)) == ESP_ERR_INVALID_STATE);
    assert(guard_error == ESP_ERR_TIMEOUT && app_ota_pending());
    receive_one();
    assert(!queued && status.state == 5 && bmc_total == 0 && mock_hold == 1);
    assert(app_ota_command("ota-abort", msg, sizeof(msg)) == ESP_OK && !guard_error);
    puts("prepare: queued BMC BEGIN did not start a write while rollback was unconfirmed");
}

static void test_nand_repair(void)
{
    char msg[256];
    assert(repair_mask == 1);
    assert(app_ota_command("ota", msg, sizeof(msg)) == ESP_OK);
    enter_updater();
    app_ota_frame_t begin = {.op=10, .session=42, .seq=1, .length=40};
    begin.payload[0] = 3;
    begin.payload[4] = 1;
    app_ota_seal(&begin);
    nvs_fail_commit = true;
    assert(app_ota_submit_frame((uint8_t *)&begin, sizeof(begin)) != ESP_OK);
    assert(!queued && !ingress_busy && published == &idle_request);
    nvs_fail_commit = false;
    transfer_nand(1, true);
    assert(status.durable == 131072 && status.consumed < total);
    assert(app_ota_command("ota-abort", msg, sizeof(msg)) == ESP_OK);
    incoming = NULL;
    repair_mask = 0;
    assert(app_ota_init() == ESP_OK && repair_mask == 1);
    transfer_nand(2, false);
    assert(app_ota_command("ota-finish", msg, sizeof(msg)) != ESP_OK);
    assert(mock_pending && pending && repair_mask == 1);
    assert(app_ota_command("ota-status", msg, sizeof(msg)) == ESP_OK && strstr(msg, "repair=1"));
    transfer_nand(1, false);
    assert(app_ota_command("ota-finish", msg, sizeof(msg)) == ESP_OK && !mock_pending);

    incoming = NULL;
    mock_pending = 1;
    assert(app_ota_init() == ESP_OK && repair_mask == NAND_ALL);
    transfer_nand(1, false);
    transfer_nand(2, false);
    assert(app_ota_command("ota-finish", msg, sizeof(msg)) != ESP_OK);
    transfer_nand(3, false);
    assert(app_ota_command("ota-finish", msg, sizeof(msg)) == ESP_OK && !mock_pending);
    puts("BR-07: partial boot survived restart and rootfs END, legacy marker required full repair");
}

int main(void)
{
    char msg[256];
    assert(app_ota_crc("123456789", 9) == 0xcbf43926);
    assert(app_ota_init() == ESP_OK);
    assert(!assembly);
    fail_staging = true;
    assert(app_ota_command("ota", msg, sizeof(msg)) == ESP_ERR_NO_MEM);
    assert(!mock_hold && !mock_pending && !assembly && !requested);
    fail_staging = false;
    const char *entries[] = {"ota", "ota-rescue", "ota-bmc", "ota-abort"};
    for (size_t i = 0; i < sizeof(entries) / sizeof(entries[0]); ++i) {
        nvs_fail_commit = true;
        assert(app_ota_command(entries[i], msg, sizeof(msg)) == ESP_ERR_INVALID_STATE);
        assert(!mock_hold && !mock_slot && !pending && !mock_pending && !requested && !assembly);
    }
    nvs_fail_commit = false;
    puts("BMC-30: failed NVS commit left D1s running, no hold or boot on all OTA entries");
    test_control_fifo();
    app_ota_frame_t hello = {.op=1,.arg=2};
    app_ota_seal(&hello); hello.crc ^= 1; receive(&hello, epoch);
    assert(!protocol_mode);
    app_ota_seal(&hello); receive(&hello, epoch);
    assert(protocol_mode && published->arg == 0);
    assert(app_ota_spi_done((const uint8_t *)&hello, 8) == NULL);
    assert(!protocol_mode);
    receive(&hello, epoch);
    assert(protocol_mode);
    uint32_t old_epoch = epoch;
    app_ota_spi_reset();
    receive(&hello, old_epoch); assert(!protocol_mode);
    assert(app_ota_command("ota", msg, sizeof(msg)) == ESP_OK);
    assert(mock_pending && mock_slot && mock_hold);
    assert(app_ota_command("ota-finish", msg, sizeof(msg)) != ESP_OK);
    enter_updater();
    app_ota_frame_t begin = {.op=10,.session=42,.seq=1,.length=40};
    uint32_t size=3, dest=1;
    memcpy(begin.payload,&size,4); memcpy(begin.payload+4,&dest,4);
    upload(&begin);
    assert(status.state == 2 && status.acknowledged_seq == 0);
    uint8_t busy_fragment[5] = {0};
    assert(app_ota_upload(busy_fragment, sizeof(busy_fragment)) == ESP_ERR_INVALID_STATE);
    dma_active = published;
    const app_ota_frame_t *previous_dma = dma_active;
    ack(1,1,0); assert(queued);
    ack(1,0,0); assert(!queued && status.state == 3);
    ack(1,0,0); assert(status.state == 3);
    app_ota_frame_t data = {.op=11,.session=42,.seq=2,.length=3};
    memcpy(data.payload,"abc",3); upload(&data);
    assert(published != previous_dma);
    ack(2,3,0); assert(status.consumed == 3 && status.durable == 0);
    app_ota_frame_t end = {.op=12,.session=42,.seq=3,.offset=3};
    upload(&end); ack(3,3,0); assert(queued);
    ack(3,3,3); assert(status.state == 4 && mock_pending);
    assert(app_ota_command("ota-finish",msg,sizeof(msg)) == ESP_OK);
    assert(!mock_pending && !requested);
    assert(app_ota_command("ota-abort", msg, sizeof(msg)) == ESP_ERR_INVALID_STATE);
    assert(!mock_pending && !requested && transaction_finished);
    assert(app_ota_command("ota-rescue",msg,sizeof(msg)) == ESP_OK);
    assert(mock_slot && mock_pending);
    hello.arg=1; app_ota_seal(&hello); receive(&hello, epoch);
    app_ota_seal(&begin);
    assert(!app_ota_upload_valid(&begin,&status,0,0));
    enter_updater();
    dest=5; memcpy(begin.payload+4,&dest,4); upload(&begin); ack(1,0,0);
    upload(&data); ack(2,3,0); upload(&end); ack(3,3,0);
    assert(status.state == 4 && !completed_image);
    assert(app_ota_command("ota-finish",msg,sizeof(msg)) != ESP_OK);
    assert(app_ota_command("ota-abort",msg,sizeof(msg)) == ESP_OK);
    assert(mock_pending && !requested);
    app_ota_normal_boot(); assert(!protocol_mode && published->arg == 0);
    assert(app_ota_command("ota",msg,sizeof(msg)) == ESP_OK);
    enter_updater();
    dest=1; memcpy(begin.payload+4,&dest,4); upload(&begin);
    app_ota_frame_t error = {.op=4,.session=42,.seq=9,.status=100};
    app_ota_seal(&error); receive(&error,epoch); assert(queued);
    error.seq=1; app_ota_seal(&error); receive(&error,epoch);
    assert(status.state == 5 && status.error == 100 && !queued);
    assert(app_ota_command("ota-finish",msg,sizeof(msg)) != ESP_OK);
    assert(mock_pending);
    assert(app_ota_command("ota",msg,sizeof(msg)) == ESP_OK);
    enter_updater();
    error.session=42; error.seq=1; app_ota_seal(&error); receive(&error,epoch);
    assert(status.state == 0);
    error.session=0; error.seq=0; app_ota_seal(&error); receive(&error,epoch);
    assert(status.state == 5 && status.error == 100);
    assert(app_ota_command("ota-finish",msg,sizeof(msg)) != ESP_OK);
    assert(app_ota_command("ota",msg,sizeof(msg)) == ESP_OK);
    enter_updater(); upload(&begin); ack(1,0,0);
    error.session=42; error.seq=0; app_ota_seal(&error); receive(&error,epoch);
    assert(status.state == 3);
    error.seq=1; app_ota_seal(&error); receive(&error,epoch);
    assert(status.state == 5 && status.error == 100 && mock_pending);
    incoming = NULL; pending = false;
    assert(app_ota_init() == ESP_OK && pending);
    app_ota_status_t bounds = {.stage=2};
    size=28u*1024*1024+128*1024; dest=2;
    memcpy(begin.payload,&size,4); memcpy(begin.payload+4,&dest,4); app_ota_seal(&begin);
    assert(!app_ota_upload_valid(&begin,&bounds,0,0));
    size=128*1024+1; memcpy(begin.payload,&size,4); app_ota_seal(&begin);
    assert(!app_ota_upload_valid(&begin,&bounds,0,0));
    size=128*1024; memcpy(begin.payload,&size,4); app_ota_seal(&begin);
    assert(app_ota_upload_valid(&begin,&bounds,0,0));
    bounds.session=42;
    assert(!app_ota_upload_valid(&begin,&bounds,0,0));
    assert(app_ota_command("ota", msg, sizeof(msg)) == ESP_OK);
    hello = (app_ota_frame_t){.op=1,.arg=2};
    app_ota_seal(&hello); receive(&hello,epoch);
    begin = (app_ota_frame_t){.op=10,.session=42,.seq=1,.length=40};
    size=3; dest=5;
    memcpy(begin.payload,&size,4); memcpy(begin.payload+4,&dest,4); app_ota_seal(&begin);
    assert(app_ota_submit_frame((uint8_t *)&begin, sizeof(begin)-1) == ESP_ERR_INVALID_SIZE);
    app_ota_frame_t *leased, *second;
    uint8_t partial_ble[20] = {0};
    assert(app_ota_http_acquire(&leased)==ESP_OK && leased==assembly);
    *leased=begin;
    assert(app_ota_http_acquire(&second)==ESP_ERR_INVALID_STATE);
    assert(app_ota_upload(partial_ble,sizeof(partial_ble))==ESP_ERR_INVALID_STATE);
    assert(app_ota_submit_frame((uint8_t *)&begin,sizeof(begin))==ESP_ERR_INVALID_STATE);
    app_ota_spi_reset();
    assert(requested && app_ota_submit_frame((uint8_t *)leased, sizeof(*leased)) == ESP_ERR_INVALID_STATE);
    app_ota_normal_boot();
    assert(assembly == leased && !memcmp(leased, &begin, sizeof(begin)));
    assert(app_ota_submit_frame((uint8_t *)leased,sizeof(*leased))==ESP_ERR_INVALID_STATE);
    assert(app_ota_upload(partial_ble,sizeof(partial_ble))==ESP_ERR_INVALID_STATE);
    app_ota_http_release();
    assert(!assembly);
    assert(app_ota_command("ota",msg,sizeof(msg))==ESP_OK);
    receive(&hello,epoch);
    app_ota_frame_t corrupt=begin; corrupt.crc^=1;
    assert(app_ota_submit_frame((uint8_t *)&corrupt,sizeof(corrupt)) == ESP_ERR_INVALID_ARG);
    assert(upload_owner==UPLOAD_NONE && !ingress_busy && !queued);
    assert(app_ota_http_acquire(&leased)==ESP_OK);
    *leased=begin;
    assert(app_ota_submit_frame((uint8_t *)leased,sizeof(*leased))==ESP_OK);
    app_ota_http_release();
    /* A timed-out client can resend an identical frame still queued for the D1s. */
    assert(app_ota_http_acquire(&leased)==ESP_OK);
    leased->crc^=1;
    assert(app_ota_submit_frame((uint8_t *)leased,sizeof(*leased))==ESP_ERR_INVALID_ARG);
    *leased=begin;
    assert(app_ota_submit_frame((uint8_t *)leased,sizeof(*leased))==ESP_OK);
    app_ota_http_release();
    assert(app_ota_submit_frame((uint8_t *)&begin,sizeof(begin)) == ESP_OK);
    assert(upload_owner==UPLOAD_HTTP && queued);
    assert(app_ota_submit_frame((uint8_t *)&begin,sizeof(begin)) == ESP_OK);
    corrupt=begin; corrupt.payload[8]=1; app_ota_seal(&corrupt);
    assert(app_ota_submit_frame((uint8_t *)&corrupt,sizeof(corrupt)) == ESP_ERR_INVALID_ARG);
    assert(app_ota_upload(busy_fragment,sizeof(busy_fragment)) == ESP_ERR_INVALID_STATE);
    ack(1,0,0);
    assert(app_ota_submit_frame((uint8_t *)&begin,sizeof(begin)) == ESP_OK && !queued);
    data=(app_ota_frame_t){.op=11,.session=42,.seq=2,.length=3};
    memcpy(data.payload,"fit",3); app_ota_seal(&data);
    assert(app_ota_submit_frame((uint8_t *)&data,sizeof(data)) == ESP_OK);
    assert(app_ota_submit_frame((uint8_t *)&begin,sizeof(begin)) == ESP_ERR_INVALID_STATE);
    ack(2,3,0);
    end=(app_ota_frame_t){.op=12,.session=42,.seq=3,.offset=3}; app_ota_seal(&end);
    assert(app_ota_submit_frame((uint8_t *)&end,sizeof(end)) == ESP_OK);
    ack(3,3,0);
    assert(!completed_image && !queued);
    assert(app_ota_submit_frame((uint8_t *)&end,sizeof(end)) == ESP_OK);
    assert(app_ota_command("ota",msg,sizeof(msg)) == ESP_OK);
    hello.arg=2; app_ota_seal(&hello); receive(&hello,epoch);
    uint8_t fragment[20]={0}; memcpy(fragment+4,&begin,16);
    assert(app_ota_upload(fragment,sizeof(fragment)) == ESP_OK);
    assert(app_ota_submit_frame((uint8_t *)&begin,sizeof(begin)) == ESP_ERR_INVALID_STATE);
    assert(app_ota_command("ota",msg,sizeof(msg)) == ESP_OK);
    app_ota_seal(&hello); receive(&hello,epoch);
    *assembly=begin; ingress_busy=true;
    app_ota_status_t snapshot=status;
    uint32_t stale=epoch;
    assert(app_ota_submit_frame((uint8_t *)&begin,sizeof(begin)) == ESP_ERR_INVALID_STATE);
    app_ota_spi_reset();
    app_ota_normal_boot();
    assert(assembly && !memcmp(assembly, &begin, sizeof(begin)));
    assert(publish_assembly(&snapshot,stale,0,0,true) == ESP_ERR_INVALID_STATE);
    assert(!queued && !ingress_busy && !assembly && last_http==NULL && upload_owner==UPLOAD_NONE);
    assert(app_ota_command("ota",msg,sizeof(msg)) == ESP_OK);
    app_ota_spi_done((const uint8_t *)&hello,sizeof(hello)*8);
    assert(queue_count == 1 && queue_size==sizeof(rx_item_t));
    rx_item_t queued_item; memcpy(&queued_item,queued_slots[queue_head],sizeof(queued_item));
    assert(queued_item.generation==epoch);
    receive_one();
    assert(queue_wait==portMAX_DELAY && signal_count && status.stage==2);
    app_ota_spi_reset();
    assert(xQueueSend(incoming, &queued_item, 0));
    receive_one();assert(!protocol_mode);
    test_nand_repair();
    bounds=(app_ota_status_t){.stage=2};
    begin=(app_ota_frame_t){.op=10,.session=42,.seq=1,.length=40};
    dest=6;
    for (size=0; size<=63492; size++) {
        memcpy(begin.payload,&size,4); memcpy(begin.payload+4,&dest,4); app_ota_seal(&begin);
        assert(!app_ota_upload_valid(&begin,&bounds,0,0));
    }
    size=4; dest=7;
    memcpy(begin.payload,&size,4); memcpy(begin.payload+4,&dest,4); app_ota_seal(&begin);
    assert(!app_ota_upload_valid(&begin,&bounds,0,0));
    dest=3; memcpy(begin.payload+4,&dest,4); app_ota_seal(&begin);
    bounds.stage=1; assert(!app_ota_upload_valid(&begin,&bounds,0,0));
    for (unsigned fail=0; fail<2; fail++) {
        assert(app_ota_command("ota",msg,sizeof(msg)) == ESP_OK);
        enter_updater(); upload(&begin); ack(1,0,0);
        data=(app_ota_frame_t){.op=11,.session=42,.seq=2,.length=4};
        memcpy(data.payload,"CH32",4); upload(&data);
        ack(2,4,5); assert(queued && !status.durable);
        ack(2,4,0); assert(!queued && status.consumed==4 && !status.durable);
        assert(app_ota_command("ota-finish",msg,sizeof(msg)) != ESP_OK);
        end=(app_ota_frame_t){.op=12,.session=42,.seq=3,.offset=4}; upload(&end);
        ack(3,4,0); assert(queued && !completed_image);
        if (fail) {
            error=(app_ota_frame_t){.op=4,.session=42,.seq=3,.status=100};
            app_ota_seal(&error); receive(&error,epoch);
            assert(status.state==5 && !status.durable && !completed_image);
            assert(app_ota_command("ota-finish",msg,sizeof(msg)) != ESP_OK && mock_pending);
        } else {
            ack(3,4,4); assert(status.state==4 && status.durable==4 && completed_image);
            assert(app_ota_command("ota-finish",msg,sizeof(msg)) == ESP_OK && !mock_pending);
        }
    }
    transfer_nand(3, false);
    assert(app_ota_command("ota-finish", msg, sizeof(msg)) == ESP_OK);
    test_finish_guard();
    for(unsigned use_http=0;use_http<2;use_http++) {
        staged_bmc=committed_bmc=false; bmc_total=bmc_commits=bmc_reboots=0;
        stage_bmc_image(use_http);
        if(use_http) {
            nvs_fail_commit=true;
            assert(app_ota_command("ota-finish",msg,sizeof(msg))!=ESP_OK);
            assert(!committed_bmc && !bmc_commits && pending && mock_pending && !transaction_finished);
            assert(app_ota_command("ota-reboot",msg,sizeof(msg))!=ESP_OK);
            nvs_fail_commit=false;
            bmc_commit_error=ESP_FAIL;
            assert(app_ota_command("ota-finish",msg,sizeof(msg))==ESP_FAIL);
            assert(!committed_bmc && !bmc_commits && pending && mock_pending && !transaction_finished);
            bmc_commit_error=ESP_OK;
            puts("BMC-29: NVS failure did not select slot, selection failure restored guard");
        }
        assert(app_ota_command("ota-finish",msg,sizeof(msg))==ESP_OK);
        assert(!pending && bmc_commits==1 && !bmc_reboots && transaction_finished);
        assert(app_ota_command("ota-finish",msg,sizeof(msg))==ESP_OK && bmc_commits==1);
        assert(app_ota_command("ota-abort",msg,sizeof(msg))!=ESP_OK);
        assert(app_ota_command("ota",msg,sizeof(msg))!=ESP_OK);
        assert(app_ota_command("ota-reboot",msg,sizeof(msg))==ESP_OK && bmc_reboots==1);
    }
    staged_bmc=committed_bmc=false; bmc_total=bmc_commits=bmc_reboots=0;
    stage_bmc_image(false);
    assert(app_ota_command("ota",msg,sizeof(msg)) != ESP_OK && staged_bmc);
    assert(app_ota_command("ota-rescue",msg,sizeof(msg)) != ESP_OK && staged_bmc);
    assert(app_ota_command("ota-abort",msg,sizeof(msg)) == ESP_OK && !staged_bmc);
    transfer_nand(1, false);
    assert(app_ota_command("ota-finish",msg,sizeof(msg)) == ESP_OK && !bmc_commits);
    puts("FW-05: rejected implicit staged BMC, explicit abort + boot committed no BMC");
    for(unsigned fail=0;fail<2;fail++) {
        staged_bmc=committed_bmc=false; bmc_total=bmc_commits=bmc_reboots=0;
        stage_bmc_image(false);
        char combine[96];
        snprintf(combine, sizeof(combine), "ota-combine %08x 5 %064x", 99, 0);
        combine[19] = '2';
        assert(app_ota_command(combine,msg,sizeof(msg)) != ESP_OK);
        combine[19] = '3';
        combine[86] = '1';
        assert(app_ota_command(combine,msg,sizeof(msg)) != ESP_OK);
        combine[86] = '0';
        assert(app_ota_command(combine,msg,sizeof(msg)) == ESP_OK && staged_bmc);
        enter_updater();
        begin=(app_ota_frame_t){.op=10,.session=42,.seq=1,.length=40};
        size=3;dest=1;memcpy(begin.payload,&size,4);memcpy(begin.payload+4,&dest,4);
        upload(&begin);ack(1,0,0);
        data=(app_ota_frame_t){.op=11,.session=42,.seq=2,.length=3};upload(&data);ack(2,3,0);
        end=(app_ota_frame_t){.op=12,.session=42,.seq=3,.offset=3};upload(&end);ack(3,3,3);
        assert(app_ota_command("ota-finish",msg,sizeof(msg)) != ESP_OK && !bmc_commits);
        begin.session=43;
        app_ota_seal(&begin);
        assert(app_ota_submit_frame((uint8_t *)&begin, sizeof(begin)) != ESP_OK);
        size=4;dest=3;memcpy(begin.payload,&size,4);memcpy(begin.payload+4,&dest,4);
        upload(&begin);
        app_ota_frame_t reply={.op=3,.session=43,.seq=1};app_ota_seal(&reply);receive(&reply,epoch);
        data=(app_ota_frame_t){.op=11,.session=43,.seq=2,.length=4};upload(&data);
        reply.seq=2;reply.offset=4;app_ota_seal(&reply);receive(&reply,epoch);
        end=(app_ota_frame_t){.op=12,.session=43,.seq=3,.offset=4};upload(&end);
        reply.seq=3;reply.arg=4;
        if(fail){reply.op=4;reply.status=100;}
        app_ota_seal(&reply);receive(&reply,epoch);
        if(fail) {
            assert(app_ota_command("ota-finish",msg,sizeof(msg))!=ESP_OK);
            assert(app_ota_command("ota-reboot",msg,sizeof(msg))!=ESP_OK);
            assert(!bmc_commits && pending && staged_bmc);
            assert(app_ota_command("ota-abort",msg,sizeof(msg))==ESP_OK && !staged_bmc);
        } else {
            nvs_immediate = true;
            assert(!repair_mask && mock_pending == (PENDING_TAG | nand_bit(3)));
            nvs_fail_commit = true;
            assert(app_ota_command("ota-finish", msg, sizeof(msg)) == ESP_ERR_INVALID_STATE);
            assert(!repair_mask && mock_pending == (PENDING_TAG | nand_bit(3)) && !bmc_commits);
            bmc_commit_error = ESP_FAIL;
            assert(app_ota_command("ota-finish", msg, sizeof(msg)) == ESP_FAIL);
            assert(!repair_mask && mock_pending == (PENDING_TAG | nand_bit(3)) && !bmc_commits);
            bmc_commit_error = ESP_OK;
            puts("finish: combined END with repair=0 restored durable mask 132 after clear and slot faults");
            nvs_immediate = false;
            assert(app_ota_command("ota-finish",msg,sizeof(msg))==ESP_OK);
            assert(bmc_commits==1 && !bmc_reboots && !pending);
        }
    }
    staged_bmc=committed_bmc=false; bmc_total=bmc_commits=bmc_reboots=0;bmc_end_error=ESP_ERR_INVALID_ARG;
    stage_bmc_image(false);
    assert(app_ota_command("ota-finish",msg,sizeof(msg))!=ESP_OK && pending);
    assert(app_ota_command("ota",msg,sizeof(msg))!=ESP_OK);
    assert(app_ota_command("ota-abort",msg,sizeof(msg))==ESP_OK);
    test_local_reset();
    test_fast_ota();
    test_prepare_guard();
    test_begin_guard();
    puts("BMC local BLE/HTTP frames, duplicate ACKs, staging, mixed transactions and explicit reboot passed");
    puts("standalone touch rejection, SPL rejection, DATA durability and END success/failure passed");
    puts("HTTP full-frame credit, exact retry, ingress ownership and reset generation passed");
    puts("CRC, fragmented credit, ACK bounds, durable END, pending, rescue and abort passed");
    return 0;
}
