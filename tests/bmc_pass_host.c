#define _DEFAULT_SOURCE
#define BMC_PASS_HOST_TEST 1

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

typedef int esp_err_t;
typedef int nvs_handle_t;
typedef int *SemaphoreHandle_t;
typedef struct { size_t size; } esp_partition_t;

#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_ARG 1
#define ESP_ERR_INVALID_SIZE 2
#define ESP_ERR_INVALID_CRC 3
#define ESP_ERR_NVS_NOT_FOUND 4
#define ESP_ERR_INVALID_STATE 5
#define ESP_PARTITION_TYPE_DATA 1
#define NVS_READONLY 1
#define NVS_READWRITE 2
#define portMAX_DELAY 1000
#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGW(tag, ...) ((void)(tag))
#define ESP_LOGE(tag, ...) ((void)(tag))

static int dummy_mutex = 1;
static SemaphoreHandle_t xSemaphoreCreateMutex(void) { return &dummy_mutex; }
static int xSemaphoreTake(SemaphoreHandle_t m, unsigned t) { (void)m; (void)t; return 1; }
static int xSemaphoreGive(SemaphoreHandle_t m) { (void)m; return 1; }
static uint32_t esp_rom_crc32_le(uint32_t seed, const uint8_t *buf, size_t len)
{
    return (uint32_t)crc32(seed, buf, (uInt)len);
}

/* Simulated NVS */
static bool nvs_has_mode, nvs_has_card, nvs_has_blocked, fail_activation_write;
static uint8_t nvs_mode_val, nvs_activation;
static uint8_t nvs_card_buf[512];
static size_t nvs_card_len;
static uint8_t nvs_blocked_buf[256];
static size_t nvs_blocked_len;
static unsigned nvs_write_commits;
static uint8_t undo_blob[4100];
static size_t undo_size;
static char flash_fault;
static unsigned bad_page_reads;
static bool nvs_unavailable, storage_unavailable;
static bool fail_io(char op)
{
    if (flash_fault != op) return false;
    flash_fault = 0;
    return true;
}

static esp_err_t nvs_open(const char *ns, int mode, nvs_handle_t *out)
{
    assert(!strcmp(ns, "ble_pass"));
    if (nvs_unavailable) return ESP_FAIL;
    *out = mode;
    return ESP_OK;
}
static void nvs_close(nvs_handle_t h) { (void)h; }
static esp_err_t nvs_commit(nvs_handle_t h) { assert(h == NVS_READWRITE); ++nvs_write_commits; return ESP_OK; }
static uint8_t saved_flight, pending_clear;
static const char *fail_key;
static bool nvs_fault(const char *key)
{
    if (!fail_key || strcmp(key, fail_key)) return false;
    fail_key = NULL;
    return true;
}
static esp_err_t nvs_get_u8(nvs_handle_t h, const char *k, uint8_t *v)
{
    (void)h;
    if (!strcmp(k, "pending_clear")) { *v = pending_clear; return ESP_OK; }
    if (!strcmp(k, "flight")) { *v = saved_flight; return ESP_OK; }
    if (!strcmp(k, "activation")) { *v = nvs_activation; return ESP_OK; }
    if (!strcmp(k, "mode") && nvs_has_mode) { *v = nvs_mode_val; return ESP_OK; }
    return ESP_ERR_NVS_NOT_FOUND;
}
static esp_err_t nvs_set_u8(nvs_handle_t h, const char *k, uint8_t v)
{
    if (nvs_fault(k)) return ESP_FAIL;
    if (!strcmp(k, "pending_clear")) { pending_clear = v; return ESP_OK; }
    if (!strcmp(k, "flight")) { saved_flight = v; return ESP_OK; }
    if (!strcmp(k, "activation")) {
        if (fail_activation_write) return ESP_FAIL;
        nvs_activation = v;
        return ESP_OK;
    }
    assert(h == NVS_READWRITE && !strcmp(k, "mode"));
    nvs_mode_val = v;
    nvs_has_mode = true;
    return ESP_OK;
}
static esp_err_t nvs_get_blob(nvs_handle_t h, const char *k, void *out, size_t *len)
{
    (void)h;
    if (!strcmp(k, "page_undo") && undo_size) {
        if (out) { assert(*len >= undo_size); memcpy(out, undo_blob, undo_size); }
        *len = undo_size;
        return ESP_OK;
    }
    if (!strcmp(k, "card") && nvs_has_card) {
        assert(*len >= nvs_card_len);
        memcpy(out, nvs_card_buf, nvs_card_len);
        *len = nvs_card_len;
        return ESP_OK;
    }
    if (!strcmp(k, "blocked") && nvs_has_blocked) {
        assert(*len >= nvs_blocked_len);
        memcpy(out, nvs_blocked_buf, nvs_blocked_len);
        *len = nvs_blocked_len;
        return ESP_OK;
    }
    return ESP_ERR_NVS_NOT_FOUND;
}
static esp_err_t nvs_set_blob(nvs_handle_t h, const char *k, const void *data, size_t len)
{
    if (nvs_fault(k)) return ESP_FAIL;
    assert(h == NVS_READWRITE);
    if (!strcmp(k, "page_undo")) {
        if (fail_io('N')) return ESP_FAIL;
        assert(len <= sizeof(undo_blob));
        memcpy(undo_blob, data, len);
        undo_size = len;
        return ESP_OK;
    }
    if (!strcmp(k, "card")) {
        memcpy(nvs_card_buf, data, len);
        nvs_card_len = len;
        nvs_has_card = true;
        return ESP_OK;
    }
    if (!strcmp(k, "blocked")) {
        memcpy(nvs_blocked_buf, data, len);
        nvs_blocked_len = len;
        nvs_has_blocked = true;
        return ESP_OK;
    }
    return ESP_FAIL;
}
static esp_err_t nvs_erase_key(nvs_handle_t h, const char *k)
{
    if (nvs_fault(k)) return ESP_FAIL;
    assert(h == NVS_READWRITE);
    if (!strcmp(k, "page_undo")) {
        if (fail_io('C')) return ESP_FAIL;
        undo_size = 0;
        return ESP_OK;
    }
    if (!strcmp(k, "card")) { nvs_has_card = false; nvs_card_len = 0; return ESP_OK; }
    if (!strcmp(k, "blocked")) { nvs_has_blocked = false; nvs_blocked_len = 0; return ESP_OK; }
    return ESP_ERR_NVS_NOT_FOUND;
}

