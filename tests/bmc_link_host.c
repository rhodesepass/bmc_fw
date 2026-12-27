#include "bmc_link_stub.h"
#define malloc tracked_malloc
#define free tracked_free
#include "../main/bmc_link.c"
#undef malloc
#undef free

static unsigned scans, scan_stops, scan_clears, record_count, record_index;
static bool scan_timeout, scan_start_failure, scan_read_failure;
static wifi_ap_record_t records[8];

esp_err_t esp_wifi_scan_start(const wifi_scan_config_t *config, bool block)
{
    assert(!block && !config->channel && config->show_hidden && config->scan_time.active.max <= 35);
    ++scans;
    record_index = 0;
    if (scan_start_failure) return ESP_FAIL;
    event(NULL, WIFI_EVENT, WIFI_EVENT_STA_START, NULL);
    if (!scan_timeout) {
        wifi_event_sta_scan_done_t done = {.number = record_count};
        event(NULL, WIFI_EVENT, WIFI_EVENT_SCAN_DONE, &done);
    }
    return ESP_OK;
}
esp_err_t esp_wifi_scan_stop(void) { ++scan_stops; return ESP_OK; }
esp_err_t esp_wifi_clear_ap_list(void) { ++scan_clears; return ESP_OK; }
esp_err_t esp_wifi_scan_get_ap_record(wifi_ap_record_t *ap)
{
    assert(record_index < record_count);
    if (scan_read_failure) return ESP_FAIL;
    *ap = records[record_index++];
    return ESP_OK;
}

static void test_ap_channels(void)
{
    char response[512];
    unsigned previous = scans;
    for (unsigned i = 0; i < 3; ++i) {
        char cmd[16];
        snprintf(cmd, sizeof(cmd), "wifi-ap %u", 1 + 5 * i);
        assert(bmc_link_command(cmd, response, sizeof(response)) == ESP_OK);
        assert(ap_channel == 1 + 5 * i && scans == previous);
    }
    assert(bmc_link_command("wifi-ap 7", response, sizeof(response)) == ESP_ERR_INVALID_ARG);
    assert(bmc_link_command("wifi-ap 11 ", response, sizeof(response)) == ESP_ERR_INVALID_ARG);
    clock_ticks += pdMS_TO_TICKS(60001);
    record_count = 2;
    records[0] = (wifi_ap_record_t){.primary=2, .second=WIFI_SECOND_CHAN_ABOVE, .rssi=-36};
    records[1] = (wifi_ap_record_t){.primary=11, .rssi=-92};
    assert(bmc_link_command("wifi-ap", response, sizeof(response)) == ESP_OK);
    assert(ap_channel == 11 && scans == previous + 1);
    records[0] = (wifi_ap_record_t){.primary=11, .rssi=-40};
    assert(bmc_link_command("wifi-ap", response, sizeof(response)) == ESP_OK);
    assert(ap_channel == 11 && scans == previous + 1);
    clock_ticks += pdMS_TO_TICKS(60001);
    assert(bmc_link_command("wifi-ap", response, sizeof(response)) == ESP_OK);
    assert(ap_channel == 1 && scans == previous + 2);
    clock_ticks += pdMS_TO_TICKS(60001);
    scan_read_failure = true;
    unsigned cleared = scan_clears;
    assert(bmc_link_command("wifi-ap", response, sizeof(response)) == ESP_OK);
    assert(ap_channel == 1 && scan_clears == cleared + 1);
    scan_read_failure = false;
    clock_ticks += pdMS_TO_TICKS(60001);
    scan_start_failure = true;
    assert(bmc_link_command("wifi-ap", response, sizeof(response)) == ESP_OK && ap_channel == 1);
    scan_start_failure = false;
    clock_ticks += pdMS_TO_TICKS(60001);
    TickType_t start = clock_ticks;
    scan_timeout = true;
    assert(bmc_link_command("wifi-ap", response, sizeof(response)) == ESP_OK);
    assert(ap_channel == 1 && clock_ticks - start == pdMS_TO_TICKS(900) && scan_stops == 1);
    scan_timeout = false;
    record_count = 0;
}

static boot_logo_info_t logo_info = {.capacity=65536, .egon_len=57344};
esp_err_t boot_logo_get(boot_logo_info_t *info)
{
    *info = logo_info;
    return ESP_OK;
}
esp_err_t boot_logo_set(size_t size, boot_logo_read_cb read, void *ctx)
{
    uint8_t buf[64];
    assert(size <= sizeof(buf));
    if (!read(ctx, buf, size) || !read(ctx, NULL, 0)) return ESP_FAIL;
    logo_info.gzip_len = size;
    return ESP_OK;
}

const uint8_t html_start[] = "html";
const uint8_t html_end[] = "";
const uint8_t js_start[] = "js";
const uint8_t js_end[] = "";

static unsigned bmc_ota_calls;
static esp_err_t files_error;
static unsigned files_calls, files_fail_at, files_errno_at;
static unsigned burst_calls;
static const uint8_t *expected_read_packet;
static bool reply_leased;
static uint32_t fake_stream_session;
static uint8_t fake_stream_rx[32768];
static size_t fake_stream_rx_len;
static unsigned fake_stream_polls, fake_stream_ack_after;
static uint32_t fake_stream_ack_val;
static uint8_t leased_storage[BMC_FILES_HEADROOM + BMC_FILES_SIZE + BMC_FILES_TAILROOM];
static uint32_t cancelled_link;
void bmc_files_cancel_link(uint32_t link) { assert(link); cancelled_link = link; }
bool app_ota_pending(void) { return false; }
bool bmc_files_set_stream_session(uint32_t session) { fake_stream_session = session; return true; }
uint32_t bmc_files_stream_session(void) { return fake_stream_session; }
esp_err_t bmc_files_link_call(uint32_t link, const uint8_t *data, size_t length, uint8_t *reply, size_t *capacity)
{
    if (!bmc_link_session_valid(link)) return ESP_ERR_INVALID_STATE;
    ++files_calls;
    if (files_error || files_calls == files_fail_at) return ESP_FAIL;
    size_t copy_length = length;
    if (length >= 32 && data[6] == 3 && !data[7]) copy_length = length = 32;
    if (length >= 32 && data[6] == 2 && !data[7]) length = BMC_FILES_SIZE;
    assert(length <= *capacity);
    memset(reply, 0, length);
    memcpy(reply, data, copy_length);
    if (files_calls == files_errno_at) reply[12] = 2;
    *capacity = length;
    return ESP_OK;
}
esp_err_t bmc_files_link_acquire(uint32_t link, const uint8_t *data,size_t length,uint8_t **reply,size_t *size)
{
    if (!bmc_link_session_valid(link)) return ESP_ERR_INVALID_STATE;
    assert(!reply_leased);
    *reply=leased_storage+BMC_FILES_HEADROOM;*size=BMC_FILES_SIZE;
    esp_err_t err=bmc_files_link_call(link, data,length,*reply,size);
    if(err==ESP_OK)reply_leased=true;
    return err;
}
esp_err_t bmc_files_link_burst(uint32_t link, const uint8_t *data, size_t length, uint8_t *reply, size_t *capacity)
{
    if (!bmc_link_session_valid(link)) return ESP_ERR_INVALID_STATE;
    ++burst_calls;
    assert(length >= 32 && length <= BMC_FILES_BURST_SIZE && data != reply);
    if (stm_le32(data) == BMC_STM_MAGIC) {
        uint16_t op = data[6] | ((uint16_t)data[7] << 8);
        uint32_t sess = stm_le32(data + 8);
        uint32_t pay_len = stm_le32(data + 16);
        assert(sess == fake_stream_session && length == BMC_STM_HEADER_SIZE + pay_len);
        if (op == BMC_STM_BEGIN) {
            fake_stream_rx_len = 0;
            fake_stream_polls = 0;
        } else if (op == BMC_STM_DATA) {
            assert(fake_stream_rx_len + pay_len <= sizeof(fake_stream_rx));
            memcpy(fake_stream_rx + fake_stream_rx_len, data + BMC_STM_HEADER_SIZE, pay_len);
            fake_stream_rx_len += pay_len;
        } else if (op == BMC_STM_POLL_ACK) {
            ++fake_stream_polls;
        }
        memset(reply, 0, BMC_STM_HEADER_SIZE);
        stm_put32(reply, BMC_STM_MAGIC);
        reply[4] = 1;
        reply[6] = op; reply[7] = op >> 8;
        if ((op == BMC_STM_END || op == BMC_STM_POLL_ACK) && fake_stream_polls >= fake_stream_ack_after) {
            stm_put32(reply + 12, BMC_STM_FLAG_ACK);
            stm_put32(reply + 16, fake_stream_ack_val);
        }
        *capacity = BMC_STM_HEADER_SIZE;
        return ESP_OK;
    }
    if (expected_read_packet) {
        assert(!memcmp(data, expected_read_packet, length));
        expected_read_packet += length;
    }
    uint32_t count = 0;
    memcpy(&count, data + 24, sizeof(count));
    size_t size = 32 + (data[6] == 2 ? count : 0);
    assert(size <= *capacity);
    memcpy(reply, data, 32);
    memset(reply + 32, 0xab, size - 32);
    *capacity = size;
    return ESP_OK;
}
void bmc_files_release(void) { assert(reply_leased);reply_leased=false; }
esp_err_t bmc_ota_http(httpd_req_t *req, uint32_t epoch, uint8_t buffer[4096])
{
    assert(buffer == file_window);
    (void)req;
    assert(bmc_link_session_valid(epoch));
    ++bmc_ota_calls;
    return ESP_OK;
}