/* Simulated 4-page (16 KiB) storage partition to exercise spill + ring wrap + cold recovery */
#define FAKE_STORAGE_SIZE (4u * 4096u)
static uint8_t fake_flash[FAKE_STORAGE_SIZE];
static esp_partition_t fake_part = {.size = FAKE_STORAGE_SIZE};

static const esp_partition_t *esp_partition_find_first(int type, int subtype, const char *label)
{
    (void)type; (void)subtype;
    return !storage_unavailable && !strcmp(label, "storage") ? &fake_part : NULL;
}
static esp_err_t esp_partition_read(const esp_partition_t *p, size_t off, void *dst, size_t len)
{
    assert(p == &fake_part && off + len <= FAKE_STORAGE_SIZE);
    if (fail_io('R')) return ESP_FAIL;
    memcpy(dst, fake_flash + off, len);
    if (bad_page_reads && off == 0 && len == 4096) {
        ((uint8_t *)dst)[12] ^= 1;
        --bad_page_reads;
    }
    return ESP_OK;
}
static esp_err_t esp_partition_write(const esp_partition_t *p, size_t off, const void *src, size_t len)
{
    assert(p == &fake_part && off + len <= FAKE_STORAGE_SIZE);
    if (fail_io('W')) return ESP_FAIL;
    const uint8_t *s = src;
    for (size_t i = 0; i < len; ++i)
        fake_flash[off + i] &= s[i];
    return ESP_OK;
}
static esp_err_t esp_partition_erase_range(const esp_partition_t *p, size_t off, size_t len)
{
    assert(p == &fake_part && (off % 4096u) == 0 && (len % 4096u) == 0 && off + len <= FAKE_STORAGE_SIZE);
    if (fail_io('E')) return ESP_FAIL;
    memset(fake_flash + off, 0xff, len);
    return ESP_OK;
}

#include "../main/bmc_pass.c"

static size_t make_card(uint64_t peer_id, uint8_t flags, size_t body_len, uint8_t fill, uint8_t *out)
{
    assert(12u + body_len <= BMC_PASS_MAX_FRAME);
    out[0] = BMC_PASS_FRAME_TYPE;
    out[1] = flags;
    for (int i = 7; i >= 0; --i) {
        out[2 + (7 - i)] = (uint8_t)((peer_id >> (i * 8)) & 0xffu);
    }
    for (size_t i = 0; i < body_len; ++i)
        out[10 + i] = (uint8_t)(fill + (i & 0x3fu));
    size_t len = 10u + body_len + 2u;
    uint16_t crc = bmc_pass_crc16(out, len - 2u);
    out[len - 2u] = (uint8_t)(crc & 0xffu);
    out[len - 1u] = (uint8_t)(crc >> 8);
    return len;
}

static void stage_and_commit_card(const uint8_t *card, size_t len)
{
    char cmd[200], reply[1024];
    size_t off = 0;
    while (off < len) {
        size_t chunk = len - off > 60 ? 60 : len - off;
        char hex[128];
        for (size_t i = 0; i < chunk; ++i)
            snprintf(hex + i * 2, 3, "%02x", card[off + i]);
        snprintf(cmd, sizeof(cmd), "ble-pass-put %zu %s", off, hex);
        assert(strlen(cmd) <= 200);
        assert(bmc_pass_command(cmd, reply, sizeof(reply)) == ESP_OK);
        off += chunk;
    }
    snprintf(cmd, sizeof(cmd), "ble-pass-commit %zu", len);
    assert(bmc_pass_command(cmd, reply, sizeof(reply)) == ESP_OK);
}

static void pass_cold_boot(void)
{
    memset(&rtc_state, 0, sizeof(rtc_state));
    pass_initialized = false;
    bmc_pass_init(false);
}

static bool add_peer(unsigned i, size_t body)
{
    uint8_t frame[480], adv[512];
    size_t size, len = make_card(0x6000000000000000ULL + i, 0, body, (uint8_t)i, frame);
    assert(bmc_pass_encode_adv(frame, len, true, adv, sizeof(adv), &size));
    return bmc_pass_ingest_adv(adv, size, -55, 1770010000, NULL);
}

static void test_ring_rotation(void)
{
    char reply[1024];
    for (const char *p = "REWN-"; *p; ++p) {
        assert(bmc_pass_command("ble-pass-clear", reply, sizeof(reply)) == ESP_OK);
        for (unsigned i = 1; i <= 94; ++i) assert(add_peer(i, 180));
        assert(rtc_state.flash_records == 72 && rtc_state.arena_records == 22);
        bmc_pass_rtc_t before = rtc_state;
        uint8_t image[FAKE_STORAGE_SIZE];
        memcpy(image, fake_flash, sizeof(image));
        bool fault = *p != '-';
        if (fault) flash_fault = *p;
        assert(add_peer(95, 180) == !fault && !flash_fault);
        if (fault) {
            assert(!memcmp(&before, &rtc_state, sizeof(before)));
            assert(!memcmp(image, fake_flash, sizeof(image)));
            flash_fault = *p;
            assert(!add_peer(73, 468) && !flash_fault);
            assert(!memcmp(&before, &rtc_state, sizeof(before)));
            assert(!memcmp(image, fake_flash, sizeof(image)));
        }
        assert(bmc_pass_unread_count() == (fault ? 94 : 77));
        pass_cold_boot();
        assert(bmc_pass_unread_count() == 72);
    }
}

static void two_on_flash(void)
{
    char reply[1024];
    assert(bmc_pass_command("ble-pass-clear", reply, sizeof(reply)) == ESP_OK);
    pass_cold_boot();
    assert(add_peer(1, 180) && add_peer(2, 180));
    assert(spill_arena_to_flash_locked());
    rtc_seal();
    assert(bmc_pass_command("ble-pass-pop 0", reply, sizeof(reply)) == ESP_OK);
    assert(strstr(reply, "\"seq\":1") && strstr(reply, "\"seq\":2"));
}

static void test_cold_scan_gap(void)
{
    char reply[1024];
    uint8_t original[4096];
    two_on_flash();
    memcpy(original, fake_flash, sizeof(original));
    bad_page_reads = 1;
    pass_cold_boot();
    assert(!bad_page_reads);
    assert(bmc_pass_command("ble-pass-pop 0", reply, sizeof(reply)) == ESP_OK);
    assert(strstr(reply, "\"seq\":1") && strstr(reply, "\"seq\":2"));
    assert(bmc_pass_unread_count() == 2 && rtc_state.next_seq == 3);

    /* Keep failing through a retained-RTC restart. Neither new input nor
     * a cumulative ACK may advance past the unverified first page. */
    assert(add_peer(3, 180) && spill_arena_to_flash_locked());
    bad_page_reads = 20;
    pass_cold_boot();
    assert(!add_peer(4, 180));
    pass_initialized = false;
    bmc_pass_init(false);
    assert(bmc_pass_command("ble-pass-pop 0", reply, sizeof(reply)) != ESP_OK);
    assert(bmc_pass_command("ble-pass-pop 3", reply, sizeof(reply)) != ESP_OK);
    assert(!add_peer(4, 180) && !memcmp(original, fake_flash, sizeof(original)));
    bad_page_reads = 0;
    /* The first wake may predate NVS, and a failed partition lookup must
     * not turn a known, incomplete index into an empty queue. */
    pass_initialized = false;
    storage_part = NULL;
    storage_total_pages = 0;
    nvs_unavailable = true;
    bmc_pass_init(true);
    assert(!add_peer(4, 180) && rtc_state.scan_pending && rtc_valid());
    nvs_unavailable = false;
    storage_part = NULL;
    storage_total_pages = 0;
    storage_unavailable = true;
    assert(!add_peer(4, 180) && rtc_state.scan_pending && rtc_valid());
    storage_unavailable = false;
    assert(bmc_pass_command("ble-pass-pop 0", reply, sizeof(reply)) == ESP_OK);
    assert(bmc_pass_unread_count() == 3 && rtc_state.next_seq == 4);
    assert(strstr(reply, "\"seq\":1") && strstr(reply, "\"seq\":2"));
    assert(add_peer(4, 180) && spill_arena_to_flash_locked());
    assert(!memcmp(original, fake_flash, sizeof(original)));

    /* An explicit clear can still remove a permanently damaged SPP1 page. */
    fake_flash[12] ^= 1;
    pass_cold_boot();
    assert(bmc_pass_command("ble-pass-pop 0", reply, sizeof(reply)) != ESP_OK);
    assert(bmc_pass_command("ble-pass-clear", reply, sizeof(reply)) == ESP_OK);
    pass_cold_boot();
    assert(!bmc_pass_unread_count() && add_peer(5, 180));
}

static void test_ack_read_errors(void)
{
    char reply[1024];
    two_on_flash();
    flash_fault = 'R';
    assert(bmc_pass_command("ble-pass-pop 1", reply, sizeof(reply)) == ESP_FAIL);
    assert(!flash_fault && bmc_pass_unread_count() == 2);
    assert(bmc_pass_command("ble-pass-pop 1", reply, sizeof(reply)) == ESP_OK);
    assert(bmc_pass_unread_count() == 1 && strstr(reply, "\"seq\":2"));
    pass_cold_boot();
    assert(bmc_pass_unread_count() == 1);
    assert(bmc_pass_command("ble-pass-pop 0", reply, sizeof(reply)) == ESP_OK);
    flash_fault = 'E';
    assert(bmc_pass_command("ble-pass-pop 2", reply, sizeof(reply)) == ESP_FAIL);
    assert(!flash_fault && bmc_pass_unread_count() == 1);
    assert(bmc_pass_command("ble-pass-pop 2", reply, sizeof(reply)) == ESP_OK);
    assert(!bmc_pass_unread_count());
}