bool bmc_mainsys_enabled(void) { return power_enabled; }
static unsigned stop_calls;
static bool fail_stop;
esp_err_t bmc_wifi_stop(void)
{
    bmc_link_invalidate();
    ++stop_calls;
    return fail_stop ? ESP_FAIL : ESP_OK;
}
esp_err_t bmc_wifi_apply(esp_err_t (*apply)(void *),void *arg)
{
    assert(!power_lock_held);
    if (!power_enabled) return ESP_ERR_INVALID_STATE;
    power_lock_held = true;
    esp_err_t err = apply(arg);
    power_lock_held = false;
    return err;
}
esp_err_t bmc_debug_link_command(const char *command,char *response,size_t capacity,uint32_t epoch)
{
    if (expire_at_control) bmc_link_invalidate();
    if (!bmc_link_session_valid(epoch)) return ESP_ERR_INVALID_STATE;
    ++control_calls;
    snprintf(response,capacity,"%s: ESP_OK",command);
    return ESP_OK;
}
static app_ota_frame_t http_frame;
static bool http_in_use;
static bool fast_ota_enabled;
static unsigned fast_groups, fast_frames, fail_fast_group;
bool app_ota_fast_available(void) { return fast_ota_enabled; }
esp_err_t app_ota_fast_submit(const app_ota_frame_t *frames, size_t count, app_ota_status_t *out)
{
    assert(http_in_use && fast_ota_enabled && count && count <= 3);
    ++fast_groups;
    if (fast_groups == fail_fast_group) return ESP_ERR_TIMEOUT;
    for (size_t i = 0; i < count; ++i) {
        assert(frames[i].op == 11 && frames[i].seq == fast_frames + 1);
        ++fast_frames;
        fake_status.session = frames[i].session;
        fake_status.acknowledged_seq = frames[i].seq;
    }
    *out = fake_status;
    return ESP_OK;
}
static httpd_req_t *delayed_ack_request;
static size_t recv_offsets_at_ack[3], delayed_ack_count;
static uint32_t pending_ack_seq;
esp_err_t app_ota_http_acquire(app_ota_frame_t **frame)
{
    if (http_in_use) return ESP_ERR_INVALID_STATE;
    *frame = &http_frame;
    http_in_use = true;
    return ESP_OK;
}
void app_ota_http_release(void) { assert(http_in_use); http_in_use = false; }
esp_err_t app_ota_submit_frame(const uint8_t *data,size_t length)
{
    assert(http_in_use && data == (const uint8_t *)&http_frame);
    assert(length == APP_OTA_SIZE);
    ++submit_calls;
    if (submit_error) return submit_error;
    memcpy(submitted,data,length);
    const app_ota_frame_t *frame=(const app_ota_frame_t *)data;
    if(reject_seq && frame->seq==reject_seq)return ESP_ERR_INVALID_ARG;
    bool ack=ack_enabled && (!ack_stop_seq || frame->seq<ack_stop_seq);
    if (delayed_ack_request) {
        assert(!pending_ack_seq);
        assert(frame->seq > 0 && frame->seq <= delayed_ack_request->content_len / length);
        assert(!memcmp(data, delayed_ack_request->body + (frame->seq - 1) * length, length));
        pending_ack_seq = frame->seq;
        ack = false;
    }
    uint32_t old_ack=fake_status.session==frame->session ? fake_status.acknowledged_seq : 0;
    fake_status=(app_ota_status_t){.magic=APP_OTA_MAGIC,.session=frame->session,
        .acknowledged_seq=ack ? frame->seq : old_ack,.state=ack ? 3 : 2,.error=fake_error};
    return ESP_OK;
}
void app_ota_get_status(app_ota_status_t *out) { *out=fake_status; }
static void complete_delayed_ack(void)
{
    assert(pending_ack_seq && delayed_ack_count < 3);
    recv_offsets_at_ack[delayed_ack_count++] = delayed_ack_request->offset;
    fake_status.acknowledged_seq = pending_ack_seq;
    fake_status.state = 3;
    pending_ack_seq = 0;
}

static int ack_during_prefetch(httpd_req_t *req)
{
    if (req->offset == APP_OTA_SIZE + 127)
        complete_delayed_ack();
    return 0;
}

static int nack_during_prefetch(httpd_req_t *req)
{
    if (req->offset > APP_OTA_SIZE)
        fake_status.error = 1;
    return 0;
}

void app_ota_wait_status(uint32_t timeout_ms)
{
    assert(timeout_ms == 100);
    clock_ticks += timeout_ms;
    if (delayed_ack_request)
        complete_delayed_ack();
}

static void ap_ready(char *auth)
{
    char response[512];
    assert(bmc_link_command("wifi-ap",response,sizeof(response))==ESP_OK);
    assert(!ready && active);
    fake_ip=1;
    event(NULL,WIFI_EVENT,WIFI_EVENT_AP_START,NULL);
    assert(ready);
    snprintf(auth,40,"Bearer %s",token);
}
static httpd_req_t request(const char *uri,const char *auth,const void *body,size_t length)
{
    return (httpd_req_t){.uri=uri,.auth=auth,.body=body,.content_len=length};
}
static void decode_stream(httpd_req_t *r)
{
    assert(!strncmp(r->wire,"HTTP/1.1 200 OK\r\n",17));
    char *cursor=strstr(r->wire,"\r\n\r\n");
    assert(cursor && strstr(r->wire,"Transfer-Encoding: chunked\r\n"));
    cursor+=4;
    for(;;) {
        char *end;
        unsigned long length=strtoul(cursor,&end,16);
        assert(end!=cursor && !strncmp(end,"\r\n",2));
        cursor=end+2;
        assert(length<sizeof(r->response)-r->response_len);
        assert((size_t)(cursor-r->wire)+length+2<=r->wire_len);
        memcpy(r->response+r->response_len,cursor,length);r->response_len+=length;
        cursor+=length;assert(!strncmp(cursor,"\r\n",2));cursor+=2;
        if(!length)break;
    }
    assert((size_t)(cursor-r->wire)==r->wire_len);
}
static struct { size_t offset; unsigned timeouts; } stalls[2];
static unsigned stall_index;
static bool disconnect_during_stall;

static int stall_at(size_t offset)
{
    if (stall_index == 2 || !stalls[stall_index].timeouts || offset < stalls[stall_index].offset)
        return 0;
    clock_ticks += pdMS_TO_TICKS(5000);
    if (!--stalls[stall_index].timeouts) ++stall_index;
    if (disconnect_during_stall) bmc_link_invalidate();
    errno = EAGAIN;
    return HTTPD_SOCK_ERR_TIMEOUT;
}

static int stall_receiver(httpd_req_t *req) { return stall_at(req->offset); }
static int stall_sender(httpd_req_t *req) { return stall_at(req->wire_len); }

static unsigned trickle_calls;
static int trickle_sender(httpd_req_t *req)
{
    assert(reply_leased);
    if (!(++trickle_calls % 4)) { req->send_limit = 1; return 0; }
    clock_ticks += pdMS_TO_TICKS(5000);
    errno = EAGAIN;
    return HTTPD_SOCK_ERR_TIMEOUT;
}