static void test_partial_ack(void)
{
    char reply[1024];
    for (const char *f = "EWNC"; *f; ++f) {
        two_on_flash();
        flash_fault = *f;
        assert(bmc_pass_command("ble-pass-pop 1", reply, sizeof(reply)) == ESP_FAIL);
        assert(!flash_fault && bmc_pass_unread_count() == 2);
        pass_cold_boot();
        assert(bmc_pass_command("ble-pass-pop 0", reply, sizeof(reply)) == ESP_OK);
        assert(strstr(reply, "\"seq\":1") && strstr(reply, "\"seq\":2"));
        for (int repeat = 0; repeat < 2; ++repeat) {
            assert(bmc_pass_command("ble-pass-pop 1", reply, sizeof(reply)) == ESP_OK);
            assert(bmc_pass_unread_count() == 1 && strstr(reply, "\"seq\":2"));
        }
        pass_cold_boot();
        assert(bmc_pass_unread_count() == 1);
    }
    /* Power loss after erase with durable undo, followed by one failed restore. */
    two_on_flash();
    pass_undo_t undo = {.slot = 0};
    memcpy(&undo.page, fake_flash, sizeof(undo.page));
    assert(save_nvs_blob("page_undo", &undo, sizeof(undo)) == ESP_OK);
    memset(fake_flash, 0xff, sizeof(undo.page));
    flash_fault = 'W';
    pass_cold_boot();
    assert(undo_size && !flash_fault);
    assert(bmc_pass_command("ble-pass-pop 0", reply, sizeof(reply)) == ESP_OK);
    assert(!undo_size && bmc_pass_unread_count() == 2);
    assert(strstr(reply, "\"seq\":1") && strstr(reply, "\"seq\":2"));

    /* Explicit clear must not leave an undo that resurrects the old page. */
    assert(save_nvs_blob("page_undo", &undo, sizeof(undo)) == ESP_OK);
    memset(fake_flash, 0xff, sizeof(undo.page));
    flash_fault = 'W';
    pass_cold_boot();
    assert(undo_size && rtc_state.scan_pending);
    flash_fault = 'W';
    assert(bmc_pass_command("ble-pass-clear", reply, sizeof(reply)) != ESP_OK);
    assert(undo_size && pending_clear && !flash_fault);
    pass_cold_boot();
    assert(!undo_size && !pending_clear && !rtc_state.scan_pending);
    pass_cold_boot();
    assert(!bmc_pass_unread_count());
}

static void test_pop_item_capacity(void)
{
    uint8_t frame[BMC_PASS_MAX_FRAME];
    char reply[1024], expected[1024], encoded[641];
    bmc_pass_rec_t rec = {
        .seq = UINT32_MAX, .last_seen_ts = UINT32_MAX, .last_mono_s = UINT32_MAX,
        .meet_count = UINT16_MAX, .best_rssi = INT8_MIN, .rx_flags = BMC_PASS_FLAG_AWAKE,
    };
    for (size_t size = sizeof(frame) - 2; size <= sizeof(frame); ++size) {
        rec.frame_len = make_card(42, 0, size - 12, 17, frame);
        assert(base64_encode(frame, size, encoded, sizeof(encoded)));
        for (unsigned first = 0; first <= 1; ++first) {
            int len = snprintf(expected, sizeof(expected),
                               "[%s{\"seq\":4294967295,\"ts\":4294967295,\"count\":65535,"
                               "\"span_m\":65535,\"rssi\":-128,\"awake\":1,\"b64\":\"%s\"}]}",
                               first ? "" : ",", encoded);
            assert(len > 0 && (size_t)len + 1 < sizeof(reply));
            memset(reply, '#', sizeof(reply));
            reply[0] = '[';
            size_t pos = 1;
            assert(!append_json_item(reply, len, &pos, first, &rec, frame));
            assert(pos == 1 && reply[1] == '#' && reply[len] == '#');
            assert(append_json_item(reply, len + 1, &pos, first, &rec, frame));
            assert(pos + 2 == (size_t)len);
            memcpy(reply + pos, "]}", 3);
            assert(!strcmp(reply, expected) && reply[len + 1] == '#');
        }
    }
}

static void test_pop_gap(void)
{
    char reply[2048];
    two_on_flash();
    assert(add_peer(3, 180) && add_peer(4, 180));
    assert(spill_arena_to_flash_locked());
    rtc_seal();
    assert(add_peer(5, 180));
    flash_fault = 'R';
    assert(bmc_pass_command("ble-pass-pop 0", reply, sizeof(reply)) == ESP_FAIL);
    assert(!flash_fault && !strstr(reply, "\"seq\""));
    assert(bmc_pass_command("ble-pass-pop 4", reply, sizeof(reply)) != ESP_OK);
    assert(bmc_pass_unread_count() == 5);
    assert(bmc_pass_command("ble-pass-pop 0", reply, 420) == ESP_OK);
    assert(strstr(reply, "\"seq\":1") && !strstr(reply, "\"seq\":2"));
    assert(bmc_pass_command("ble-pass-pop 2", reply, sizeof(reply)) != ESP_OK);
    assert(bmc_pass_command("ble-pass-pop 0", reply, sizeof(reply)) == ESP_OK);
    const char *pos = reply;
    for (unsigned i = 1; i <= 5; ++i) {
        pos = strstr(pos, "\"seq\":");
        assert(pos && strtoul(pos + 6, NULL, 10) == i);
        ++pos;
    }
    assert(bmc_pass_command("ble-pass-pop 5", reply, sizeof(reply)) == ESP_OK);
    pass_cold_boot();
    assert(!bmc_pass_unread_count());
}