static void test_send_timeouts(char *auth)
{
    static uint8_t upload[6 + 2 * FILE_HTTP_BURST_SIZE] = {2};
    for (unsigned i = 0; i < 2; ++i) {
        upload[2 + 2 * i] = FILE_HTTP_BURST_SIZE & 255;
        upload[3 + 2 * i] = FILE_HTTP_BURST_SIZE >> 8;
        upload[6 + i * FILE_HTTP_BURST_SIZE + 6] = 3;
        upload[6 + i * FILE_HTTP_BURST_SIZE + 8] = i + 1;
    }
    httpd_req_t req = request("/v1/files/batch", auth, upload, sizeof(upload));
    assert(api(&req) == ESP_OK);
    char wire[512];
    size_t wire_size = req.wire_len;
    assert(wire_size <= sizeof(wire));
    memcpy(wire, req.wire, wire_size);
    unsigned calls = burst_calls, failures = file_failure.count;
    send_hook = stall_sender;
    req = request("/v1/files/batch", auth, upload, sizeof(upload));
    req.send_limit = 32;
    stall_index = 0;
    stalls[0].offset = 32; stalls[0].timeouts = 3;
    stalls[1].offset = 96; stalls[1].timeouts = 3;
    assert(api(&req) == ESP_OK && stall_index == 2 && burst_calls == calls + 2);
    assert(file_failure.count == failures && req.wire_len == wire_size && !memcmp(req.wire, wire, wire_size));

    req = request("/v1/files/batch", auth, upload, sizeof(upload));
    req.send_limit = 32;
    stall_index = 0; stalls[0].timeouts = 5; stalls[1].timeouts = 0;
    unsigned started = clock_ticks;
    assert(api(&req) == ESP_FAIL && burst_calls == calls + 4 && clock_ticks - started == FILE_HTTP_STALL_TICKS);
    assert(!strcmp(file_failure.stage, "send") && file_failure.code == HTTPD_SOCK_ERR_TIMEOUT &&
           file_failure.socket_errno == EAGAIN && file_failure.remaining == wire_size - 32);
    assert(req.wire_len == 32 && !memcmp(req.wire, wire, 32));

    req = request("/v1/files/batch", auth, upload, sizeof(upload));
    req.send_limit = 32;
    stall_index = 0; stalls[0].timeouts = 5; disconnect_during_stall = true;
    started = clock_ticks;
    assert(api(&req) == ESP_FAIL && burst_calls == calls + 6 && clock_ticks - started == pdMS_TO_TICKS(5000));
    assert(!strcmp(file_failure.stage, "session") && req.wire_len == 32 && !memcmp(req.wire, wire, 32));
    disconnect_during_stall = false;
    ap_ready(auth);
    uint8_t input[8 + 3 * 32] = {3, 0, 32, 0, 32, 0, 32, 0};
    for (int i = 0; i < 3; ++i) {
        input[8 + i * 32 + 6] = 2;
        input[8 + i * 32 + 24] = 32;
    }
    send_hook = trickle_sender;
    req = request("/v1/files/batch", auth, input, sizeof(input));
    started = clock_ticks;
    assert(api(&req) == ESP_FAIL && clock_ticks - started == FILE_HTTP_BATCH_TICKS);
    assert(req.wire_len == 2 && !reply_leased && file_failure.socket_errno == ETIMEDOUT);
    puts("intermittent 1-byte progress: 45s batch deadline released file reply");
    send_hook = NULL;
}

static void test_recv_timeouts(char *auth)
{
    static uint8_t body[6 + 2 * 4032] = {2,0,0xc0,0x0f,0xc0,0x0f};
    body[6+6] = body[6+4032+6] = 3;
    unsigned start = burst_calls, errors = file_failure.count;
    httpd_req_t r = request("/v1/files/batch", auth, body, sizeof(body));
    r.chunk_limit = 127;
    recv_hook=stall_receiver;
    stalls[0].offset=6+4032+127; stalls[0].timeouts=3;
    stalls[1].offset=6+4032+254; stalls[1].timeouts=3;
    stall_index=0;
    assert(api(&r)==ESP_OK && stall_index==2 && burst_calls==start+2 && file_failure.count==errors);
    decode_stream(&r);
    assert(r.response_len==68);

    r=request("/v1/files/batch", auth, body, sizeof(body)); r.chunk_limit=127;
    stall_index=0; stalls[0].timeouts=5; stalls[1].timeouts=0;
    unsigned tick_start=clock_ticks;
    assert(api(&r)==ESP_FAIL && burst_calls==start+3 && clock_ticks-tick_start==pdMS_TO_TICKS(20000));
    assert(!strcmp(file_failure.stage,"recv") && file_failure.code==HTTPD_SOCK_ERR_TIMEOUT &&
           file_failure.socket_errno==EAGAIN && file_failure.remaining==r.content_len-r.offset);

    assert(!second_reserved && pipe_allocations == pipe_frees);
    puts("second-window interruption: previous reply completed before freeing both buffers");
    for(size_t i=0;i<2048;++i) body[i]=(uint8_t)i;
    r=request("/v1/benchmark",auth,body,2048); r.chunk_limit=128;
    stall_index=0; stalls[0].offset=128; stalls[0].timeouts=3; stalls[1].offset=512; stalls[1].timeouts=3;
    assert(api(&r)==ESP_OK && stall_index==2);
    char expected[80];
    snprintf(expected,sizeof(expected),"{\"bytes\":2048,\"crc32\":%lu}",(unsigned long)esp_rom_crc32_le(0,body,2048));
    assert(!strcmp(r.response,expected));
    r=request("/v1/benchmark",auth,body,2048); r.chunk_limit=128;
    stall_index=0; stalls[0].timeouts=5; stalls[1].timeouts=0;
    assert(api(&r)==ESP_OK && strstr(r.status,"400") && !strcmp(file_failure.stage,"bench_rx"));
    assert(file_failure.code==HTTPD_SOCK_ERR_TIMEOUT && file_failure.remaining==1920);
    r=request("/v1/benchmark",auth,body,2048); r.chunk_limit=128;
    stall_index=0; stalls[0].timeouts=5; disconnect_during_stall=true; tick_start=clock_ticks;
    api(&r);
    assert(clock_ticks-tick_start==pdMS_TO_TICKS(5000) && !strcmp(file_failure.stage,"session"));
    assert(strstr(r.status,"401"));
    disconnect_during_stall=false;
    recv_hook=NULL;
    ap_ready(auth);
    r=request("/v1/benchmark",auth,body,2048); r.chunk_limit=127; r.expire_after=127;
    api(&r);
    assert(r.offset==127 && strstr(r.status,"401") && file_failure.remaining==2048-127);
    ap_ready(auth);
}

static void test_large_files(const char *auth)
{
    max_allocation = 0;
    uint8_t upload[4 + FILE_HTTP_BURST_SIZE] = {1, 0, FILE_HTTP_BURST_SIZE & 255, FILE_HTTP_BURST_SIZE >> 8};
    upload[4 + 6] = 3;
    httpd_req_t test = request("/v1/files/batch", auth, upload, sizeof(upload));
    assert(api(&test) == ESP_OK);
    decode_stream(&test);
    assert(burst_calls == 1 && test.response_len == 34 && !live_allocations);

    uint8_t download[36] = {1, 0, 32, 0};
    download[4 + 6] = 2;
    uint32_t count = FILE_HTTP_BURST_SIZE - 32;
    memcpy(download + 4 + 24, &count, sizeof(count));
    test = request("/v1/files/batch", auth, download, sizeof(download));
    assert(api(&test) == ESP_OK);
    decode_stream(&test);
    assert(burst_calls == 2 && test.response_len == FILE_HTTP_BURST_SIZE + 2);
    assert((uint8_t)test.response[test.response_len - 1] == 0xab && !live_allocations);
    assert(!max_allocation);
    uint8_t long_read[4096] = {2, 0, 0xfd, 0x07, 0xfd, 0x07};
    for (unsigned i=0; i<2; ++i) {
        uint8_t *packet=long_read+6+2045*i;
        packet[6]=2;
        memcpy(packet+24, &count, sizeof(count));
    }
    fail_transient=true;
    test=request("/v1/files/batch",auth,long_read,sizeof(long_read));
    test.chunk_limit=79;
    assert(api(&test)==ESP_OK && strstr(test.status,"503") && test.offset==test.content_len);
    assert(!strcmp(file_failure.stage,"mem") && !file_failure.remaining && !live_allocations);
    fail_transient=false;
    test=request("/v1/files/batch",auth,long_read,sizeof(long_read));
    assert(api(&test)==ESP_OK && !live_allocations);
    decode_stream(&test);
    assert(test.response_len==2*(FILE_HTTP_BURST_SIZE+2));
    max_allocation=0;
    ++count;
    memcpy(download + 4 + 24, &count, sizeof(count));
    test = request("/v1/files/batch", auth, download, sizeof(download));
    assert(api(&test) == ESP_FAIL && strstr(test.status, "400") && burst_calls == 4);
    static uint8_t full[2 + 16 * (4032 + 2)] = {16};
    for (unsigned i = 0; i < 16; ++i) {
        full[2 + 2*i] = 4032 & 255; full[3 + 2*i] = 4032 >> 8;
        full[34 + 4032*i + 6] = 3;
    }
    fail_transient = true;
    for (unsigned trial = 0; trial < 32; ++trial) {
        test = request("/v1/files/batch", auth, full, sizeof(full));
        test.chunk_limit = 509; test.send_limit = 77;
        assert(api(&test) == ESP_OK && test.offset == sizeof(full));
        decode_stream(&test);
        assert(test.response_len == 16*34 && !max_allocation);
    }
    fail_transient = false;
}