static void test_card_owner(void)
{
    char reply[1024], put[180], commit[48], part[145];
    uint8_t a[152], b[152];
    make_card(33, 0, 140, 1, a);
    make_card(33, 0, 140, 2, b);
    snprintf(commit, sizeof(commit), "ble-pass-commit %u", (unsigned)sizeof(a));
    for (unsigned initial = 0; initial <= 1; ++initial) {
        for (unsigned pass = 0; pass < 2; ++pass) {
            uint64_t owner = initial ^ pass;
            const uint8_t *card = pass ? b : a;
            for (size_t off = 0; off < sizeof(a); off += 108) {
                assert(base64_encode(card + off, off ? 44 : 108, part, sizeof(part)));
                snprintf(put, sizeof(put), "ble-pass-put %zu b64:%s", off, part);
                assert(bmc_pass_command_from(owner, put, reply, sizeof(reply)) == ESP_OK);
                if (!off) assert(bmc_pass_command_from(owner, put, reply, sizeof(reply)) == ESP_OK);
            }
        }
        unsigned writes = nvs_write_commits;
        assert(bmc_pass_command_from(initial, commit, reply, sizeof(reply)) != ESP_OK);
        assert(writes == nvs_write_commits);
        assert(bmc_pass_command_from(initial ^ 1, commit, reply, sizeof(reply)) == ESP_OK);
        assert(!memcmp(rtc_state.own_frame, b, sizeof(b)));
        assert(bmc_pass_command_from(initial ^ 1, commit, reply, sizeof(reply)) != ESP_OK);
    }
    assert(bmc_pass_command(put, reply, sizeof(reply)) != ESP_OK);  /* missing start */
    for (int i = 0; i < 2; ++i) {
        assert(base64_encode(i ? b : a, 108, part, sizeof(part)));
        snprintf(put, sizeof(put), "ble-pass-put 0 b64:%s", part);
        assert((bmc_pass_command(put, reply, sizeof(reply)) == ESP_OK) == !i);
    }
    assert(bmc_pass_command(commit, reply, sizeof(reply)) != ESP_OK);
    stage_and_commit_card(a, sizeof(a));
    pass_cold_boot();
    assert(!memcmp(rtc_state.own_frame, a, sizeof(a)));
}

static void test_clear_retry(void)
{
    char reply[1024];
    for (int reboot = 0; reboot <= 1; ++reboot) {
        two_on_flash();
        assert(add_peer(3, 180) && spill_arena_to_flash_locked());
        rtc_seal();
        flash_fault = 'E';
        assert(bmc_pass_command("ble-pass-clear", reply, sizeof(reply)) != ESP_OK);
        assert(!flash_fault && pending_clear);
        assert(bmc_pass_command("ble-pass-pop 0", reply, sizeof(reply)) != ESP_OK);
        if (reboot) pass_cold_boot();
        else assert(bmc_pass_command("ble-pass-clear", reply, sizeof(reply)) == ESP_OK);
        assert(!pending_clear && bmc_pass_unread_count() == 0);
        pass_cold_boot();
        assert(!bmc_pass_unread_count() && bmc_pass_is_configured());
    }
}

static void test_reset_recovery(void)
{
    const char *keys[] = {"activation", "mode", "card", "blocked"};
    char reply[1024];
    uint8_t frame[152];
    make_card(44, 0, 140, 1, frame);
    for (unsigned i = 0; i < 4; ++i) {
        stage_and_commit_card(frame, sizeof(frame));
        assert(bmc_pass_command("ble-pass-mode awake", reply, sizeof(reply)) == ESP_OK);
        assert(bmc_pass_command("ble-pass-enable on confirm", reply, sizeof(reply)) == ESP_OK);
        assert(bmc_pass_command("ble-pass-block 0000000000000001", reply, sizeof(reply)) == ESP_OK);
        fail_key = keys[i];
        assert(bmc_pass_command("ble-pass-reset", reply, sizeof(reply)) != ESP_OK);
        assert(!fail_key && pending_clear == CLEAR_ALL && !pass_enabled_locked());
        assert(bmc_pass_command("ble-pass-enable on confirm", reply, sizeof(reply)) != ESP_OK);
        pass_cold_boot();
        assert(!pending_clear && !nvs_activation && nvs_mode_val == BMC_PASS_AUTO);
        assert(!nvs_has_blocked && !nvs_has_card && !rtc_state.own_len && !rtc_state.blocked_count);
        assert(!rtc_state.activation && rtc_state.mode == BMC_PASS_AUTO);
        assert(bmc_pass_command("ble-pass-reset", reply, sizeof(reply)) == ESP_OK);
    }
}

static void test_block_retry(void)
{
    char reply[1024];
    const char *block = "ble-pass-block 6000000000000001";
    const char *ops[] = {block, "ble-pass-unblock 6000000000000001", "ble-pass-unblock all"};
    uint8_t frame[152];
    make_card(44, 0, 140, 1, frame);
    stage_and_commit_card(frame, sizeof(frame));
    assert(bmc_pass_command("ble-pass-enable on confirm", reply, sizeof(reply)) == ESP_OK);
    for (unsigned i = 0; i < 3; ++i) {
        assert(bmc_pass_command("ble-pass-clear", reply, sizeof(reply)) == ESP_OK);
        if (i) assert(bmc_pass_command(block, reply, sizeof(reply)) == ESP_OK);
        else assert(add_peer(1, 180));
        fail_key = "blocked";
        unsigned before = nvs_write_commits;
        assert(bmc_pass_command(ops[i], reply, sizeof(reply)) == ESP_FAIL);
        assert(!fail_key && nvs_write_commits == before);
        assert(rtc_state.blocked_count == !!i && rtc_state.arena_records == !i);
        assert(bmc_pass_command(ops[i], reply, sizeof(reply)) == ESP_OK);
        assert(nvs_write_commits == before + 1 && !rtc_state.arena_records);
        pass_cold_boot();
        assert(rtc_state.blocked_count == !i);
    }
}

int main(void)
{
    memset(fake_flash, 0xff, sizeof(fake_flash));

    /* 1. Single-segment (<=238B) and dual-segment (480B max) air codec + CRC16 checks */
    uint8_t card_small[200], card_max[480], adv[512], decoded[480];
    size_t small_len = make_card(0x1122334455667788ULL, BMC_PASS_FLAG_DEFLATE, 160, 0x20, card_small);
    size_t max_len = make_card(0x99aabbccddeeff01ULL, 0, 468, 0x41, card_max);
    assert(max_len == 480);

    size_t adv_len = 0, dec_len = 0;
    assert(bmc_pass_encode_adv(card_small, small_len, true, adv, sizeof(adv), &adv_len));
    assert(adv_len == 4u + small_len && adv_len <= 242u);
    assert(bmc_pass_decode_adv(adv, adv_len, decoded, sizeof(decoded), &dec_len));
    assert(dec_len == small_len && (decoded[1] & BMC_PASS_FLAG_AWAKE));

    assert(bmc_pass_encode_adv(card_max, max_len, false, adv, sizeof(adv), &adv_len));
    assert(adv_len == 489u && adv_len <= BMC_PASS_MAX_ADV_BYTES);
    assert(bmc_pass_decode_adv(adv, adv_len, decoded, sizeof(decoded), &dec_len));
    assert(dec_len == 480u && !(decoded[1] & BMC_PASS_FLAG_AWAKE));
    assert(memcmp(decoded + 2, card_max + 2, 476) == 0);

    /* Bit flip must fail CRC16 */
    adv[300] ^= 0x04;
    assert(!bmc_pass_decode_adv(adv, adv_len, decoded, sizeof(decoded), &dec_len));

    /* 2. Init, chunked put/commit (both hex & b64), NVS deduplication */
    bmc_pass_init(false);
    assert(!bmc_pass_is_configured());
    assert(bmc_pass_get_mode() == BMC_PASS_AUTO);

    uint8_t self_card[180];
    size_t self_len = make_card(0xa1a2a3a4a5a6a7a8ULL, BMC_PASS_FLAG_DEFLATE, 140, 0x10, self_card);
    char reply[1024];
    assert(bmc_pass_command("ble-pass-enable off", reply, sizeof(reply)) == ESP_OK);
    assert(strstr(reply, "\"enabled\":false") && strstr(reply, "\"confirmed\":false"));
    stage_and_commit_card(self_card, self_len);
    assert(bmc_pass_command("ble-pass-mode awake", reply, sizeof(reply)) == ESP_OK);
    assert(strstr(reply, "\"enabled\":false") && strstr(reply, "\"confirmed\":false"));
    assert(bmc_pass_command("ble-pass-enable on", reply, sizeof(reply)) == ESP_ERR_INVALID_STATE);
    fail_activation_write = true;
    assert(bmc_pass_command("ble-pass-enable on confirm", reply, sizeof(reply)) == ESP_FAIL);
    fail_activation_write = false;
    assert(bmc_pass_compute_rf_tier(true, false, false) == BMC_PASS_RF_OFF);
    assert(!bmc_pass_pocket_allowed(80, false, true));
    assert(!bmc_pass_build_tx_adv(true, adv, sizeof(adv), &adv_len, NULL, false));
    assert(bmc_pass_encode_adv(card_small, small_len, true, adv, sizeof(adv), &adv_len));
    assert(!bmc_pass_ingest_adv(adv, adv_len, -50, 0, NULL));
    assert(bmc_pass_command("ble-pass-enable on confirm", reply, sizeof(reply)) == ESP_OK);
    assert(strstr(reply, "\"confirmed\":true") && bmc_pass_get_mode() == BMC_PASS_AWAKE);
    assert(bmc_pass_command("ble-pass-clear", reply, sizeof(reply)) == ESP_OK);
    assert(strstr(reply, "\"confirmed\":true"));
    assert(bmc_pass_command("ble-pass-reset", reply, sizeof(reply)) == ESP_OK);
    assert(strstr(reply, "\"confirmed\":false") && !nvs_has_card);
    assert(bmc_pass_command("ble-pass-enable on", reply, sizeof(reply)) == ESP_ERR_INVALID_STATE);
    assert(bmc_pass_command("ble-pass-enable on confirm", reply, sizeof(reply)) == ESP_OK);
    assert(strstr(reply, "\"enabled\":true") && !bmc_pass_is_configured());
    assert(bmc_pass_compute_rf_tier(true, false, false) == BMC_PASS_RF_OFF);
    stage_and_commit_card(self_card, self_len);
    assert(bmc_pass_is_configured());
    {
        char get_reply[1024];
        assert(bmc_pass_command("ble-pass-get", get_reply, sizeof(get_reply)) == ESP_OK);
        for (size_t offset = 0; offset < self_len; offset += 108) {
            char read_cmd[40], part[192], encoded[145], expected[192];
            snprintf(read_cmd, sizeof(read_cmd), "ble-pass-read %zu", offset);
            assert(bmc_pass_command(read_cmd, part, sizeof(part)) == ESP_OK);
            size_t n = self_len - offset;
            assert(base64_encode(self_card + offset, n > 108 ? 108 : n, encoded, sizeof(encoded)));
            snprintf(expected, sizeof(expected), "%zu %s", self_len, encoded);
            assert(!strcmp(part, expected));
        }
        assert(strstr(get_reply, "\"configured\":true") && strstr(get_reply, "\"b64\":\"Ag"));
    }
    unsigned commits_before = nvs_write_commits;
    /* Re-committing identical card must not rewrite NVS */
    stage_and_commit_card(self_card, self_len);
    assert(nvs_write_commits == commits_before);

    /* Base64 chunk upload check */
    char b64_chunk[128], cmd[200];
    assert(base64_encode(self_card, 45, b64_chunk, sizeof(b64_chunk)) == 60);
    snprintf(cmd, sizeof(cmd), "ble-pass-put 0 b64:%s", b64_chunk);
    assert(bmc_pass_command(cmd, reply, sizeof(reply)) == ESP_OK);

    /* 3. Self-filtering, 30-min cooldown deduplication, and 480B max Base64 pop < 1024B */
    assert(bmc_pass_encode_adv(self_card, self_len, true, adv, sizeof(adv), &adv_len));
    bool fresh = false;
    assert(!bmc_pass_ingest_adv(adv, adv_len, -50, 1770000000u, &fresh));
    assert(bmc_pass_unread_count() == 0);

    /* Ingest 480B maximum card */
    assert(bmc_pass_encode_adv(card_max, max_len, true, adv, sizeof(adv), &adv_len));
    assert(bmc_pass_ingest_adv(adv, adv_len, -65, 1770000100u, &fresh) && fresh);
    assert(bmc_pass_unread_count() == 1);

    /* Immediate re-sighting (<30m): updates RSSI, does NOT increment meet_count or mark fresh */
    assert(bmc_pass_ingest_adv(adv, adv_len, -42, 1770000200u, &fresh) && !fresh);
    assert(bmc_pass_unread_count() == 1);

    /* Advance 31 minutes: increments meet_count and marks fresh */
    bmc_pass_advance_time(31u * 60u * 1000u, false);
    assert(bmc_pass_ingest_adv(adv, adv_len, -55, 1770002000u, &fresh) && fresh);

    assert(bmc_pass_command("ble-pass-pop 0", reply, sizeof(reply)) == ESP_OK);
    assert(strlen(reply) < 1024);
    assert(strstr(reply, "\"count\":2") && strstr(reply, "\"rssi\":-42") && strstr(reply, "\"span_m\":31"));
    assert(bmc_pass_command("ble-pass-pop 1", reply, sizeof(reply)) == ESP_OK);
    assert(bmc_pass_unread_count() == 0 && strstr(reply, "\"items\":[]"));

    /* Post-pop 30m cooldown ring: identical card right after pop is suppressed; edited card arrives with count=0 */
    assert(!bmc_pass_ingest_adv(adv, adv_len, -40, 1770002010u, &fresh));
    assert(bmc_pass_unread_count() == 0);
    uint8_t card_max_edited[480];
    memcpy(card_max_edited, card_max, max_len);
    card_max_edited[20] ^= 0x55;
    uint16_t ecrc = bmc_pass_crc16(card_max_edited, max_len - 2u);
    card_max_edited[max_len - 2u] = (uint8_t)(ecrc & 0xffu);
    card_max_edited[max_len - 1u] = (uint8_t)(ecrc >> 8);
    size_t adv_edit_len = 0;
    uint8_t adv_edit[512];
    assert(bmc_pass_encode_adv(card_max_edited, max_len, true, adv_edit, sizeof(adv_edit), &adv_edit_len));
    assert(bmc_pass_ingest_adv(adv_edit, adv_edit_len, -41, 1770002020u, &fresh));
    assert(bmc_pass_command("ble-pass-pop 0", reply, sizeof(reply)) == ESP_OK);
    assert(strstr(reply, "\"count\":0"));
    assert(bmc_pass_command("ble-pass-pop 2", reply, sizeof(reply)) == ESP_OK);
    assert(bmc_pass_unread_count() == 0);
    bmc_pass_advance_time(31u * 60u * 1000u, false); /* expire cooldown before blocklist test */

    /* 4. Blocklist filtering & purge */
    assert(bmc_pass_ingest_adv(adv, adv_len, -60, 1770003000u, &fresh));
    assert(bmc_pass_unread_count() == 1);
    assert(bmc_pass_command("ble-pass-block 99aabbccddeeff01", reply, sizeof(reply)) == ESP_OK);
    assert(bmc_pass_unread_count() == 0);
    assert(!bmc_pass_ingest_adv(adv, adv_len, -40, 1770003100u, &fresh));
    assert(bmc_pass_command("ble-pass-unblock 99aabbccddeeff01", reply, sizeof(reply)) == ESP_OK);

    /* 5. RTC deep-sleep fast wake + spill to 4 KiB flash pages + cold boot recovery + cursor drain */
    for (unsigned i = 1; i <= 45; ++i) {
        uint8_t c[240];
        size_t clen = make_card(0x5000000000000000ULL + i, BMC_PASS_FLAG_DEFLATE, 180, (uint8_t)i, c);
        assert(bmc_pass_encode_adv(c, clen, false, adv, sizeof(adv), &adv_len));
        assert(bmc_pass_ingest_adv(adv, adv_len, -58, 1770010000u + i, &fresh));
    }
    assert(bmc_pass_unread_count() == 45);
    assert(rtc_state.flash_records > 0 && rtc_state.arena_records > 0);

    /* Simulate deep-sleep fast wakeup: RTC remains intact, zero NVS commits */
    pass_initialized = false;
    bmc_pass_init(true);
    assert(bmc_pass_unread_count() == 45);

    /* Simulate total battery loss (RTC wiped) -> cold boot recovers NVS card + flash pages */
    uint32_t expected_flash_recs = rtc_state.flash_records;
    memset(&rtc_state, 0, sizeof(rtc_state));
    pass_initialized = false;
    bmc_pass_init(false);
    assert(bmc_pass_is_configured());
    assert(bmc_pass_command("ble-pass-status", reply, sizeof(reply)) == ESP_OK);
    assert(strstr(reply, "\"confirmed\":true"));
    assert(bmc_pass_unread_count() == expected_flash_recs && expected_flash_recs > 0);

    /* Drain all recovered records via cursor ACK */
    uint32_t ack = 0, drained = 0;
    while (bmc_pass_unread_count() > 0) {
        snprintf(cmd, sizeof(cmd), "ble-pass-pop %lu", (unsigned long)ack);
        assert(bmc_pass_command(cmd, reply, sizeof(reply)) == ESP_OK);
        const char *p = reply;
        unsigned batch = 0;
        while ((p = strstr(p, "\"seq\":")) != NULL) {
            p += 6;
            ack = (uint32_t)strtoul(p, NULL, 10);
            ++batch;
            ++drained;
        }
        if (bmc_pass_unread_count() == 0) {
            assert(batch == 0);
        } else {
            assert(batch > 0);
        }
    }
    assert(drained == expected_flash_recs && bmc_pass_unread_count() == 0);

    /* 6. 24h pocket mode timeout, low-battery (<15%) cutoff, and kill switch (off) */
    bmc_pass_note_app_awake();
    assert(bmc_pass_pocket_allowed(80, false, true));
    assert(bmc_set_flight_mode(true) == ESP_OK && saved_flight);
    assert(!bmc_pass_pocket_allowed(80, true, true));
    pass_initialized = false;
    bmc_pass_init(true);
    assert(bmc_flight_mode() && !bmc_pass_pocket_allowed(80, false, true));
    assert(bmc_set_flight_mode(false) == ESP_OK && !saved_flight);
    assert(bmc_pass_pocket_allowed(80, false, true));
    assert(!bmc_pass_pocket_allowed(14, false, true));
    assert(bmc_pass_pocket_allowed(10, true, true)); /* VBUS present allows pocket */
    bmc_pass_advance_time(24u * 3600u * 1000u, true);
    assert(!bmc_pass_pocket_allowed(90, false, true)); /* 24h expired */
    bmc_pass_note_app_awake();
    assert(bmc_pass_pocket_allowed(90, false, true));
    assert(bmc_pass_command("ble-pass-enable off", reply, sizeof(reply)) == ESP_OK);
    assert(strstr(reply, "\"enabled\":false") && strstr(reply, "\"confirmed\":true"));
    assert(!bmc_pass_pocket_allowed(90, false, true));
    assert(bmc_pass_compute_rf_tier(true, false, false) == BMC_PASS_RF_OFF);

    assert(bmc_pass_command("ble-pass-enable on", reply, sizeof(reply)) == ESP_OK);
    assert(bmc_pass_compute_rf_tier(true, false, false) == BMC_PASS_RF_L1);
    assert(bmc_pass_compute_rf_tier(true, true, false) == BMC_PASS_RF_L2);
    assert(bmc_pass_compute_rf_tier(true, false, true) == BMC_PASS_RF_L3);

    /* 7. Split HCI Extended Adv Report (229 + 229 + 31) reassembly with interleaved noise */
    assert(bmc_pass_encode_adv(card_max, max_len, true, adv, sizeof(adv), &adv_len) && adv_len == 489u);
    uint8_t addr_a[7] = {1, 0x10, 0x20, 0x30, 0x40, 0x50, 0x60};
    uint8_t addr_noise[7] = {1, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
    uint8_t noise_ad[32] = {10, 0xff, 0x4c, 0x00, 1, 2, 3, 4, 5, 6, 7};
    assert(!bmc_pass_ingest_ext_disc(addr_noise, 0, BMC_PASS_EXT_DISC_INCOMPLETE, noise_ad, 11, -80, 0, &fresh));
    assert(!bmc_pass_ingest_ext_disc(addr_a, 1, BMC_PASS_EXT_DISC_INCOMPLETE, adv, 229, -70, 1770050000u, &fresh));
    assert(!bmc_pass_ingest_ext_disc(addr_a, 1, BMC_PASS_EXT_DISC_INCOMPLETE, adv + 229, 229, -62, 1770050000u, &fresh));
    assert(bmc_pass_ingest_ext_disc(addr_a, 1, BMC_PASS_EXT_DISC_COMPLETE, adv + 458, 31, -68, 1770050000u, &fresh));
    assert(fresh && bmc_pass_unread_count() == 1);

    test_ring_rotation();
    test_cold_scan_gap();
    test_ack_read_errors();
    test_partial_ack();
    test_pop_item_capacity();
    test_pop_gap();
    test_card_owner();
    test_clear_retry();
    test_reset_recovery();
    test_block_retry();
    puts("bmc_pass host: air codec, CRC16, 480B b64 pop, 30m dedup, blocklist, RTC+flash spill, 24h pocket PASS");
    return 0;
}