static void test_long_read_list(const char *auth)
{
    enum { frames = 16, stride = 142, table_size = 2 + 2 * frames };
    uint8_t body[table_size + frames * stride] = {frames};
    for (unsigned i = 0; i < frames; ++i) {
        uint8_t *packet = body + table_size + i * stride;
        body[2 + i * 2] = stride;
        packet[6] = 2;
        packet[8] = i + 1;
        packet[16] = i;
        uint32_t count = i ? i + 37 : 4000;
        memcpy(packet + 24, &count, sizeof(count));
        packet[28] = stride - 32;
        memset(packet + 32, 'a', stride - 32);
    }
    max_allocation = 0;
    fail_transient = true;
    expected_read_packet = body + table_size;
    httpd_req_t req = request("/v1/files/batch", auth, body, sizeof(body));
    req.chunk_limit = 31;
    assert(api(&req) == ESP_OK && !max_allocation && !live_allocations);
    decode_stream(&req);
    assert(expected_read_packet == body + sizeof(body));
    expected_read_packet = NULL;

    body[sizeof(body) - 1] = 'b';
    req = request("/v1/files/batch", auth, body, sizeof(body));
    assert(api(&req) == ESP_OK && strstr(req.status, "503") && req.offset == sizeof(body));
    fail_transient = false;
    expected_read_packet = body + table_size;
    req = request("/v1/files/batch", auth, body, sizeof(body));
    assert(api(&req) == ESP_OK && max_allocation == frames * stride && !live_allocations);
    decode_stream(&req);
    assert(expected_read_packet == body + sizeof(body));
    expected_read_packet = NULL;
}
static void test_pair_endpoint(void)
{
    TickType_t saved_clock = clock_ticks;
    strcpy(pair_identity, "001122334455");
    const uint8_t first[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    bmc_pair_issue(&pairing, pairing_time(), first);
    assert(!strcmp(pairing.ticket.secret, "AAECAwQFBgcICQoLDA0ODw"));

    char body[128];
    snprintf(body, sizeof(body), " { \"ticket\":\"%s\", \"id\":\"other\" }", pairing.ticket.secret);
    httpd_req_t req = request("/v1/pair", NULL, body, strlen(body));
    req.content_type = "application/json";
    assert(pair_http(&req) == ESP_OK && strstr(req.status, "409") && strstr(req.response, "device_mismatch"));

    snprintf(body, sizeof(body), "{\"id\":\"%s\",\"ticket\":\"%s\"}", pair_identity, pairing.ticket.secret);
    req = request("/v1/pair", NULL, body, strlen(body));
    req.content_type = "application/json; charset=utf-8";
    req.chunk_limit = 7;
    assert(pair_http(&req) == ESP_OK && strstr(req.response, "\"scopes\":[\"info\",\"display\"]"));
    char access[BMC_PAIR_SECRET_SIZE], auth[40];
    const char access_prefix[] = "\"access_token\":\"";
    const char *field = strstr(req.response, access_prefix);
    assert(field);
    field += sizeof(access_prefix) - 1;
    assert(strchr(field, '"') == field + sizeof(access) - 1);
    memcpy(access, field, sizeof(access) - 1);
    access[sizeof(access) - 1] = 0;
    snprintf(auth, sizeof(auth), "Bearer %s", access);

    req = request("/v1/pair", NULL, body, strlen(body));
    req.content_type = "application/json";
    assert(pair_http(&req) == ESP_OK && strstr(req.status, "410") && strstr(req.response, "ticket_used"));
    req = request("/v1/status", auth, NULL, 0);
    assert(api(&req) == ESP_OK && req.response_len == sizeof(app_ota_status_t));
    req = request("/v1/stream/display", auth, NULL, 0);
    assert(api(&req) == ESP_OK && strstr(req.response, "display_not_open"));
    const char *restricted[] = {"/v1/control", "/v1/files", "/v1/files/batch", "/v1/channels/ota", "/v1/bmc/firmware", "/v1/boot-logo"};
    for (unsigned i = 0; i < sizeof(restricted) / sizeof(restricted[0]); ++i) {
        req = request(restricted[i], auth, NULL, 0);
        assert(api(&req) == ESP_OK && strstr(req.status, "403") && strstr(req.response, "insufficient_scope"));
    }

    const uint8_t second[16] = {42};
    bmc_pair_issue(&pairing, pairing_time(), second);
    req = request("/v1/pair", NULL, body, strlen(body));
    req.content_type = "application/json";
    assert(pair_http(&req) == ESP_OK && strstr(req.status, "403") && strstr(req.response, "invalid_ticket"));
    snprintf(body, sizeof(body), "{\"id\":\"%s\",\"ticket\":\"%s\"}", pair_identity, pairing.ticket.secret);
    clock_ticks += 1000u * BMC_PAIR_TICKET_SECONDS;
    req = request("/v1/pair", NULL, body, strlen(body));
    req.content_type = "application/json";
    assert(pair_http(&req) == ESP_OK && strstr(req.status, "410") && strstr(req.response, "ticket_expired"));
    clock_ticks += 1000u * BMC_PAIR_ACCESS_SECONDS;
    req = request("/v1/status", auth, NULL, 0);
    assert(api(&req) == ESP_OK && strstr(req.status, "401"));

    bmc_pair_request_t parsed;
    assert(!bmc_pair_parse("{\"id\":\"one\",\"id\":\"two\"}", &parsed));
    assert(!bmc_pair_parse("{\"id\":\"one\",\"ticket\":\"AAECAwQFBgcICQoLDA0ODx\"}", &parsed));
    clock_ticks = saved_clock;
    pairing = (bmc_pairing_t){0};
}

static void test_owned_hotspot(void)
{
    char response[487], first_token[sizeof(token)], first_password[sizeof(ap_password)];
    assert(bmc_link_command("wifi-stop",response,sizeof(response))==ESP_OK);
    assert(bmc_link_command("wifi-ap-owned",response,sizeof(response))==ESP_ERR_INVALID_ARG);
    assert(bmc_link_command("wifi-ap-owned 11",response,sizeof(response))==ESP_ERR_INVALID_ARG);
    assert(bmc_link_ble_command(7,"wifi-ap-owned 12",response,sizeof(response))==ESP_ERR_INVALID_ARG);
    assert(bmc_link_ble_command(7,"wifi-ap-owned 0",response,sizeof(response))==ESP_ERR_INVALID_ARG);
    assert(bmc_link_ble_command(7,"wifi-ap-owned 6 ",response,sizeof(response))==ESP_ERR_INVALID_ARG);
    assert(bmc_link_ble_command(7,"wifi-ap-owned 11",response,sizeof(response))==ESP_OK);
    assert(ap_channel == 11 && ap_limit == 1);
    fake_ip=1;
    event(NULL,WIFI_EVENT,WIFI_EVENT_AP_START,NULL);
    assert(ready && !strcmp(ssid,"ePass-0223456789ab") && ap_key_commits==1);
    uint32_t managed = bmc_link_managed_epoch(7);
    assert(managed && managed == generation && !bmc_link_managed_epoch(8));
    assert(bmc_link_ready_epoch() == managed);
    char field[48];
    snprintf(field, sizeof(field), "\"managed_epoch\":\"%08lx\"", (unsigned long)managed);
    status_json(response, sizeof(response));
    assert(strstr(response, field));
    strcpy(first_token, token);
    strcpy(first_password, ap_password);
    uint32_t epoch=generation;
    assert(!bmc_link_move_ap_owner(7, 8, true));
    display_owner = 7;
    assert(!bmc_link_move_ap_owner(6, 8, true));
    assert(bmc_link_move_ap_owner(7, 8, true));
    assert(bmc_link_managed_epoch(8) == managed && !bmc_link_managed_epoch(7));
    assert(bmc_link_display_owner() == 8 && generation == epoch && !strcmp(token, first_token));
    display_owner = 0;
    assert(bmc_link_move_ap_owner(8, 7, false) && !bmc_link_display_owner());
    assert(bmc_link_ble_command(7,"wifi-ap-owned 6",response,sizeof(response))==ESP_OK);
    assert(ap_channel == 11 && generation==epoch && !strcmp(token,first_token));
    bmc_link_poll_owner(0);
    clock_ticks+=pdMS_TO_TICKS(19000);
    bmc_link_poll_owner(8);
    assert(active);
    assert(bmc_link_ble_command(8,"wifi-ap-owned",response,sizeof(response))==ESP_OK);
    assert(bmc_link_ble_command(7,"wifi-stop-owned",response,sizeof(response))==ESP_OK && active);
    clock_ticks+=pdMS_TO_TICKS(21000);
    bmc_link_poll_owner(8);
    assert(active && generation==epoch && !strcmp(token,first_token));
    bmc_link_poll_owner(0);
    clock_ticks += pdMS_TO_TICKS(19999);
    unsigned before = stop_calls;
    fail_stop = true;
    bmc_link_poll_owner(9);
    assert(active && stop_calls == before);
    clock_ticks += pdMS_TO_TICKS(1);
    bmc_link_poll_owner(9);
    assert(!active && retry_stop && stop_calls == before + 1 && last_error == ESP_FAIL);
    fail_stop = false;
    bmc_link_poll_owner(9);
    assert(stop_calls == before + 1);
    clock_ticks += pdMS_TO_TICKS(60000);
    bmc_link_poll_owner(9);
    assert(!active && !retry_stop && stop_calls == before + 2);
    clock_ticks += pdMS_TO_TICKS(60000);
    bmc_link_poll_owner(9);
    assert(stop_calls == before + 2);
    puts("lost AP owner: failed driver stop retried exactly once after recovery");
    assert(bmc_link_ble_command(9,"wifi-ap-owned",response,sizeof(response))==ESP_OK);
    assert(!strcmp(first_password,ap_password) && !strcmp(ssid,"ePass-0223456789ab") &&
           strcmp(first_token,token) && ap_key_commits==1);
    assert(bmc_link_ble_command(9,"wifi-stop-owned",response,sizeof(response))==ESP_OK && !active);
    assert(!bmc_link_managed_epoch(9) && strstr(response, "\"managed_epoch\":\"00000000\""));
    assert(!bmc_link_ready_epoch());
    assert(bmc_link_ble_command(9,"wifi-ap-owned",response,sizeof(response))==ESP_OK);
    bmc_link_poll_owner(0);
    assert(bmc_link_command("wifi-ap",response,sizeof(response))==ESP_OK);
    clock_ticks+=pdMS_TO_TICKS(30000);
    bmc_link_poll_owner(0);
    assert(bmc_link_ble_command(9,"wifi-stop-owned",response,sizeof(response))==ESP_OK &&
           active && strcmp(first_password,ap_password) && strcmp(ssid,"ePass-0223456789ab"));
    assert(bmc_link_command("wifi-stop",response,sizeof(response))==ESP_OK && !active);
}

int main(int argc, char **argv)
{
    char response[512],auth[40],old_auth[40];
    if (argc == 2 && !strcmp(argv[1], "small-window")) {
        fail_large_reserve = true;
        ap_ready(auth);
        httpd_req_t req = request("/v1/capabilities", auth, NULL, 0);
        assert(api(&req) == ESP_OK && strstr(req.response, "\"files_burst_size\":4032"));
        uint8_t read[36] = {1, 0, 32, 0};
        read[4 + 6] = 2;
        uint32_t count = FILE_HTTP_MIN_BURST - 32;
        memcpy(read + 4 + 24, &count, sizeof(count));
        req = request("/v1/files/batch", auth, read, sizeof(read));
        assert(api(&req) == ESP_OK && burst_calls == 1);
        decode_stream(&req);
        assert(req.response_len == FILE_HTTP_MIN_BURST + 2);
        ++count;
        memcpy(read + 4 + 24, &count, sizeof(count));
        req = request("/v1/files/batch", auth, read, sizeof(read));
        assert(api(&req) == ESP_FAIL && strstr(req.status, "400") && burst_calls == 1);
        return 0;
    }
    assert(bmc_link_command("wifi-status",response,sizeof(response))==ESP_OK);
    assert(strstr(response,"\"state\":\"off\""));
    assert(strstr(response,"\"heap_free\":65536"));
    assert(strstr(response,"\"heap_largest\":32768"));
    assert(bmc_link_command("wifi-stop",response,sizeof(response))==ESP_OK);
    assert(!init_calls && !netif_init_calls);
    assert(bmc_link_command("wifi-sta 6550617373 313233",response,sizeof(response))==ESP_ERR_INVALID_ARG);
    assert(!init_calls && !netif_init_calls);
    power_enabled=false;
    assert(bmc_link_command("wifi-ap",response,sizeof(response))==ESP_ERR_INVALID_STATE);
    assert(!init_calls);
    power_enabled=true;
    init_error=ESP_ERR_NO_MEM;
    assert(bmc_link_command("wifi-ap",response,sizeof(response))==ESP_ERR_NO_MEM);
    assert(netif_created==2 && netif_destroyed==2);
    init_error=0;http_error=ESP_ERR_NO_MEM;
    assert(bmc_link_command("wifi-ap",response,sizeof(response))==ESP_ERR_NO_MEM);
    assert(netif_created==4 && netif_destroyed==4 && netif_init_calls==1);
    assert(window_allocations==1 && window_frees==1 && !file_window);
    fail_reserve=true;
    assert(bmc_link_command("wifi-ap",response,sizeof(response))==ESP_ERR_NO_MEM);
    assert(!file_window && strstr(response,"\"reserve\""));
    fail_reserve=false;
    http_error=0;
    ap_bandwidth_error=ESP_FAIL;
    assert(bmc_link_command("wifi-ap",response,sizeof(response))==ESP_FAIL);
    assert(!bmc_link_ap_active() && !active && !ready && ap_bandwidth_calls==1);
    ap_bandwidth_error=ESP_OK;
    assert(!ap_rate_calls);
    ap_rate_error=ESP_FAIL;
    assert(bmc_link_command("wifi-ap",response,sizeof(response))==ESP_FAIL);
    assert(!bmc_link_ap_active() && !active && !ready && ap_rate_calls==1);
    ap_rate_error=ESP_OK;
    assert(bmc_link_command("wifi-ap",response,sizeof(response))==ESP_OK);
    assert(bmc_link_ap_active() && ap_bandwidth_calls==3 && ap_rate_calls==2);
    assert(active && !ready && !strstr(response,"http://"));
    assert(file_window && file_window==reserved_window && window_allocations==2 && window_frees==1);
    assert(session_open && session_open(server,42)==ESP_OK && socket_option_calls==1);
    socket_option_error=-1;
    assert(session_open(server,42)==ESP_FAIL && socket_option_calls==2);
    socket_option_error=0;
    fake_ip=0;event(NULL,WIFI_EVENT,WIFI_EVENT_AP_START,NULL);assert(!ready);
    fake_ip=1;event(NULL,WIFI_EVENT,WIFI_EVENT_AP_START,NULL);assert(ready);
    test_pair_endpoint();
    snprintf(auth,sizeof(auth),"Bearer %s",token);
    httpd_req_t r=request("/v1/control",NULL,"ota",3);api(&r);
    assert(strstr(r.status,"401") && !control_calls);
    r=request("/v1/bmc/firmware",NULL,NULL,0);api(&r);
    assert(strstr(r.status,"401") && !bmc_ota_calls);
    r=request("/v1/bmc/firmware",auth,NULL,0);api(&r);
    assert(bmc_ota_calls==1);
    r=request("/v1/control","Bearer 00000000000000000000000000000000","ota",3);api(&r);
    assert(strstr(r.status,"401") && !control_calls);
    r=request("/v1/control",auth,"ota",3);api(&r);
    assert(control_calls==1 && !strncmp(r.response,"OK ",3));
    r=request("/v1/control",auth,"wifi-stop",9);api(&r);
    assert(strstr(r.status,"400") && control_calls==1);
    r=request("/v1/control",auth,"ota\0boot",8);api(&r);
    assert(strstr(r.status,"400") && control_calls==1);
    r=request("/v1/channels/assets",auth,"x",1);api(&r);
    assert(strstr(r.status,"501"));
    r=request("/v1/capabilities",auth,NULL,0);api(&r);
    assert(strstr(r.response,"\"files_burst_size\":7168"));
    assert(strstr(r.response,"\"display_stream\":true"));
    assert(strstr(r.response,"\"assets\":false"));
    assert(strstr(r.response,"\"files\":true"));
    assert(strstr(r.response,"\"devinfo\":true") && strstr(r.response,"\"reload_assets\":true"));

    /* Display stream endpoint: 409 when closed, 101 + ping-pong STM1 + 4B presented ACK when open. */
    r=request("/v1/stream/display",auth,NULL,0);api(&r);
    assert(strstr(r.status,"409") && strstr(r.response,"display_not_open"));
    fake_stream_session = 77;
    uint8_t busy_probe[32] = {0};
    r=request("/v1/files",auth,busy_probe,sizeof(busy_probe));api(&r);
    assert(strstr(r.status,"409") && strstr(r.response,"stream_busy"));
    static uint8_t stream_sample[16000];
    for (size_t i = 0; i < sizeof(stream_sample); ++i) stream_sample[i] = (uint8_t)(i * 13 + 7);
    fake_stream_in = stream_sample;
    fake_stream_in_len = sizeof(stream_sample);
    fake_stream_in_pos = 0;
    fake_stream_chunk = 5000;
    fake_stream_out_len = 0;
    fake_stream_ack_after = 2;
    fake_stream_ack_val = 300;
    const uint8_t test_ticket_random[16] = {1}, test_token_random[16] = {2};
    bmc_pair_issue(&pairing, pairing_time(), test_ticket_random);
    bmc_pair_request_t test_pair;
    strcpy(test_pair.id, pair_identity);
    strcpy(test_pair.ticket, pairing.ticket.secret);
    char scoped_token[BMC_PAIR_SECRET_SIZE], scoped_bearer[40];
    assert(bmc_pair_redeem(&pairing, pairing_time(), pair_identity, &test_pair,
                           test_token_random, scoped_token) == BMC_PAIR_OK);
    snprintf(scoped_bearer, sizeof(scoped_bearer), "Bearer %s", scoped_token);
    r=request("/v1/stream/display",scoped_bearer,NULL,0);
    assert(api(&r) == ESP_FAIL);
    assert(strstr(r.wire, "HTTP/1.1 101 Switching Protocols\r\n"));
    assert(fake_stream_rx_len == sizeof(stream_sample) &&
           !memcmp(fake_stream_rx, stream_sample, sizeof(stream_sample)));
    assert(fake_stream_polls == 2 && fake_stream_out_len == 4 && stm_le32(fake_stream_out) == 300);
    assert(!second_reserved && pipe_allocations == pipe_frees);
    fake_stream_session = 0;
    burst_calls = pipe_allocations = pipe_frees = 0;
    r=request("/v1/files",NULL,NULL,0);r.origin="https://epm.iccmc.cc";r.request_method="POST";options(&r);
    assert(strstr(r.status,"204") && !strcmp(r.cors,r.origin));
    assert(!strcmp(r.cors_methods,"POST") && strstr(r.cors_headers,"Authorization") && strstr(r.cors_headers,"Content-Type"));
    r=request("/v1/files",NULL,NULL,0);r.origin="https://epm.iccmc.cc.evil.test";r.request_method="POST";options(&r);
    assert(strstr(r.status,"403") && !*r.cors);
    r=request("/v1/capabilities",auth,NULL,0);r.origin="http://localhost:3000";r.request_method="POST";options(&r);
    assert(strstr(r.status,"405"));
    r=request("/v1/capabilities",NULL,NULL,0);r.origin="https://epm.iccmc.cc";api(&r);
    assert(strstr(r.status,"401") && !strcmp(r.cors,r.origin));
    r=request("/v1/capabilities",auth,NULL,0);r.origin="https://untrusted.test";api(&r);
    assert(strstr(r.status,"403") && !*r.cors);
    uint8_t file_packet[BMC_FILES_SIZE];
    memset(file_packet, 0xa5, sizeof(file_packet));
    r=request("/v1/files",auth,file_packet,sizeof(file_packet));api(&r);
    assert(r.response_len==sizeof(file_packet) && !memcmp(r.response,file_packet,sizeof(file_packet)));
    r=request("/v1/files",auth,file_packet,31);api(&r);
    assert(strstr(r.status,"400"));
    r=request("/v1/files",auth,file_packet,sizeof(file_packet)+1);api(&r);
    assert(strstr(r.status,"400"));
    r=request("/v1/files",NULL,file_packet,32);api(&r);
    assert(strstr(r.status,"401"));
    files_error=ESP_FAIL;
    r=request("/v1/files",auth,file_packet,32);api(&r);
    assert(strstr(r.status,"504") && strstr(r.response,"file_result_unknown"));
    files_error=ESP_OK;
    assert(!max_allocation && !live_allocations);
    max_allocation=0;
    uint8_t file_batch[70] = {2,0,32,0,32};
    file_batch[12]=file_batch[44]=3;
    files_calls=0;
    r=request("/v1/files/batch",auth,file_batch,sizeof(file_batch));api(&r);
    assert(files_calls==2 && r.response_len==68 && r.response[0]==32 && r.response[34]==32);
    files_calls=0;
    file_batch[4]=31;
    r=request("/v1/files/batch",auth,file_batch,sizeof(file_batch));api(&r);
    assert(strstr(r.status,"400") && !files_calls);
    file_batch[4]=32;
    files_fail_at=2;
    r=request("/v1/files/batch",auth,file_batch,sizeof(file_batch));api(&r);
    assert(files_calls==2 && r.response_len==36 && !r.response[34] && !r.response[35]);
    files_fail_at=0; files_calls=0; files_errno_at=1;
    r=request("/v1/files/batch",auth,file_batch,sizeof(file_batch));api(&r);
    assert(files_calls==1 && r.response_len==34 && r.response[14]==2);
    files_errno_at=0; files_calls=0; files_fail_at=1;
    r=request("/v1/files/batch",auth,file_batch,sizeof(file_batch));api(&r);
    assert(r.response_len==2 && !r.response[0] && !r.response[1] && files_calls==1);
    files_fail_at=0;
    assert(!live_allocations);
    uint8_t full_batch[2+16*(BMC_FILES_SIZE+2)]={16};
    for(unsigned i=0;i<16;++i) {
        full_batch[2+i*2]=BMC_FILES_SIZE & 255;
        full_batch[3+i*2]=BMC_FILES_SIZE >> 8;
        full_batch[34+i*BMC_FILES_SIZE+6]=3;
    }
    files_calls=0;
    r=request("/v1/files/batch",auth,full_batch,sizeof(full_batch));r.chunk_limit=127;api(&r);
    assert(files_calls==16 && r.response_len==16*34);
    assert(!max_allocation && !live_allocations);
    files_calls=0;
    r=request("/v1/files/batch",auth,full_batch,sizeof(full_batch));r.cutoff=34+BMC_FILES_SIZE+17;api(&r);
    assert(files_calls==1 && r.response_len==0);
    assert(!strcmp(file_failure.stage,"recv") && file_failure.code==-1 && file_failure.socket_errno==EAGAIN);
    assert(file_failure.remaining==r.content_len-r.cutoff);
    files_calls=0;
    r=request("/v1/files/batch",auth,full_batch,sizeof(full_batch));r.expire_after=34+BMC_FILES_SIZE;api(&r);
    assert(files_calls==0 && r.response_len==2 && !r.response[0] && !r.response[1]);
    ap_ready(auth);
    uint8_t read_batch[138]={4,0,32,0,32,0,32,0,32};
    for(unsigned i=0;i<4;++i)read_batch[10+i*32+6]=2;
    files_calls=0;
    r=request("/v1/files/batch",auth,read_batch,sizeof(read_batch));r.origin="https://epm.iccmc.cc";api(&r);decode_stream(&r);
    assert(strstr(r.wire,"Access-Control-Allow-Origin: https://epm.iccmc.cc\r\nVary: Origin\r\n"));
    assert(files_calls==4 && r.response_len==4*(BMC_FILES_SIZE+2));
    assert(max_allocation<=4096 && !live_allocations);
    files_calls=0;files_fail_at=2;
    r=request("/v1/files/batch",auth,read_batch,sizeof(read_batch));api(&r);decode_stream(&r);
    assert(files_calls==2 && r.response_len==BMC_FILES_SIZE+4 && !live_allocations);
    files_fail_at=0;
    uint8_t read_window[546]={16};
    for(unsigned i=0;i<16;++i) {
        read_window[2+i*2]=32;
        read_window[34+i*32+6]=2;
    }
    files_calls=0;
    r=request("/v1/files/batch",auth,read_window,sizeof(read_window));r.chunk_limit=7;r.send_limit=19;api(&r);decode_stream(&r);
    assert(files_calls==16 && r.response_len==16*(BMC_FILES_SIZE+2) && !live_allocations && !reply_leased);
    files_calls=0;
    r=request("/v1/files/batch",auth,read_window,sizeof(read_window));r.send_limit=19;r.send_fail_after=150;
    assert(api(&r)==ESP_FAIL && files_calls==1 && r.wire_len==150 && !live_allocations && !reply_leased);
    assert(!strcmp(file_failure.stage,"send") && file_failure.socket_errno==ECONNRESET && file_failure.remaining);
    status_json(response,sizeof(response));
    assert(strstr(response,"\"file_io\":[") && strstr(response,"\"send\""));
    max_allocation=0;
    app_ota_frame_t frame={.magic=APP_OTA_MAGIC,.session=17,.seq=3};
    r=request("/v1/channels/ota",auth,&frame,sizeof(frame));api(&r);
    assert(r.response_len==32 && submit_calls==1 && !memcmp(submitted,&frame,sizeof(frame)));
    r=request("/v1/channels/ota",auth,&frame,sizeof(frame));api(&r);
    assert(r.response_len==32 && submit_calls==2);
    submit_error=ESP_ERR_INVALID_ARG;
    r=request("/v1/channels/ota",auth,&frame,sizeof(frame));api(&r);
    assert(strstr(r.status,"409"));submit_error=0;
    fake_error=1;r=request("/v1/channels/ota",auth,&frame,sizeof(frame));api(&r);
    assert(strstr(r.status,"502"));fake_error=0;
    ack_enabled=false;r=request("/v1/channels/ota",auth,&frame,sizeof(frame));api(&r);
    assert(strstr(r.status,"504"));ack_enabled=true;
    test_large_files(auth);
    test_long_read_list(auth);
    test_recv_timeouts(auth);
    test_send_timeouts(auth);
    max_allocation = 0;
    app_ota_frame_t batch[16];
    for(unsigned i=0;i<16;++i)batch[i]=(app_ota_frame_t){.magic=APP_OTA_MAGIC,.session=42,.seq=i+1};
    fast_ota_enabled = true;
    r = request("/v1/capabilities", auth, NULL, 0);
    api(&r);
    assert(strstr(r.response, "\"ota_fast_batch\":128"));
    static app_ota_frame_t large_ota[OTA_HTTP_FAST_BATCH];
    for (unsigned i = 0; i < OTA_HTTP_FAST_BATCH; ++i)
        large_ota[i] = (app_ota_frame_t){.op=11, .session=42, .seq=i+1};
    r = request("/v1/channels/ota", auth, large_ota, sizeof(large_ota));
    r.chunk_limit = 173;
    api(&r);
    assert(r.response_len == sizeof(fake_status) && fast_frames == OTA_HTTP_FAST_BATCH && !http_in_use);
    r = request("/v1/channels/ota", auth, large_ota, sizeof(large_ota) + APP_OTA_SIZE);
    api(&r);
    assert(strstr(r.status, "413") && !http_in_use);
    fast_frames = fast_groups = 0;
    r = request("/v1/channels/ota", auth, large_ota, APP_OTA_SIZE);
    api(&r);
    assert(r.response_len == sizeof(fake_status) && fast_frames == 1 && fast_groups == 1 && !http_in_use);
    fast_frames = fast_groups = 0;
    for (unsigned i = 0; i < 16; ++i) batch[i].op = 11;
    r = request("/v1/channels/ota", auth, batch, sizeof(batch));
    r.chunk_limit = 293;
    api(&r);
    assert(r.response_len == sizeof(fake_status) && fast_frames == 16 && !http_in_use);
    assert(fast_groups == (FILE_HTTP_WINDOW(file_burst_size) >= 3 * APP_OTA_SIZE ? 6u : 8u));
    fast_frames = fast_groups = 0;
    fail_fast_group = 2;
    r = request("/v1/channels/ota", auth, batch, sizeof(batch));
    api(&r);
    assert(strstr(r.status, "504") && fast_groups == 2 && fast_frames >= 2 && fast_frames <= 3 && !http_in_use);
    fast_ota_enabled = false;
    r=request("/v1/channels/ota",auth,batch,sizeof(batch));r.chunk_limit=127;api(&r);
    assert(r.response_len==32 && fake_status.acknowledged_seq==16 && !max_allocation && !live_allocations && !http_in_use);
    r = request("/v1/channels/ota", auth, batch, 3 * APP_OTA_SIZE);
    r.chunk_limit = 127;
    delayed_ack_request = &r;
    api(&r);
    delayed_ack_request = NULL;
    app_ota_status_t final_ack;
    assert(r.response_len == sizeof(final_ack) && delayed_ack_count == 3 && !http_in_use);
    memcpy(&final_ack, r.response, sizeof(final_ack));
    assert(final_ack.session == 42 && final_ack.acknowledged_seq == 3);
    assert(recv_offsets_at_ack[0] == 2 * APP_OTA_SIZE);
    assert(recv_offsets_at_ack[1] == 3 * APP_OTA_SIZE && recv_offsets_at_ack[2] == 3 * APP_OTA_SIZE);
    memset(batch[1].payload, 0x5a, sizeof(batch[1].payload));
    delayed_ack_count = 0;
    delayed_ack_request = &r;
    r = request("/v1/channels/ota", auth, batch, 3 * APP_OTA_SIZE);
    r.chunk_limit = 127;
    recv_hook = ack_during_prefetch;
    api(&r);
    recv_hook = NULL;
    assert(delayed_ack_count == 3 && recv_offsets_at_ack[0] == APP_OTA_SIZE + 127);
    assert(r.response_len == sizeof(final_ack) && !http_in_use);
    delayed_ack_count = 0;
    r = request("/v1/channels/ota", auth, batch, 3 * APP_OTA_SIZE);
    r.cutoff = APP_OTA_SIZE + 99;
    api(&r);
    delayed_ack_request = NULL;
    assert(strstr(r.status, "400") && delayed_ack_count == 1 && !http_in_use);
    assert(fake_status.acknowledged_seq == 1 && recv_offsets_at_ack[0] == r.cutoff);
    unsigned before_nack = submit_calls;
    ack_enabled = false;
    recv_hook = nack_during_prefetch;
    r = request("/v1/channels/ota", auth, batch, 3 * APP_OTA_SIZE);
    r.chunk_limit = 127;
    api(&r);
    recv_hook = NULL;
    ack_enabled = true;
    assert(strstr(r.status, "502") && submit_calls == before_nack + 1 && !http_in_use);
    assert(r.offset > APP_OTA_SIZE && r.offset < 2 * APP_OTA_SIZE);
    r=request("/v1/channels/ota",auth,batch,APP_OTA_SIZE+1);api(&r);assert(strstr(r.status,"413"));
    r=request("/v1/channels/ota",auth,batch,17*APP_OTA_SIZE);api(&r);assert(strstr(r.status,"413"));
    r=request("/v1/channels/ota",auth,batch,0);api(&r);assert(strstr(r.status,"413"));
    batch[1].session=43;
    r=request("/v1/channels/ota",auth,batch,3*APP_OTA_SIZE);api(&r);
    assert(strstr(r.status,"409") && fake_status.acknowledged_seq==1);batch[1].session=42;
    batch[1].seq=3;
    r=request("/v1/channels/ota",auth,batch,3*APP_OTA_SIZE);api(&r);
    assert(strstr(r.status,"409") && fake_status.acknowledged_seq==1);batch[1].seq=2;
    r=request("/v1/channels/ota",auth,batch,3*APP_OTA_SIZE);r.cutoff=APP_OTA_SIZE+99;api(&r);
    assert(strstr(r.status,"400") && fake_status.acknowledged_seq==1 && !live_allocations);
    reject_seq=2;r=request("/v1/channels/ota",auth,batch,3*APP_OTA_SIZE);api(&r);
    assert(strstr(r.status,"409") && fake_status.acknowledged_seq==1);reject_seq=0;
    ack_stop_seq=2;r=request("/v1/channels/ota",auth,batch,3*APP_OTA_SIZE);api(&r);
    assert(strstr(r.status,"504") && fake_status.acknowledged_seq==1 && r.offset==3*APP_OTA_SIZE);ack_stop_seq=0;
    r=request("/v1/status",auth,NULL,0);api(&r);
    app_ota_status_t acknowledged;memcpy(&acknowledged,r.response,sizeof(acknowledged));assert(acknowledged.acknowledged_seq==1);
    r=request("/v1/channels/ota",auth,batch+1,2*APP_OTA_SIZE);api(&r);
    assert(r.response_len==32 && fake_status.acknowledged_seq==3 && !live_allocations);
    r=request("/v1/channels/ota",auth,batch,3*APP_OTA_SIZE);r.expire_after=2*APP_OTA_SIZE;api(&r);
    assert(strstr(r.status,"401") && fake_status.acknowledged_seq==1);ap_ready(auth);
    static uint8_t benchmark_data[256*1024];
    r=request("/v1/boot-logo",NULL,benchmark_data,32);r.method=HTTP_PUT;api(&r);
    assert(strstr(r.status,"401") && !logo_info.gzip_len);
    r=request("/v1/boot-logo",auth,benchmark_data,32);r.method=HTTP_PUT;api(&r);
    assert(logo_info.gzip_len==32 && strstr(r.response,"\"source\":\"custom\""));
    r=request("/v1/boot-logo",auth,NULL,0);r.method=HTTP_GET;api(&r);
    assert(strstr(r.response,"\"gzip_len\":32"));
    r=request("/v1/boot-logo",auth,NULL,0);r.method=HTTP_DELETE;api(&r);
    assert(!logo_info.gzip_len && strstr(r.response,"\"source\":\"default\""));
    for(unsigned i=0;i<sizeof(benchmark_data);++i)benchmark_data[i]=(uint8_t)i;
    unsigned unchanged_submits=submit_calls;
    r=request("/v1/benchmark",NULL,benchmark_data,9);api(&r);assert(strstr(r.status,"401"));
    r=request("/v1/benchmark",auth,"123456789",9);r.chunk_limit=2;api(&r);
    assert(!strcmp(r.response,"{\"bytes\":9,\"crc32\":3421780262}"));
    r=request("/v1/benchmark",auth,benchmark_data,sizeof(benchmark_data));r.chunk_limit=397;api(&r);
    assert(!strcmp(r.response,"{\"bytes\":262144,\"crc32\":3348152310}"));
    r=request("/v1/benchmark",auth,benchmark_data,0);api(&r);assert(strstr(r.status,"413"));
    r=request("/v1/benchmark",auth,benchmark_data,sizeof(benchmark_data)+1);api(&r);assert(strstr(r.status,"413"));
    r=request("/v1/benchmark",auth,benchmark_data,4096);r.cutoff=1100;api(&r);assert(strstr(r.status,"400"));
    r=request("/v1/benchmark",auth,benchmark_data,4096);r.expire_after=1024;api(&r);assert(strstr(r.status,"401"));
    assert(submit_calls==unchanged_submits && !live_allocations);ap_ready(auth);
    unsigned before=submit_calls;
    r=request("/v1/channels/ota",auth,&frame,sizeof(frame));r.expire_on_recv=1;api(&r);
    assert(strstr(r.status,"401") && submit_calls==before);
    ap_ready(auth);
    r=request("/v1/control",auth,"ota",3);r.expire_on_recv=1;api(&r);
    assert(strstr(r.status,"401") && control_calls==1);
    ap_ready(auth);expire_at_control=true;
    r=request("/v1/control",auth,"ota",3);api(&r);
    assert(strstr(r.status,"409") && control_calls==1);expire_at_control=false;
    ap_ready(auth);memcpy(old_auth,auth,sizeof(auth));
    assert(bmc_link_command("wifi-stop",response,sizeof(response))==ESP_OK);
    r=request("/v1/status",old_auth,NULL,0);api(&r);assert(strstr(r.status,"401"));
    assert(file_window == reserved_window && window_allocations == 2 && window_frees == 1);
    assert(pipe_allocations > 0 && pipe_allocations == pipe_frees && !second_reserved);
    ap_ready(auth);assert(strcmp(auth,old_auth));
    r=request("/v1/status",old_auth,NULL,0);api(&r);assert(strstr(r.status,"401"));
    unsigned previous_bandwidth_calls=ap_bandwidth_calls;
    unsigned previous_rate_calls=ap_rate_calls;
    assert(bmc_link_command("wifi-sta 6550617373 -",response,sizeof(response))==ESP_OK);
    assert(!bmc_link_ap_active() && ap_bandwidth_calls==previous_bandwidth_calls);
    assert(ap_rate_calls==previous_rate_calls);
    assert(active && !ready && !ap_mode);
    event(NULL,WIFI_EVENT,WIFI_EVENT_STA_START,NULL);assert(connect_calls==1 && !ready);
    ip_event_got_ip_t got={.ip_info.ip.addr=0};
    event(NULL,WIFI_EVENT,WIFI_EVENT_STA_CONNECTED,NULL);
    status_json(response,sizeof(response));assert(strstr(response,"\"sta_phase\":\"dhcp\""));
    event(NULL,IP_EVENT,IP_EVENT_STA_GOT_IP,&got);assert(!ready);
    got.ip_info.ip.addr=1;
    event(NULL,IP_EVENT,IP_EVENT_STA_GOT_IP,&got);assert(ready);
    uint32_t old_epoch = generation;
    event(NULL,IP_EVENT,IP_EVENT_STA_GOT_IP,&got);
    assert(generation == old_epoch);
    publish_address("192.168.1.42", false);
    assert(cancelled_link == old_epoch && generation != old_epoch);
    old_epoch = generation;
    wifi_event_sta_disconnected_t lost={.reason=200,.rssi=-75};
    event(NULL,WIFI_EVENT,WIFI_EVENT_STA_DISCONNECTED,&lost);assert(!ready);
    assert(cancelled_link == old_epoch && generation != old_epoch);
    puts("address change and disconnect cancelled the originating link");
    status_json(response,sizeof(response));
    assert(strstr(response,"\"disconnect_reason\":200") && strstr(response,"\"sta_phase\":\"online\""));
    bmc_link_invalidate();event(NULL,IP_EVENT,IP_EVENT_STA_GOT_IP,&got);assert(!ready);
    test_ap_channels();
    assert(connect_calls == 1);
    memset(ssid, 1, 32); ssid[32] = 0;
    active = ready = true; ap_mode = true;
    strcpy(ip, "255.255.255.255");
    memset(token, 'f', 32); token[32] = 0;
    memset(ap_password, 'f', 16); ap_password[16] = 0;
    last_error = -2147483647;
    snprintf(auth,sizeof(auth),"Bearer %s",token);
    char combine[88];
    snprintf(combine, sizeof(combine), "ota-combine %08x 5 %064x", 99, 0);
    const char *updates[] = {"ota-bmc", "ota-reboot", "ota-status", combine};
    for(unsigned i=0;i<sizeof(updates)/sizeof(updates[0]);i++) {
        const char *command=updates[i];
        unsigned old_calls=control_calls;
        r=request("/v1/control",auth,command,strlen(command));api(&r);
        assert(control_calls==old_calls+1 && !strncmp(r.response,"OK ",3));
    }
    status_json(response, 487);
    assert(strlen(response) < 487 && response[strlen(response)-1] == '}');
    puts("actual HTTP handlers, Wi-Fi events, lazy init, cleanup and token lifecycle passed");
    test_owned_hotspot();
    assert(bmc_link_command("net-ap", response, sizeof(response)) == ESP_OK);
    assert(local_owner && active && ap_limit == 2 && !strncmp(response, "lease ", 6));
    char drop[48];
    snprintf(drop, sizeof(drop), "net-drop %.32s", response + 6);
    assert(bmc_link_ble_command(1, "wifi-ap-owned", response, sizeof(response)) == ESP_ERR_INVALID_STATE);
    assert(bmc_link_command("net-sta 6162 -", response, sizeof(response)) == ESP_ERR_INVALID_STATE);
    assert(bmc_link_command("net-drop stale", response, sizeof(response)) == ESP_OK && active);
    assert(bmc_link_command(drop, response, sizeof(response)) == ESP_OK && !active);
    assert(bmc_link_command("net-sta 6162 -", response, sizeof(response)) == ESP_OK && !ap_mode);
    assert(bmc_link_command(drop, response, sizeof(response)) == ESP_OK && active);
    publish_address("192.168.1.42", false);
    assert(bmc_link_ble_command(7, "wifi-ap-owned", response, sizeof(response)) == ESP_ERR_INVALID_STATE);
    assert(active && ready && local_owner && !ap_mode);
    assert(bmc_link_ble_command(7, "wifi-use stale", response, sizeof(response)) == ESP_ERR_INVALID_STATE);
    char use[64];
    snprintf(use, sizeof(use), "wifi-use %s", token);
    assert(bmc_link_ble_command(7, use, response, sizeof(response)) == ESP_OK);
    assert(strstr(response, "\"local\":true"));
    snprintf(drop, sizeof(drop), "net-drop %s", token);
    assert(bmc_link_command(drop, response, sizeof(response)) == ESP_ERR_INVALID_STATE && active);
    assert(bmc_link_ble_command(8, "wifi-return", response, sizeof(response)) == ESP_OK && borrower == 7);
    bmc_link_poll_owner(0);
    assert(!borrower && active);
    assert(bmc_link_ble_command(7, "wifi-ap-take stale", response, sizeof(response)) == ESP_ERR_INVALID_STATE);
    assert(active && !ap_mode);
    snprintf(use, sizeof(use), "wifi-ap-take %s", token);
    fake_stream_session = 0;
    assert(bmc_link_ble_command(7, use, response, sizeof(response)) == ESP_OK && ap_mode && ap_owner == 7);
    assert(bmc_link_command(drop, response, sizeof(response)) == ESP_OK && active);
    assert(bmc_link_ble_command(7, "wifi-stop-owned", response, sizeof(response)) == ESP_OK && !active);
    return 0;
}
