#include "bmc_pass.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <time.h>

#ifndef BMC_PASS_HOST_TEST
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"
#endif

#define BMC_PASS_RTC_MAGIC  0x53504155u /* "SPAU" */
enum { PASS_UNCONFIRMED, PASS_DISABLED, PASS_ENABLED };
enum { CLEAR_NONE, CLEAR_RECORDS, CLEAR_ALL };
#define BMC_PASS_PAGE_MAGIC 0x31505053u /* "SPP1" */
#define BMC_PASS_PAGE_SIZE  4096u
#define BMC_PASS_PAGE_DATA  4080u
#define BMC_PASS_MAX_BLOCKS   16u
#define BMC_PASS_COOLDOWN_CAP 32u
#define BMC_PASS_ARENA_CAP    4864u

#ifndef RTC_NOINIT_ATTR
#define RTC_NOINIT_ATTR
#endif

static const char *TAG = "bmc_pass";

typedef struct {
    uint32_t seq;
    uint32_t last_seen_ts;
    uint32_t last_mono_s;
    uint32_t first_mono_s;
    uint16_t meet_count;
    uint16_t frame_len;
    int8_t   best_rssi;
    uint8_t  rx_flags;
    uint16_t reserved;
} bmc_pass_rec_t;

_Static_assert(sizeof(bmc_pass_rec_t) == 24, "record header must stay 4-byte aligned");

typedef struct {
    uint32_t magic;
    uint32_t page_seq;
    uint16_t used_bytes;
    uint16_t rec_count;
    uint32_t crc32;
    uint8_t  data[BMC_PASS_PAGE_DATA];
} bmc_pass_flash_page_t;

_Static_assert(sizeof(bmc_pass_flash_page_t) == BMC_PASS_PAGE_SIZE, "flash page must be 4 KiB");

typedef struct {
    uint64_t peer_id;
    uint32_t last_mono_s;
    uint16_t frame_crc;
    uint16_t reserved;
} bmc_pass_cd_t;

typedef struct {
    uint32_t magic;
    uint32_t crc32;
    uint8_t  mode;
    uint8_t  flight;
    uint8_t  blocked_count;
    uint8_t  blocked_cursor;
    uint8_t  cd_cursor;
    uint8_t  activation;
    uint16_t own_len;
    uint16_t arena_used;
    uint8_t  pending_clear;  /* former padding, retained across deep sleep */
    uint8_t  scan_pending;   /* keep an incomplete flash index invalid across wakeups */
    uint32_t arena_records;
    uint32_t flash_records;
    uint32_t pocket_elapsed_ms;
    uint32_t mono_rem_ms;
    uint32_t mono_s;
    uint32_t next_seq;
    uint32_t flash_head_seq;
    uint32_t flash_tail_seq;
    uint32_t flash_head_slot;
    uint64_t blocked[BMC_PASS_MAX_BLOCKS];
    bmc_pass_cd_t cooldown[BMC_PASS_COOLDOWN_CAP];
    uint8_t  own_frame[BMC_PASS_MAX_FRAME];
    uint8_t  arena[BMC_PASS_ARENA_CAP];
} bmc_pass_rtc_t;

_Static_assert(sizeof(bmc_pass_rtc_t) <= 6144, "RTC state must fit within 6 KiB budget");

static RTC_NOINIT_ATTR bmc_pass_rtc_t rtc_state;

static SemaphoreHandle_t pass_lock;
static bool pass_initialized;
static bool tx_dirty = true;
static _Atomic uint32_t cached_unread;
static _Atomic int current_rf_tier;
static atomic_bool rf_scan_active;
static bmc_pass_rf_tier_t rf_target;
static bool rf_adv_active;
static int rf_adv_err, rf_scan_err;
static atomic_bool flight_mode;

bool bmc_flight_mode(void)
{
    return atomic_load(&flight_mode);
}

static uint8_t stage_buf[BMC_PASS_MAX_FRAME];
static uint16_t stage_high_water;
static uint16_t stage_expected;
static uint64_t stage_owner;

static const esp_partition_t *storage_part;
static uint32_t storage_total_pages;
static bool rollback_pending;
/* A reboot requires a fresh read before any destructive acknowledgement. */
static uint32_t delivered_seq;

/* A full ring has no free sector. Keep one undo image outside it until the
 * replacement has been read back. Never change the on-flash SPP1 layout. */
typedef struct {
    uint32_t slot;
    bmc_pass_flash_page_t page;
} pass_undo_t;

static esp_err_t save_nvs_blob(const char *key, const void *data, size_t len);

static size_t align4(size_t n)
{
    return (n + 3u) & ~3u;
}

static uint64_t read_peer_id(const uint8_t *frame)
{
    uint64_t id = 0;
    for (unsigned i = 0; i < 8; ++i)
        id = (id << 8) | frame[2 + i];
    return id;
}

static void format_peer_id(uint64_t id, char out[17])
{
    snprintf(out, 17, "%016" PRIx64, id);
}

static bool parse_peer_id_hex(const char *hex, uint64_t *out)
{
    if (!hex || strlen(hex) != 16) return false;
    uint64_t val = 0;
    for (unsigned i = 0; i < 16; ++i) {
        char c = hex[i];
        unsigned v;
        if (c >= '0' && c <= '9') v = (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') v = (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v = (unsigned)(c - 'A' + 10);
        else return false;
        val = (val << 4) | v;
    }
    if (!val) return false;
    *out = val;
    return true;
}

uint16_t bmc_pass_crc16(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xffffu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= (uint16_t)data[i] << 8;
        for (unsigned b = 0; b < 8; ++b)
            crc = (crc & 0x8000u) ? (uint16_t)((crc << 1) ^ 0x1021u) : (uint16_t)(crc << 1);
    }
    return crc;
}

static bool validate_logical_frame(const uint8_t *frame, size_t len)
{
    if (!frame || len < BMC_PASS_MIN_FRAME || len > BMC_PASS_MAX_FRAME) return false;
    if (frame[0] != BMC_PASS_FRAME_TYPE) return false;
    if (frame[1] & ~(BMC_PASS_FLAG_AWAKE | BMC_PASS_FLAG_DEFLATE)) return false;
    if (read_peer_id(frame) == 0) return false;
    uint16_t expected = bmc_pass_crc16(frame, len - 2);
    uint16_t got = (uint16_t)frame[len - 2] | ((uint16_t)frame[len - 1] << 8);
    return expected == got;
}

bool bmc_pass_encode_adv(const uint8_t *frame, size_t frame_len, bool awake,
                         uint8_t *adv_out, size_t adv_cap, size_t *adv_len_out)
{
    if (!adv_out || !adv_len_out || !validate_logical_frame(frame, frame_len)) return false;

    uint8_t patched[BMC_PASS_MAX_FRAME];
    memcpy(patched, frame, frame_len);
    if (awake) patched[1] |= BMC_PASS_FLAG_AWAKE;
    else patched[1] &= (uint8_t)~BMC_PASS_FLAG_AWAKE;
    uint16_t crc = bmc_pass_crc16(patched, frame_len - 2);
    patched[frame_len - 2] = (uint8_t)(crc & 0xffu);
    patched[frame_len - 1] = (uint8_t)(crc >> 8);

    if (frame_len <= BMC_PASS_SEG1_MAX) {
        size_t total = 4u + frame_len;
        if (adv_cap < total) return false;
        adv_out[0] = (uint8_t)(3u + frame_len);
        adv_out[1] = 0xffu;
        adv_out[2] = BMC_PASS_COMPANY_LO;
        adv_out[3] = BMC_PASS_COMPANY_HI;
        memcpy(adv_out + 4, patched, frame_len);
        *adv_len_out = total;
        return true;
    }

    size_t rem = frame_len - BMC_PASS_SEG1_MAX;
    size_t seg1 = 4u + BMC_PASS_SEG1_MAX;
    size_t seg2 = 5u + rem;
    if (adv_cap < seg1 + seg2) return false;

    adv_out[0] = (uint8_t)(3u + BMC_PASS_SEG1_MAX);
    adv_out[1] = 0xffu;
    adv_out[2] = BMC_PASS_COMPANY_LO;
    adv_out[3] = BMC_PASS_COMPANY_HI;
    memcpy(adv_out + 4, patched, BMC_PASS_SEG1_MAX);

    uint8_t *p2 = adv_out + seg1;
    p2[0] = (uint8_t)(4u + rem);
    p2[1] = 0xffu;
    p2[2] = BMC_PASS_COMPANY_LO;
    p2[3] = BMC_PASS_COMPANY_HI;
    p2[4] = BMC_PASS_CONT_TYPE;
    memcpy(p2 + 5, patched + BMC_PASS_SEG1_MAX, rem);
    *adv_len_out = seg1 + seg2;
    return true;
}

bool bmc_pass_decode_adv(const uint8_t *adv_data, size_t adv_len,
                         uint8_t *frame_out, size_t frame_cap, size_t *frame_len_out)
{
    if (!adv_data || !frame_out || !frame_len_out || frame_cap < BMC_PASS_MAX_FRAME) return false;

    bool have_seg1 = false;
    bool have_seg2 = false;
    size_t out_len = 0;
    size_t pos = 0;

    while (pos < adv_len) {
        uint8_t ad_len = adv_data[pos];
        if (!ad_len) break;
        if (pos + 1u + ad_len > adv_len) return false;
        const uint8_t *ad = adv_data + pos + 1u;
        if (ad_len >= 4u && ad[0] == 0xffu &&
            ad[1] == BMC_PASS_COMPANY_LO && ad[2] == BMC_PASS_COMPANY_HI) {
            uint8_t subtype = ad[3];
            if (subtype == BMC_PASS_FRAME_TYPE && !have_seg1) {
                size_t chunk = ad_len - 3u;
                if (chunk > BMC_PASS_SEG1_MAX) return false;
                memcpy(frame_out, ad + 3u, chunk);
                out_len = chunk;
                have_seg1 = true;
            } else if (subtype == BMC_PASS_CONT_TYPE && have_seg1 && !have_seg2) {
                if (out_len != BMC_PASS_SEG1_MAX || ad_len < 5u) return false;
                size_t chunk = ad_len - 4u;
                if (out_len + chunk > BMC_PASS_MAX_FRAME) return false;
                memcpy(frame_out + out_len, ad + 4u, chunk);
                out_len += chunk;
                have_seg2 = true;
            }
        }
        pos += 1u + ad_len;
    }

    if (!have_seg1 || !validate_logical_frame(frame_out, out_len)) return false;
    *frame_len_out = out_len;
    return true;
}

static uint32_t compute_rtc_crc(const bmc_pass_rtc_t *s)
{
    return esp_rom_crc32_le(0, (const uint8_t *)s + 8, sizeof(*s) - 8);
}

static void sync_unread_atomic(void)
{
    atomic_store(&cached_unread, rtc_state.arena_records + rtc_state.flash_records);
}

static void rtc_seal(void)
{
    rtc_state.magic = BMC_PASS_RTC_MAGIC;
    rtc_state.crc32 = compute_rtc_crc(&rtc_state);
    sync_unread_atomic();
}

static bool rtc_valid(void)
{
    if (rtc_state.magic != BMC_PASS_RTC_MAGIC) return false;
    if (rtc_state.crc32 != compute_rtc_crc(&rtc_state)) return false;
    if (rtc_state.mode < BMC_PASS_AUTO || rtc_state.mode > BMC_PASS_AWAKE ||
        rtc_state.activation > PASS_ENABLED) return false;
    if (rtc_state.blocked_count > BMC_PASS_MAX_BLOCKS) return false;
    if (rtc_state.blocked_cursor >= BMC_PASS_MAX_BLOCKS && rtc_state.blocked_count > 0) return false;
    if (rtc_state.own_len != 0 &&
        !validate_logical_frame(rtc_state.own_frame, rtc_state.own_len))
        return false;
    if (rtc_state.arena_used > BMC_PASS_ARENA_CAP || (rtc_state.arena_used & 3u)) return false;

    size_t off = 0;
    uint32_t count = 0;
    while (off < rtc_state.arena_used) {
        if (off + sizeof(bmc_pass_rec_t) > rtc_state.arena_used) return false;
        bmc_pass_rec_t rec;
        memcpy(&rec, rtc_state.arena + off, sizeof(rec));
        if (rec.frame_len < BMC_PASS_MIN_FRAME || rec.frame_len > BMC_PASS_MAX_FRAME) return false;
        size_t step = sizeof(bmc_pass_rec_t) + align4(rec.frame_len);
        if (off + step > rtc_state.arena_used) return false;
        off += step;
        ++count;
    }
    return count == rtc_state.arena_records;
}

static uint32_t compute_page_crc(const bmc_pass_flash_page_t *page)
{
    uint32_t crc = esp_rom_crc32_le(0, (const uint8_t *)page, 12);
    return esp_rom_crc32_le(crc, page->data, BMC_PASS_PAGE_DATA);
}

static bool page_valid(const bmc_pass_flash_page_t *page)
{
    if (page->magic != BMC_PASS_PAGE_MAGIC || !page->page_seq) return false;
    if (page->used_bytes > BMC_PASS_PAGE_DATA || (page->used_bytes & 3u) || !page->rec_count)
        return false;
    if (page->crc32 != compute_page_crc(page)) return false;

    size_t off = 0;
    uint16_t count = 0;
    while (off < page->used_bytes) {
        if (off + sizeof(bmc_pass_rec_t) > page->used_bytes) return false;
        bmc_pass_rec_t rec;
        memcpy(&rec, page->data + off, sizeof(rec));
        if (rec.frame_len < BMC_PASS_MIN_FRAME || rec.frame_len > BMC_PASS_MAX_FRAME) return false;
        size_t step = sizeof(bmc_pass_rec_t) + align4(rec.frame_len);
        if (off + step > page->used_bytes) return false;
        off += step;
        ++count;
    }
    return count == page->rec_count;
}

static void open_storage_partition(void)
{
    if (storage_part) return;
    storage_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x82 /* ESP_PARTITION_SUBTYPE_DATA_SPIFFS */, "storage");
    if (!storage_part)
        storage_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0xff /* ANY */, "storage");
    if (storage_part && storage_part->size >= BMC_PASS_PAGE_SIZE)
        storage_total_pages = (uint32_t)(storage_part->size / BMC_PASS_PAGE_SIZE);
    else {
        storage_part = NULL;
        storage_total_pages = 0;
    }
}

static bool write_page_verified(uint32_t slot, const bmc_pass_flash_page_t *page)
{
    size_t base = slot * BMC_PASS_PAGE_SIZE;
    if (esp_partition_erase_range(storage_part, base, BMC_PASS_PAGE_SIZE) != ESP_OK ||
        esp_partition_write(storage_part, base, page, sizeof(*page)) != ESP_OK)
        return false;
    uint8_t buf[256];
    for (size_t i = 0; i < sizeof(*page); i += sizeof(buf)) {
        if (esp_partition_read(storage_part, base + i, buf, sizeof(buf)) != ESP_OK ||
            memcmp(buf, (const uint8_t *)page + i, sizeof(buf))) return false;
    }
    return true;
}

static bool restore_undo_locked(void)
{
    if (!rollback_pending) return true;
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("ble_pass", NVS_READONLY, &nvs);
    if (err == ESP_OK) {
        size_t size = 0;
        err = nvs_get_blob(nvs, "page_undo", NULL, &size);
        if (err == ESP_OK) {
            pass_undo_t *undo = size == sizeof(*undo) ? malloc(size) : NULL;
            open_storage_partition();
            bool ok = undo && nvs_get_blob(nvs, "page_undo", undo, &size) == ESP_OK &&
                size == sizeof(*undo) && undo->slot < storage_total_pages &&
                page_valid(&undo->page) && write_page_verified(undo->slot, &undo->page);
            free(undo);
            nvs_close(nvs);
            if (!ok || save_nvs_blob("page_undo", NULL, 0) != ESP_OK) return false;
            rollback_pending = false;
            return true;
        }
        nvs_close(nvs);
    }
    if (err != ESP_ERR_NVS_NOT_FOUND) return false;
    rollback_pending = false;
    return true;
}

static bool replace_page_locked(uint32_t slot, uint32_t seq, const bmc_pass_flash_page_t *page,
                                uint16_t *old_count)
{
    pass_undo_t *undo = malloc(sizeof(*undo));
    if (!undo) return false;
    undo->slot = slot;
    bool valid = esp_partition_read(storage_part, slot * BMC_PASS_PAGE_SIZE, &undo->page,
                                    sizeof(undo->page)) == ESP_OK &&
                 page_valid(&undo->page) && undo->page.page_seq == seq;
    if (valid) {
        *old_count = undo->page.rec_count;
        rollback_pending = true;
        valid = save_nvs_blob("page_undo", undo, sizeof(*undo)) == ESP_OK;
    }
    free(undo);
    if (!valid) return false;
    if (!write_page_verified(slot, page) || save_nvs_blob("page_undo", NULL, 0) != ESP_OK) {
        (void)restore_undo_locked();
        return false;
    }
    rollback_pending = false;
    return true;
}

static void recover_flash_ring_on_cold_boot(void)
{
    open_storage_partition();
    /* A lookup failure after wakeup cannot invalidate a pending rescan. */
    if (!storage_part || !storage_total_pages) return;
    rtc_state.flash_head_seq = 0;
    rtc_state.flash_tail_seq = 0;
    rtc_state.flash_head_slot = 0;
    rtc_state.flash_records = 0;
    rtc_state.scan_pending = 1;
    if (!restore_undo_locked()) return;

    bmc_pass_flash_page_t *page = malloc(sizeof(*page));
    if (!page) return;

    uint32_t min_seq = UINT32_MAX, max_seq = 0;
    uint32_t min_slot = 0;
    uint32_t total_recs = 0;
    uint32_t max_rec_seq = 0;

    for (uint32_t slot = 0; slot < storage_total_pages; ++slot) {
        if (esp_partition_read(storage_part, slot * BMC_PASS_PAGE_SIZE, page, sizeof(*page)) != ESP_OK) {
            free(page);
            return;
        }
        if (page->magic != BMC_PASS_PAGE_MAGIC) continue;
        /* A failed CRC does not make an occupied slot free. Retry a transient
         * read once, then defer the entire index until a complete scan succeeds. */
        if (!page_valid(page) &&
            (esp_partition_read(storage_part, slot * BMC_PASS_PAGE_SIZE, page, sizeof(*page)) != ESP_OK ||
             !page_valid(page))) {
            free(page);
            return;
        }
        if (page->page_seq < min_seq) {
            min_seq = page->page_seq;
            min_slot = slot;
        }
        if (page->page_seq > max_seq) max_seq = page->page_seq;
        total_recs += page->rec_count;

        size_t off = 0;
        while (off < page->used_bytes) {
            bmc_pass_rec_t rec;
            memcpy(&rec, page->data + off, sizeof(rec));
            if (rec.seq > max_rec_seq) max_rec_seq = rec.seq;
            off += sizeof(bmc_pass_rec_t) + align4(rec.frame_len);
        }
    }
    free(page);

    rtc_state.scan_pending = 0;
    if (max_seq > 0 && min_seq <= max_seq && (max_seq - min_seq + 1u) <= storage_total_pages) {
        rtc_state.flash_head_seq = min_seq;
        rtc_state.flash_tail_seq = max_seq + 1u;
        rtc_state.flash_head_slot = min_slot;
        rtc_state.flash_records = total_recs;
        if (max_rec_seq >= rtc_state.next_seq)
            rtc_state.next_seq = max_rec_seq + 1u;
    }
}

static bool storage_ready_locked(void)
{
    if (rtc_state.scan_pending) {
        recover_flash_ring_on_cold_boot();
        rtc_seal();
    }
    return !rtc_state.scan_pending && restore_undo_locked();
}

static void load_nvs_config(void)
{
    nvs_handle_t nvs;
    if (nvs_open("ble_pass", NVS_READONLY, &nvs) != ESP_OK) return;

    esp_err_t err = nvs_get_u8(nvs, "pending_clear", &rtc_state.pending_clear);
    if ((err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) ||
        rtc_state.pending_clear == CLEAR_ALL) {
        /* Do not publish a mixture of new and old settings while recovering. */
        nvs_close(nvs);
        return;
    }
    uint8_t m = BMC_PASS_AUTO;
    if (nvs_get_u8(nvs, "mode", &m) == ESP_OK && (m == BMC_PASS_AUTO || m == BMC_PASS_AWAKE))
        rtc_state.mode = m;
    uint8_t activation;
    if (nvs_get_u8(nvs, "activation", &activation) == ESP_OK && activation <= PASS_ENABLED)
        rtc_state.activation = activation;

    size_t len = sizeof(rtc_state.own_frame);
    if (nvs_get_blob(nvs, "card", rtc_state.own_frame, &len) == ESP_OK &&
        validate_logical_frame(rtc_state.own_frame, len)) {
        rtc_state.own_len = (uint16_t)len;
    } else {
        rtc_state.own_len = 0;
    }

    uint64_t tmp_blocked[BMC_PASS_MAX_BLOCKS] = {0};
    size_t blen = sizeof(tmp_blocked);
    if (nvs_get_blob(nvs, "blocked", tmp_blocked, &blen) == ESP_OK &&
        (blen % sizeof(uint64_t)) == 0 && blen <= sizeof(tmp_blocked)) {
        uint8_t cnt = (uint8_t)(blen / sizeof(uint64_t));
        uint8_t valid_cnt = 0;
        for (uint8_t i = 0; i < cnt; ++i) {
            if (tmp_blocked[i]) rtc_state.blocked[valid_cnt++] = tmp_blocked[i];
        }
        rtc_state.blocked_count = valid_cnt;
        rtc_state.blocked_cursor = valid_cnt % BMC_PASS_MAX_BLOCKS;
    }
    nvs_close(nvs);
}

static esp_err_t save_nvs_u8(const char *key, uint8_t value)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("ble_pass", NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(nvs, key, value);
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    return err;
}

static esp_err_t save_nvs_blob(const char *key, const void *data, size_t len)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("ble_pass", NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    if (len == 0) {
        err = nvs_erase_key(nvs, key);
        if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    } else {
        err = nvs_set_blob(nvs, key, data, len);
    }
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    return err;
}

static esp_err_t reset_settings_locked(void)
{
    esp_err_t err = save_nvs_u8("activation", PASS_UNCONFIRMED);
    if (err == ESP_OK) err = save_nvs_u8("mode", BMC_PASS_AUTO);
    if (err == ESP_OK) err = save_nvs_blob("card", NULL, 0);
    if (err == ESP_OK) err = save_nvs_blob("blocked", NULL, 0);
    if (err != ESP_OK) return err;

    rtc_state.mode = BMC_PASS_AUTO;
    rtc_state.activation = PASS_UNCONFIRMED;
    stage_high_water = stage_expected = 0;
    rtc_state.own_len = 0;
    memset(rtc_state.own_frame, 0, sizeof(rtc_state.own_frame));
    memset(rtc_state.blocked, 0, sizeof(rtc_state.blocked));
    rtc_state.blocked_count = 0;
    rtc_state.blocked_cursor = 0;
    rtc_state.pocket_elapsed_ms = 0;
    tx_dirty = true;
    return ESP_OK;
}

/* The NVS intent outlives an interrupted sector erase. Check every SPP1
 * header, including orphaned pages left by older firmware. */
static esp_err_t finish_clear_locked(void)
{
    if (!rtc_state.pending_clear) return ESP_OK;
    if (rtc_state.pending_clear > CLEAR_ALL) return ESP_ERR_INVALID_STATE;
    /* Explicit clear visits all SPP1 headers, even when a corrupt payload
     * prevents indexing. Resolve any durable undo before erasing its page. */
    if (!restore_undo_locked()) return ESP_FAIL;
    open_storage_partition();
    if (!storage_part && (rtc_state.flash_records || rtc_state.scan_pending)) return ESP_FAIL;
    for (uint32_t slot = 0; slot < storage_total_pages; ++slot) {
        size_t base = slot * BMC_PASS_PAGE_SIZE;
        uint32_t magic;
        esp_err_t err = esp_partition_read(storage_part, base, &magic, sizeof(magic));
        if (err != ESP_OK) return err;
        if (magic != BMC_PASS_PAGE_MAGIC) continue;
        err = esp_partition_erase_range(storage_part, base, BMC_PASS_PAGE_SIZE);
        if (err != ESP_OK) return err;
    }
    if (rtc_state.pending_clear == CLEAR_ALL) {
        esp_err_t err = reset_settings_locked();
        if (err != ESP_OK) return err;
    }
    delivered_seq = 0;
    rtc_state.scan_pending = 0;
    rtc_state.flash_head_seq = rtc_state.flash_tail_seq = 0;
    rtc_state.flash_head_slot = 0;
    rtc_state.flash_records = 0;
    rtc_state.arena_used = 0;
    rtc_state.arena_records = 0;
    memset(rtc_state.cooldown, 0, sizeof(rtc_state.cooldown));
    rtc_state.cd_cursor = 0;
    rtc_seal();
    esp_err_t err = save_nvs_u8("pending_clear", 0);
    if (err == ESP_OK) rtc_state.pending_clear = 0;
    rtc_seal();
    return err;
}

static void lock_pass(void)
{
    if (pass_lock) xSemaphoreTake(pass_lock, portMAX_DELAY);
}

static void unlock_pass(void)
{
    if (pass_lock) xSemaphoreGive(pass_lock);
}

void bmc_pass_init(bool fast_wake)
{
    if (!pass_lock) pass_lock = xSemaphoreCreateMutex();
    lock_pass();
    if (pass_initialized) {
        unlock_pass();
        return;
    }
    delivered_seq = 0;
    stage_high_water = stage_expected = 0;
    rollback_pending = !fast_wake;
    if (rtc_valid()) {
        if (rtc_state.scan_pending) rollback_pending = true;
        sync_unread_atomic();
        if (!fast_wake) open_storage_partition();
    } else {
        memset(&rtc_state, 0, sizeof(rtc_state));
        rtc_state.mode = BMC_PASS_AUTO;
        rtc_state.next_seq = 1u;
        rollback_pending = true;
        load_nvs_config();
        recover_flash_ring_on_cold_boot();
        rtc_seal();
    }
    if (!fast_wake) {
        nvs_handle_t nvs;
        if (nvs_open("ble_pass", NVS_READONLY, &nvs) == ESP_OK) {
            (void)nvs_get_u8(nvs, "flight", &rtc_state.flight);
            nvs_close(nvs);
        }
        rtc_seal();
    }
    if (finish_clear_locked() != ESP_OK)
        ESP_LOGW(TAG, "streetpass clear pending, retry required");
    atomic_store(&flight_mode, rtc_state.flight != 0);
    tx_dirty = true;
    pass_initialized = true;
    ESP_LOGI(TAG, "init(fast=%d): mode=%u configured=%d unread=%lu",
             (int)fast_wake, (unsigned)rtc_state.mode,
             rtc_state.own_len > 0, (unsigned long)bmc_pass_unread_count());
    unlock_pass();
}

void bmc_pass_note_app_awake(void)
{
    lock_pass();
    if (rtc_state.pocket_elapsed_ms != 0) {
        rtc_state.pocket_elapsed_ms = 0;
        rtc_seal();
    }
    unlock_pass();
}

void bmc_pass_advance_time(uint32_t delta_ms, bool in_pocket)
{
    if (!delta_ms) return;
    lock_pass();
    uint64_t total_ms = (uint64_t)rtc_state.mono_rem_ms + delta_ms;
    rtc_state.mono_s += (uint32_t)(total_ms / 1000u);
    rtc_state.mono_rem_ms = (uint32_t)(total_ms % 1000u);
    if (in_pocket) {
        uint64_t p = (uint64_t)rtc_state.pocket_elapsed_ms + delta_ms;
        rtc_state.pocket_elapsed_ms = p > UINT32_MAX ? UINT32_MAX : (uint32_t)p;
    }
    rtc_seal();
    unlock_pass();
}

esp_err_t bmc_set_flight_mode(bool enabled)
{
    lock_pass();
    esp_err_t err = save_nvs_u8("flight", enabled);
    if (err == ESP_OK) {
        rtc_state.flight = enabled;
        atomic_store(&flight_mode, enabled);
        rtc_seal();
    }
    unlock_pass();
    return err;
}

static bool migrating;

#ifdef EPASS_LAYOUT_MIGRATOR
bool bmc_pass_migration_freeze(void)
{
    if (!pass_initialized || !pass_lock) return false;
    lock_pass();
    bool ready = !migrating && !rtc_state.pending_clear && storage_ready_locked() &&
                 !rtc_state.arena_records && !rtc_state.flash_records &&
                 rtc_state.flash_tail_seq == rtc_state.flash_head_seq;
    if (ready) migrating = true;
    unlock_pass();
    return ready;
}

void bmc_pass_migration_release(void)
{
    lock_pass();
    migrating = false;
    unlock_pass();
}

void bmc_pass_migration_reset_rtc(void)
{
    /* Slot indices in retained RAM belong to the 96-page ring. */
    rtc_state.magic = 0;
}
#endif

static bool pass_enabled_locked(void)
{
    return !migrating && !rtc_state.pending_clear && rtc_state.activation == PASS_ENABLED &&
           rtc_state.own_len >= BMC_PASS_MIN_FRAME && !rtc_state.flight;
}

bool bmc_pass_pocket_allowed(int bat_soc_pct, bool vbus_present, bool bat_valid)
{
    lock_pass();
    bool ok = pass_enabled_locked() && rtc_state.mode == BMC_PASS_AUTO &&
              rtc_state.pocket_elapsed_ms < BMC_PASS_POCKET_LIMIT_MS;
    unlock_pass();
    if (!ok) return false;
    if (!vbus_present && bat_valid && bat_soc_pct < BMC_PASS_MIN_SOC_PCT)
        return false;
    return true;
}

uint64_t bmc_pass_next_pocket_sleep_us(uint32_t random_word)
{
    uint64_t jitter_ms = (uint64_t)(random_word % 6001u);
    return (25000ULL + jitter_ms) * 1000ULL;
}

bmc_pass_mode_t bmc_pass_get_mode(void)
{
    lock_pass();
    bmc_pass_mode_t m = (bmc_pass_mode_t)rtc_state.mode;
    unlock_pass();
    return m;
}

bool bmc_pass_is_configured(void)
{
    lock_pass();
    bool cfg = rtc_state.own_len >= BMC_PASS_MIN_FRAME;
    unlock_pass();
    return cfg;
}

uint32_t bmc_pass_unread_count(void)
{
    return atomic_load(&cached_unread);
}

bool bmc_pass_build_tx_adv(bool awake, uint8_t *adv_out, size_t adv_cap,
                           size_t *adv_len_out, bool *was_dirty, bool clear_dirty)
{
    lock_pass();
    if (was_dirty) *was_dirty = tx_dirty;
    bool active = pass_enabled_locked() && (awake || rtc_state.mode == BMC_PASS_AUTO);
    bool ok = false;
    if (active) {
        ok = bmc_pass_encode_adv(rtc_state.own_frame, rtc_state.own_len, awake,
                                 adv_out, adv_cap, adv_len_out);
        if (ok && clear_dirty) tx_dirty = false;
    }
    unlock_pass();
    return ok;
}

static bool is_blocked_locked(uint64_t peer_id)
{
    for (uint8_t i = 0; i < rtc_state.blocked_count; ++i)
        if (rtc_state.blocked[i] == peer_id) return true;
    return false;
}

static uint16_t card_content_crc(const uint8_t *frame, size_t len)
{
    /* Exclude flags bit0 (awake/pocket) and trailing CRC16 so sleep transitions don't look like card edits. */
    uint8_t hdr[10];
    memcpy(hdr, frame, 10);
    hdr[1] &= (uint8_t)~BMC_PASS_FLAG_AWAKE;
    uint16_t crc = bmc_pass_crc16(hdr, 10);
    for (size_t i = 10; i + 2 < len; ++i) {
        crc ^= (uint16_t)frame[i] << 8;
        for (unsigned b = 0; b < 8; ++b)
            crc = (crc & 0x8000u) ? (uint16_t)((crc << 1) ^ 0x1021u) : (uint16_t)(crc << 1);
    }
    return crc;
}

static bmc_pass_cd_t *find_cooldown_locked(uint64_t peer_id)
{
    for (unsigned i = 0; i < BMC_PASS_COOLDOWN_CAP; ++i)
        if (rtc_state.cooldown[i].peer_id == peer_id) return &rtc_state.cooldown[i];
    return NULL;
}

static void record_cooldown_locked(uint64_t peer_id, uint32_t mono_s, uint16_t content_crc)
{
    bmc_pass_cd_t *cd = find_cooldown_locked(peer_id);
    if (!cd) {
        cd = &rtc_state.cooldown[rtc_state.cd_cursor % BMC_PASS_COOLDOWN_CAP];
        rtc_state.cd_cursor = (uint8_t)((rtc_state.cd_cursor + 1u) % BMC_PASS_COOLDOWN_CAP);
    }
    cd->peer_id = peer_id;
    cd->last_mono_s = mono_s;
    cd->frame_crc = content_crc;
    cd->reserved = 0;
}

static void drop_oldest_arena_record_locked(void)
{
    if (!rtc_state.arena_used || !rtc_state.arena_records) return;
    bmc_pass_rec_t rec;
    memcpy(&rec, rtc_state.arena, sizeof(rec));
    size_t step = sizeof(bmc_pass_rec_t) + align4(rec.frame_len);
    if (step >= rtc_state.arena_used) {
        rtc_state.arena_used = 0;
        rtc_state.arena_records = 0;
    } else {
        memmove(rtc_state.arena, rtc_state.arena + step, rtc_state.arena_used - step);
        rtc_state.arena_used -= (uint16_t)step;
        rtc_state.arena_records--;
    }
}

static bool spill_arena_to_flash_locked(void)
{
    open_storage_partition();
    if (!storage_part || !storage_total_pages || !rtc_state.arena_records) return false;

    bmc_pass_flash_page_t *page = calloc(1, sizeof(*page));
    if (!page) return false;

    size_t off = 0;
    uint16_t count = 0;
    while (off < rtc_state.arena_used) {
        bmc_pass_rec_t rec;
        memcpy(&rec, rtc_state.arena + off, sizeof(rec));
        size_t step = sizeof(bmc_pass_rec_t) + align4(rec.frame_len);
        if (off + step > BMC_PASS_PAGE_DATA) break;
        off += step;
        ++count;
    }
    if (!count) {
        free(page);
        return false;
    }

    uint32_t active_pages = rtc_state.flash_tail_seq - rtc_state.flash_head_seq;
    uint32_t slot = (rtc_state.flash_head_slot + active_pages) % storage_total_pages;
    uint32_t tail = rtc_state.flash_tail_seq ? rtc_state.flash_tail_seq : 1u;
    page->magic = BMC_PASS_PAGE_MAGIC;
    page->page_seq = tail;
    page->used_bytes = (uint16_t)off;
    page->rec_count = count;
    memcpy(page->data, rtc_state.arena, off);
    page->crc32 = compute_page_crc(page);

    uint16_t retired = 0;
    bool full = active_pages == storage_total_pages;
    bool ok = full ? replace_page_locked(slot, rtc_state.flash_head_seq, page, &retired)
                   : write_page_verified(slot, page);
    free(page);
    if (!ok) return false;

    if (!active_pages) rtc_state.flash_head_seq = tail;
    if (full) {
        rtc_state.flash_head_slot = (slot + 1u) % storage_total_pages;
        rtc_state.flash_head_seq++;
        rtc_state.flash_records -= retired;
    }
    rtc_state.flash_tail_seq = tail + 1u;
    rtc_state.flash_records += count;

    size_t remain = rtc_state.arena_used - off;
    if (remain) memmove(rtc_state.arena, rtc_state.arena + off, remain);
    rtc_state.arena_used = (uint16_t)remain;
    rtc_state.arena_records -= count;
    return true;
}

static bool ensure_arena_space_locked(size_t need)
{
    while ((size_t)rtc_state.arena_used + need > BMC_PASS_ARENA_CAP && rtc_state.arena_records > 0) {
        if (spill_arena_to_flash_locked()) continue;
        /* Only the RTC-only build deliberately evicts a single record. */
        if (storage_part) return false;
        drop_oldest_arena_record_locked();
    }
    return true;
}

bool bmc_pass_ingest_adv(const uint8_t *adv_data, size_t adv_len, int8_t rssi,
                         uint32_t unix_ts, bool *is_fresh_peer)
{
    if (is_fresh_peer) *is_fresh_peer = false;
    uint8_t frame[BMC_PASS_MAX_FRAME];
    size_t frame_len = 0;
    if (!bmc_pass_decode_adv(adv_data, adv_len, frame, sizeof(frame), &frame_len))
        return false;

    uint64_t peer_id = read_peer_id(frame);
    lock_pass();
    if (!pass_enabled_locked() || !storage_ready_locked()) {
        unlock_pass();
        return false;
    }
    if (read_peer_id(rtc_state.own_frame) == peer_id) {
        unlock_pass();
        return false;
    }
    if (is_blocked_locked(peer_id)) {
        unlock_pass();
        return false;
    }

    if (!unix_ts) {
        time_t now_t = time(NULL);
        if (now_t >= 1577836800) unix_ts = (uint32_t)now_t;
    }

    /* Search existing record in RTC arena for deduplication. */
    uint16_t content_crc = card_content_crc(frame, frame_len);
    size_t off = 0;
    while (off < rtc_state.arena_used) {
        bmc_pass_rec_t rec;
        memcpy(&rec, rtc_state.arena + off, sizeof(rec));
        size_t old_step = sizeof(bmc_pass_rec_t) + align4(rec.frame_len);
        const uint8_t *old_frame = rtc_state.arena + off + sizeof(bmc_pass_rec_t);
        if (read_peer_id(old_frame) == peer_id) {
            size_t new_step = sizeof(bmc_pass_rec_t) + align4(frame_len);
            if (rtc_state.arena_used - old_step + new_step > BMC_PASS_ARENA_CAP) {
                /* Do not remove the previous version or update its cooldown
                 * until its replacement fits. A spill can move this peer. */
                if (!ensure_arena_space_locked(new_step - old_step)) {
                    unlock_pass();
                    return false;
                }
                rtc_seal();
                off = 0;
                continue;
            }
            bool past_cooldown = rtc_state.mono_s >= rec.last_mono_s + BMC_PASS_COOLDOWN_S;
            if (past_cooldown) {
                if (rec.meet_count < UINT16_MAX) rec.meet_count++;
                rec.last_mono_s = rtc_state.mono_s;
                if (is_fresh_peer) *is_fresh_peer = true;
            }
            record_cooldown_locked(peer_id, rec.last_mono_s, content_crc);
            if (rssi > rec.best_rssi) rec.best_rssi = rssi;
            if (unix_ts) rec.last_seen_ts = unix_ts;
            rec.rx_flags = frame[1];

            size_t tail = rtc_state.arena_used - off - old_step;
            if (new_step != old_step && tail)
                memmove(rtc_state.arena + off + new_step, rtc_state.arena + off + old_step, tail);
            rtc_state.arena_used = (uint16_t)(rtc_state.arena_used - old_step + new_step);
            rec.frame_len = (uint16_t)frame_len;
            memcpy(rtc_state.arena + off, &rec, sizeof(rec));
            memset(rtc_state.arena + off + sizeof(rec), 0, align4(frame_len));
            memcpy(rtc_state.arena + off + sizeof(rec), frame, frame_len);
            rtc_seal();
            unlock_pass();
            return true;
        }
        off += old_step;
    }

    /* Check post-pop 30-minute cooldown ring so continuous live draining doesn't re-count every 5s. */
    uint16_t init_meet_count = 1u;
    uint32_t anchor_mono_s = rtc_state.mono_s;
    bmc_pass_cd_t *cd = find_cooldown_locked(peer_id);
    if (cd && rtc_state.mono_s < cd->last_mono_s + BMC_PASS_COOLDOWN_S) {
        if (cd->frame_crc == content_crc) {
            unlock_pass();
            return false;
        }
        /* Peer edited their card within the cooldown window: deliver profile refresh with count=0. */
        init_meet_count = 0u;
        anchor_mono_s = cd->last_mono_s;
    }

    size_t step = sizeof(bmc_pass_rec_t) + align4(frame_len);
    if (!ensure_arena_space_locked(step) || (size_t)rtc_state.arena_used + step > BMC_PASS_ARENA_CAP) {
        unlock_pass();
        return false;
    }

    record_cooldown_locked(peer_id, anchor_mono_s, content_crc);
    bmc_pass_rec_t rec = {
        .seq = rtc_state.next_seq ? rtc_state.next_seq++ : ++rtc_state.next_seq,
        .last_seen_ts = unix_ts,
        .last_mono_s = anchor_mono_s,
        .first_mono_s = anchor_mono_s,
        .meet_count = init_meet_count,
        .frame_len = (uint16_t)frame_len,
        .best_rssi = rssi,
        .rx_flags = frame[1],
        .reserved = 0,
    };
    uint8_t *dst = rtc_state.arena + rtc_state.arena_used;
    memset(dst, 0, step);
    memcpy(dst, &rec, sizeof(rec));
    memcpy(dst + sizeof(rec), frame, frame_len);
    rtc_state.arena_used += (uint16_t)step;
    rtc_state.arena_records++;
    if (is_fresh_peer) *is_fresh_peer = true;
    rtc_seal();
    unlock_pass();
    return true;
}

typedef struct {
    bool     active;
    uint8_t  addr[7];
    uint8_t  sid;
    int8_t   rssi;
    uint16_t len;
    uint32_t seq_age;
    uint8_t  buf[512];
} bmc_pass_reasm_t;

static bmc_pass_reasm_t reasm_slots[4];
static uint32_t reasm_clock;

static bool has_pass_magic_prefix(const uint8_t *data, size_t len)
{
    size_t pos = 0;
    while (pos < len) {
        uint8_t ad_len = data[pos];
        if (!ad_len) break;
        if (pos + 4u < len) {
            const uint8_t *ad = data + pos + 1u;
            if (ad_len >= 4u && ad[0] == 0xffu &&
                ad[1] == BMC_PASS_COMPANY_LO && ad[2] == BMC_PASS_COMPANY_HI &&
                ad[3] == BMC_PASS_FRAME_TYPE)
                return true;
        }
        if (pos + 1u + ad_len > len) break;
        pos += 1u + ad_len;
    }
    return false;
}

bool bmc_pass_ingest_ext_disc(const uint8_t addr[7], uint8_t sid, uint8_t data_status,
                              const uint8_t *data, size_t len, int8_t rssi,
                              uint32_t unix_ts, bool *is_fresh_peer)
{
    if (is_fresh_peer) *is_fresh_peer = false;
    if (!addr || (!data && len)) return false;

    int match = -1;
    for (int i = 0; i < 4; ++i) {
        if (reasm_slots[i].active && reasm_slots[i].sid == sid &&
            memcmp(reasm_slots[i].addr, addr, 7) == 0) {
            match = i;
            break;
        }
    }

    if (data_status == BMC_PASS_EXT_DISC_TRUNCATED) {
        if (match >= 0) reasm_slots[match].active = false;
        return false;
    }

    if (match < 0 && data_status == BMC_PASS_EXT_DISC_COMPLETE) {
        if (!has_pass_magic_prefix(data, len)) return false;
        return bmc_pass_ingest_adv(data, len, rssi, unix_ts, is_fresh_peer);
    }

    if (match < 0) {
        /* Only allocate a reassembly slot if the first fragment starts a 0xE9A5 0x02 frame. */
        if (!has_pass_magic_prefix(data, len) || len > sizeof(reasm_slots[0].buf))
            return false;
        int victim = 0;
        for (int i = 0; i < 4; ++i) {
            if (!reasm_slots[i].active) { victim = i; break; }
            if (reasm_slots[i].seq_age < reasm_slots[victim].seq_age) victim = i;
        }
        reasm_slots[victim].active = true;
        memcpy(reasm_slots[victim].addr, addr, 7);
        reasm_slots[victim].sid = sid;
        reasm_slots[victim].rssi = rssi;
        reasm_slots[victim].len = (uint16_t)len;
        reasm_slots[victim].seq_age = ++reasm_clock;
        memcpy(reasm_slots[victim].buf, data, len);
        return false;
    }

    bmc_pass_reasm_t *slot = &reasm_slots[match];
    if ((size_t)slot->len + len > sizeof(slot->buf)) {
        slot->active = false;
        return false;
    }
    if (len) {
        memcpy(slot->buf + slot->len, data, len);
        slot->len += (uint16_t)len;
    }
    if (rssi > slot->rssi) slot->rssi = rssi;
    slot->seq_age = ++reasm_clock;

    if (data_status == BMC_PASS_EXT_DISC_COMPLETE) {
        slot->active = false;
        return bmc_pass_ingest_adv(slot->buf, slot->len, slot->rssi, unix_ts, is_fresh_peer);
    }
    return false;
}

bmc_pass_rf_tier_t bmc_pass_compute_rf_tier(bool app_ready, bool ble_connected,
                                            bool high_throughput_busy)
{
    lock_pass();
    bool enabled = pass_enabled_locked();
    unlock_pass();
    if (!enabled || !app_ready) return BMC_PASS_RF_OFF;
    if (high_throughput_busy) return BMC_PASS_RF_L3;
    if (ble_connected) return BMC_PASS_RF_L2;
    return BMC_PASS_RF_L1;
}

void bmc_pass_set_rf_status(bmc_pass_rf_tier_t target, bool adv_active, bool scan_active,
                            int adv_err, int scan_err)
{
    bool expected = target == BMC_PASS_RF_L1 || target == BMC_PASS_RF_L2;
    bool applied = !adv_err && !scan_err && adv_active == expected && scan_active == expected;
    /* Keep status replies consistent without holding the pass lock across GAP calls. */
    lock_pass();
    rf_target = target;
    rf_adv_active = adv_active;
    rf_adv_err = adv_err;
    rf_scan_err = scan_err;
    atomic_store(&rf_scan_active, scan_active);
    atomic_store(&current_rf_tier, applied ? target : BMC_PASS_RF_PARTIAL);
    unlock_pass();
}

bool bmc_pass_scan_active(void)
{
    return atomic_load(&rf_scan_active);
}

void bmc_pass_set_rf_tier(bmc_pass_rf_tier_t tier)
{
    bool active = tier == BMC_PASS_RF_L1 || tier == BMC_PASS_RF_L2;
    bmc_pass_set_rf_status(tier, active, active, 0, 0);
}

bmc_pass_rf_tier_t bmc_pass_get_rf_tier(void)
{
    return (bmc_pass_rf_tier_t)atomic_load(&current_rf_tier);
}

static const char *mode_name(bmc_pass_mode_t m)
{
    return m == BMC_PASS_AWAKE ? "awake" : "auto";
}

static const char *rf_tier_name(bmc_pass_rf_tier_t t)
{
    switch (t) {
    case BMC_PASS_RF_L1: return "L1";
    case BMC_PASS_RF_L2: return "L2";
    case BMC_PASS_RF_L3: return "L3";
    case BMC_PASS_RF_PARTIAL: return "partial";
    default:             return "off";
    }
}

static size_t base64_encode(const uint8_t *src, size_t len, char *dst, size_t cap)
{
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t need = ((len + 2u) / 3u) * 4u;
    if (cap < need + 1u) return 0;
    size_t o = 0;
    for (size_t i = 0; i < len; i += 3u) {
        uint32_t v = (uint32_t)src[i] << 16;
        if (i + 1u < len) v |= (uint32_t)src[i + 1u] << 8;
        if (i + 2u < len) v |= (uint32_t)src[i + 2u];
        dst[o++] = tbl[(v >> 18) & 63u];
        dst[o++] = tbl[(v >> 12) & 63u];
        dst[o++] = (i + 1u < len) ? tbl[(v >> 6) & 63u] : '=';
        dst[o++] = (i + 2u < len) ? tbl[v & 63u] : '=';
    }
    dst[o] = '\0';
    return o;
}

static int b64_val(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static bool decode_chunk(const char *text, uint8_t *out, size_t cap, size_t *out_len)
{
    if (!strncmp(text, "b64:", 4)) {
        const char *s = text + 4;
        size_t slen = strlen(s);
        if (!slen || (slen & 3u)) return false;
        size_t o = 0;
        for (size_t i = 0; i < slen; i += 4u) {
            int a = b64_val(s[i]), b = b64_val(s[i + 1]);
            int c = s[i + 2] == '=' ? -2 : b64_val(s[i + 2]);
            int d = s[i + 3] == '=' ? -2 : b64_val(s[i + 3]);
            if (a < 0 || b < 0 || c == -1 || d == -1) return false;
            if (c == -2 && (d != -2 || i + 4u != slen)) return false;
            if (d == -2 && i + 4u != slen) return false;
            uint32_t v = ((uint32_t)a << 18) | ((uint32_t)b << 12) |
                         ((uint32_t)(c > 0 ? c : 0) << 6) | (uint32_t)(d > 0 ? d : 0);
            if (o >= cap) return false;
            out[o++] = (uint8_t)(v >> 16);
            if (c != -2) {
                if (o >= cap) return false;
                out[o++] = (uint8_t)(v >> 8);
            }
            if (d != -2) {
                if (o >= cap) return false;
                out[o++] = (uint8_t)v;
            }
        }
        *out_len = o;
        return true;
    }

    size_t slen = strlen(text);
    if (!slen || (slen & 1u) || slen / 2u > cap) return false;
    for (size_t i = 0; i < slen; i += 2u) {
        unsigned hi, lo;
        char c0 = text[i], c1 = text[i + 1];
        if (c0 >= '0' && c0 <= '9') hi = (unsigned)(c0 - '0');
        else if (c0 >= 'a' && c0 <= 'f') hi = (unsigned)(c0 - 'a' + 10);
        else if (c0 >= 'A' && c0 <= 'F') hi = (unsigned)(c0 - 'A' + 10);
        else return false;
        if (c1 >= '0' && c1 <= '9') lo = (unsigned)(c1 - '0');
        else if (c1 >= 'a' && c1 <= 'f') lo = (unsigned)(c1 - 'a' + 10);
        else if (c1 >= 'A' && c1 <= 'F') lo = (unsigned)(c1 - 'A' + 10);
        else return false;
        out[i / 2u] = (uint8_t)((hi << 4) | lo);
    }
    *out_len = slen / 2u;
    return true;
}

static void write_status_locked(char *response, size_t capacity)
{
    char pid[17] = "0000000000000000";
    if (rtc_state.own_len >= BMC_PASS_MIN_FRAME)
        format_peer_id(read_peer_id(rtc_state.own_frame), pid);
    uint32_t flash_pages = rtc_state.flash_tail_seq > rtc_state.flash_head_seq ?
                           (rtc_state.flash_tail_seq - rtc_state.flash_head_seq) : 0;
    int n = snprintf(response, capacity,
             "{\"mode\":\"%s\",\"configured\":%s,\"enabled\":%s,\"confirmed\":%s,"
             "\"peer_id\":\"%s\",\"rf\":\"%s\","
             "\"unread\":%lu,\"rtc_records\":%lu,\"flash_records\":%lu,"
             "\"flash_pages\":%lu,\"pocket_s\":%lu,\"blocked\":%u}",
             mode_name((bmc_pass_mode_t)rtc_state.mode),
             rtc_state.own_len >= BMC_PASS_MIN_FRAME ? "true" : "false",
             rtc_state.activation == PASS_ENABLED ? "true" : "false",
             rtc_state.activation != PASS_UNCONFIRMED ? "true" : "false",
             pid, rf_tier_name(bmc_pass_get_rf_tier()),
             (unsigned long)(rtc_state.arena_records + rtc_state.flash_records),
             (unsigned long)rtc_state.arena_records,
             (unsigned long)rtc_state.flash_records,
             (unsigned long)flash_pages,
             (unsigned long)(rtc_state.pocket_elapsed_ms / 1000u),
             (unsigned)rtc_state.blocked_count);
    if (n <= 0 || (size_t)n >= capacity) return;
    /* Some diagnostic callers provide only enough space for the original status. */
    size_t left = capacity - (size_t)n + 1;
    int added = snprintf(response + n - 1, left,
                         ",\"rf_target\":\"%s\",\"rf_adv\":%s,\"rf_scan\":%s,"
                         "\"rf_adv_err\":%d,\"rf_scan_err\":%d}",
                         rf_tier_name(rf_target), rf_adv_active ? "true" : "false",
                         bmc_pass_scan_active() ? "true" : "false", rf_adv_err, rf_scan_err);
    if (added < 0 || (size_t)added >= left) memcpy(response + n - 1, "}", 2);
}

static esp_err_t set_pass_option_locked(const char *key, uint8_t *setting, uint8_t value,
                                        char *response, size_t capacity)
{
    if (*setting != value) {
        esp_err_t err = save_nvs_u8(key, value);
        if (err != ESP_OK) {
            snprintf(response, capacity, "nvs error: %d", (int)err);
            return err;
        }
        *setting = value;
        tx_dirty = true;
        rtc_seal();
    }
    write_status_locked(response, capacity);
    return ESP_OK;
}

static void purge_peer_from_arena_locked(uint64_t peer_id)
{
    size_t off = 0;
    while (off < rtc_state.arena_used) {
        bmc_pass_rec_t rec;
        memcpy(&rec, rtc_state.arena + off, sizeof(rec));
        size_t step = sizeof(bmc_pass_rec_t) + align4(rec.frame_len);
        const uint8_t *frame = rtc_state.arena + off + sizeof(bmc_pass_rec_t);
        if (read_peer_id(frame) == peer_id) {
            size_t tail = rtc_state.arena_used - (off + step);
            if (tail) memmove(rtc_state.arena + off, rtc_state.arena + off + step, tail);
            rtc_state.arena_used -= (uint16_t)step;
            rtc_state.arena_records--;
            continue;
        }
        off += step;
    }
}

static esp_err_t ack_records_locked(uint32_t ack_seq)
{
    if (!ack_seq) return ESP_OK;

    /* 1. Retire acknowledged flash pages / records. */
    if (rtc_state.flash_tail_seq > rtc_state.flash_head_seq) {
        open_storage_partition();
        bmc_pass_flash_page_t *page = storage_part ? malloc(sizeof(*page)) : NULL;
        if (!page) return ESP_FAIL;
        while (rtc_state.flash_tail_seq > rtc_state.flash_head_seq) {
            uint32_t slot = rtc_state.flash_head_slot;
            esp_err_t err = esp_partition_read(storage_part, slot * BMC_PASS_PAGE_SIZE, page, sizeof(*page));
            if (err != ESP_OK || !page_valid(page) || page->page_seq != rtc_state.flash_head_seq) {
                free(page);
                return err != ESP_OK ? err : ESP_ERR_INVALID_CRC;
            }
            size_t off = 0;
            uint16_t acked_cnt = 0;
            while (off < page->used_bytes) {
                bmc_pass_rec_t rec;
                memcpy(&rec, page->data + off, sizeof(rec));
                if (rec.seq > ack_seq) break;
                off += sizeof(bmc_pass_rec_t) + align4(rec.frame_len);
                ++acked_cnt;
            }
            if (!acked_cnt) break;
            if (off >= page->used_bytes) {
                err = esp_partition_erase_range(storage_part, slot * BMC_PASS_PAGE_SIZE, BMC_PASS_PAGE_SIZE);
                if (err != ESP_OK) {
                    free(page);
                    return err;
                }
                if (rtc_state.flash_records >= page->rec_count)
                    rtc_state.flash_records -= page->rec_count;
                else
                    rtc_state.flash_records = 0;
                rtc_state.flash_head_slot = (slot + 1u) % storage_total_pages;
                rtc_state.flash_head_seq++;
            } else {
                size_t remain = page->used_bytes - off;
                memmove(page->data, page->data + off, remain);
                memset(page->data + remain, 0, BMC_PASS_PAGE_DATA - remain);
                page->used_bytes = (uint16_t)remain;
                page->rec_count -= acked_cnt;
                page->crc32 = compute_page_crc(page);
                uint16_t old_count;
                if (!replace_page_locked(slot, rtc_state.flash_head_seq, page, &old_count)) {
                    free(page);
                    return ESP_FAIL;
                }
                rtc_state.flash_records -= acked_cnt;
                break;
            }
        }
        free(page);
        if (rtc_state.flash_head_seq >= rtc_state.flash_tail_seq) {
            rtc_state.flash_head_seq = rtc_state.flash_tail_seq = 0;
            rtc_state.flash_head_slot = 0;
            rtc_state.flash_records = 0;
        }
    }

    /* 2. Retire acknowledged RTC arena records. */
    size_t off = 0;
    uint32_t removed = 0;
    while (off < rtc_state.arena_used) {
        bmc_pass_rec_t rec;
        memcpy(&rec, rtc_state.arena + off, sizeof(rec));
        if (rec.seq > ack_seq) break;
        off += sizeof(bmc_pass_rec_t) + align4(rec.frame_len);
        ++removed;
    }
    if (off > 0) {
        size_t remain = rtc_state.arena_used - off;
        if (remain) memmove(rtc_state.arena, rtc_state.arena + off, remain);
        rtc_state.arena_used = (uint16_t)remain;
        rtc_state.arena_records = rtc_state.arena_records > removed ? (rtc_state.arena_records - removed) : 0;
    }
    return ESP_OK;
}

static bool append_json_item(char *buf, size_t cap, size_t *pos, bool first,
                             const bmc_pass_rec_t *rec, const uint8_t *frame)
{
    /* The SPI command task has a 4 KiB stack. Encode the frame in the reply
     * instead of keeping both a base64 copy and a complete JSON item here. */
    if (rec->frame_len > BMC_PASS_MAX_FRAME) return false;
    uint32_t span_s = rec->last_mono_s >= rec->first_mono_s ? (rec->last_mono_s - rec->first_mono_s) : 0;
    unsigned span_m = (unsigned)((span_s / 60u) > 65535u ? 65535u : (span_s / 60u));
    char prefix[128];
    int n = snprintf(prefix, sizeof(prefix),
                     "%s{\"seq\":%lu,\"ts\":%lu,\"count\":%u,\"span_m\":%u,\"rssi\":%d,\"awake\":%u,\"b64\":\"",
                     first ? "" : ",",
                     (unsigned long)rec->seq, (unsigned long)rec->last_seen_ts,
                     (unsigned)rec->meet_count, span_m, (int)rec->best_rssi,
                     (rec->rx_flags & BMC_PASS_FLAG_AWAKE) ? 1u : 0u);
    if (n <= 0 || (size_t)n >= sizeof(prefix)) return false;
    /* Leave room for the item suffix and the caller's closing array and NUL.
     * A full reply must not advance the delivered sequence past this item. */
    size_t encoded = ((rec->frame_len + 2u) / 3u) * 4u;
    if (*pos > cap || cap - *pos < (size_t)n + encoded + 5u) return false;
    char *item = buf + *pos;
    if (!base64_encode(frame, rec->frame_len, item + n, encoded + 1u)) return false;
    memcpy(item, prefix, (size_t)n);
    memcpy(item + n + encoded, "\"}", 2);
    *pos += (size_t)n + encoded + 2u;
    return true;
}

static esp_err_t handle_pop_locked(uint32_t ack_seq, char *response, size_t capacity)
{
    if (capacity < 64) return ESP_ERR_INVALID_SIZE;
    if (rtc_state.pending_clear) return ESP_ERR_INVALID_STATE;
    if (ack_seq > delivered_seq) {
        snprintf(response, capacity, "streetpass ack exceeds delivered range");
        return ESP_ERR_INVALID_ARG;
    }
    if (!storage_ready_locked()) return ESP_FAIL;
    esp_err_t err = ack_records_locked(ack_seq);
    rtc_seal();
    if (err != ESP_OK) {
        snprintf(response, capacity, "streetpass ack failed");
        return err;
    }

    delivered_seq = ack_seq;
    uint32_t last = ack_seq;
    uint32_t total_unread = rtc_state.arena_records + rtc_state.flash_records;
    int hdr = snprintf(response, capacity, "{\"unread\":%lu,\"items\":[", (unsigned long)total_unread);
    if (hdr <= 0 || (size_t)hdr + 3u > capacity) return ESP_ERR_INVALID_SIZE;
    size_t pos = (size_t)hdr;
    bool first = true;
    bool full = false;

    /* Emit oldest flash records first. */
    if (rtc_state.flash_tail_seq > rtc_state.flash_head_seq) {
        open_storage_partition();
        bmc_pass_flash_page_t *page = storage_part ? malloc(sizeof(*page)) : NULL;
        uint32_t pages = rtc_state.flash_tail_seq - rtc_state.flash_head_seq;
        if (!page) {
            snprintf(response, capacity, "streetpass page unavailable");
            return ESP_FAIL;
        }
        for (uint32_t i = 0; !full && i < pages; ++i) {
            uint32_t slot = (rtc_state.flash_head_slot + i) % storage_total_pages;
            if (esp_partition_read(storage_part, slot * BMC_PASS_PAGE_SIZE, page, sizeof(*page)) != ESP_OK ||
                !page_valid(page) || page->page_seq != rtc_state.flash_head_seq + i) {
                free(page);
                snprintf(response, capacity, "streetpass page read failed");
                return ESP_FAIL;
            }
            size_t off = 0;
            while (off < page->used_bytes) {
                bmc_pass_rec_t rec;
                memcpy(&rec, page->data + off, sizeof(rec));
                const uint8_t *frame = page->data + off + sizeof(bmc_pass_rec_t);
                if (!is_blocked_locked(read_peer_id(frame))) {
                    if (!append_json_item(response, capacity, &pos, first, &rec, frame)) {
                        full = true;
                        break;
                    }
                    first = false;
                    last = rec.seq;
                }
                off += sizeof(bmc_pass_rec_t) + align4(rec.frame_len);
            }
        }
        free(page);
    }

    /* Then emit RTC arena records. */
    size_t off = 0;
    while (!full && off < rtc_state.arena_used) {
        bmc_pass_rec_t rec;
        memcpy(&rec, rtc_state.arena + off, sizeof(rec));
        const uint8_t *frame = rtc_state.arena + off + sizeof(bmc_pass_rec_t);
        if (!is_blocked_locked(read_peer_id(frame))) {
            if (!append_json_item(response, capacity, &pos, first, &rec, frame))
                break;
            first = false;
            last = rec.seq;
        }
        off += sizeof(bmc_pass_rec_t) + align4(rec.frame_len);
    }

    memcpy(response + pos, "]}", 3);
    delivered_seq = last;
    return ESP_OK;
}

esp_err_t bmc_pass_command(const char *request, char *response, size_t capacity)
{
    return bmc_pass_command_from(0, request, response, capacity);
}

esp_err_t bmc_pass_command_from(uint64_t owner, const char *request, char *response, size_t capacity)
{
    if (!request || !response || capacity < 32) return ESP_ERR_INVALID_ARG;
    if (!pass_initialized) bmc_pass_init(false);

    /* While an incomplete reset owns the settings, allow only queries and
     * explicit retries. A later write must not be silently undone on boot. */
    if (strcmp(request, "ble-pass-status") && strcmp(request, "ble-pass-clear") &&
        strcmp(request, "ble-pass-reset")) {
        lock_pass();
        bool pending = rtc_state.pending_clear == CLEAR_ALL;
        unlock_pass();
        if (pending) {
            snprintf(response, capacity, "streetpass reset pending, retry");
            return ESP_ERR_INVALID_STATE;
        }
    }
    if (!strcmp(request, "ble-pass-status")) {
        lock_pass();
        write_status_locked(response, capacity);
        unlock_pass();
        return ESP_OK;
    }

    /* A maximum-size card cannot fit in one encrypted control reply after base64. */
    if (!strncmp(request, "ble-pass-read ", 14)) {
        const char *p = request + 14;
        char *end;
        unsigned long offset = strtoul(p, &end, 10);
        if (end == p || *end || offset >= BMC_PASS_MAX_FRAME) return ESP_ERR_INVALID_ARG;
        lock_pass();
        size_t total = rtc_state.own_len;
        size_t n = total > offset ? total - offset : 0;
        if (n > 108) n = 108;
        char chunk[145];
        bool ok = n && base64_encode(rtc_state.own_frame + offset, n, chunk, sizeof(chunk));
        unlock_pass();
        if (!ok) return ESP_ERR_INVALID_STATE;
        int len = snprintf(response, capacity, "%u %s", (unsigned)total, chunk);
        return len > 0 && (size_t)len < capacity ? ESP_OK : ESP_ERR_INVALID_SIZE;
    }

    if (!strcmp(request, "ble-pass-get")) {
        lock_pass();
        char b64[648] = "";
        if (rtc_state.own_len >= BMC_PASS_MIN_FRAME)
            (void)base64_encode(rtc_state.own_frame, rtc_state.own_len, b64, sizeof(b64));
        int n = snprintf(response, capacity, "{\"mode\":\"%s\",\"configured\":%s,\"b64\":\"%s\"}",
                         mode_name((bmc_pass_mode_t)rtc_state.mode),
                         rtc_state.own_len >= BMC_PASS_MIN_FRAME ? "true" : "false", b64);
        unlock_pass();
        return (n > 0 && (size_t)n < capacity) ? ESP_OK : ESP_ERR_INVALID_SIZE;
    }

    if (!strncmp(request, "ble-pass-enable ", 16)) {
        const char *arg = request + 16;
        bool confirm = !strcmp(arg, "on confirm");
        bool enable = confirm || !strcmp(arg, "on");
        if (!enable && strcmp(arg, "off")) return ESP_ERR_INVALID_ARG;
        lock_pass();
        if (enable && !confirm && rtc_state.activation == PASS_UNCONFIRMED) {
            unlock_pass();
            snprintf(response, capacity, "streetpass confirmation required");
            return ESP_ERR_INVALID_STATE;
        }
        uint8_t next = enable ? PASS_ENABLED :
                       rtc_state.activation == PASS_UNCONFIRMED ? PASS_UNCONFIRMED : PASS_DISABLED;
        esp_err_t err = set_pass_option_locked("activation", &rtc_state.activation, next, response, capacity);
        unlock_pass();
        return err;
    }

    if (!strncmp(request, "ble-pass-mode ", 14)) {
        uint8_t mode;
        if (!strcmp(request + 14, "awake")) mode = BMC_PASS_AWAKE;
        else if (!strcmp(request + 14, "auto")) mode = BMC_PASS_AUTO;
        else return ESP_ERR_INVALID_ARG;
        lock_pass();
        esp_err_t err = set_pass_option_locked("mode", &rtc_state.mode, mode, response, capacity);
        unlock_pass();
        return err;
    }

    if (!strncmp(request, "ble-pass-put ", 13)) {
        const char *p = request + 13;
        char *end = NULL;
        unsigned long offset = strtoul(p, &end, 10);
        if (end == p || *end != ' ' || offset >= BMC_PASS_MAX_FRAME) {
            snprintf(response, capacity, "invalid offset");
            return ESP_ERR_INVALID_ARG;
        }
        uint8_t chunk[BMC_PASS_MAX_FRAME];
        size_t chunk_len = 0;
        if (!decode_chunk(end + 1, chunk, BMC_PASS_MAX_FRAME - offset, &chunk_len) || !chunk_len) {
            snprintf(response, capacity, "invalid chunk data");
            return ESP_ERR_INVALID_ARG;
        }
        lock_pass();
        /* Only a new first fragment may take ownership. A retransmission
         * on the same transport must agree with every byte already staged.
         * Legacy writers have no transaction ID: cancel ambiguous overlaps. */
        if (!offset) {
            if (!stage_high_water || stage_owner != owner) stage_expected = 0;
            stage_owner = owner;
            stage_high_water = 0;
        }
        if (stage_owner != owner || offset != stage_high_water) {
            unlock_pass();
            snprintf(response, capacity, "card upload out of sequence");
            return ESP_ERR_INVALID_STATE;
        }
        size_t overlap = stage_expected - offset;
        if (overlap > chunk_len) overlap = chunk_len;
        if (memcmp(stage_buf + offset, chunk, overlap)) {
            stage_high_water = stage_expected = 0;
            unlock_pass();
            snprintf(response, capacity, "conflicting card upload, restart");
            return ESP_ERR_INVALID_STATE;
        }
        memcpy(stage_buf + offset, chunk, chunk_len);
        stage_high_water = (uint16_t)(offset + chunk_len);
        if (stage_high_water > stage_expected) stage_expected = stage_high_water;
        snprintf(response, capacity, "{\"staged\":%u}", (unsigned)stage_high_water);
        unlock_pass();
        return ESP_OK;
    }

    if (!strncmp(request, "ble-pass-commit ", 16)) {
        const char *p = request + 16;
        char *end = NULL;
        unsigned long total = strtoul(p, &end, 10);
        if (end == p || total < BMC_PASS_MIN_FRAME || total > BMC_PASS_MAX_FRAME) {
            snprintf(response, capacity, "invalid frame length");
            return ESP_ERR_INVALID_ARG;
        }
        if (*end) return ESP_ERR_INVALID_ARG;

        lock_pass();
        if (stage_owner != owner || !stage_high_water) {
            unlock_pass();
            snprintf(response, capacity, "no matching card upload");
            return ESP_ERR_INVALID_STATE;
        }
        if (stage_high_water != total || stage_expected != total ||
            !validate_logical_frame(stage_buf, total)) {
            stage_high_water = stage_expected = 0;
            unlock_pass();
            snprintf(response, capacity, "staged card failed validation");
            return ESP_ERR_INVALID_CRC;
        }
        if (rtc_state.own_len != total || memcmp(rtc_state.own_frame, stage_buf, total)) {
            esp_err_t err = save_nvs_blob("card", stage_buf, total);
            if (err != ESP_OK) {
                unlock_pass();
                snprintf(response, capacity, "nvs card save failed: %d", (int)err);
                return err;
            }
            memcpy(rtc_state.own_frame, stage_buf, total);
            rtc_state.own_len = (uint16_t)total;
            tx_dirty = true;
            rtc_seal();
        }
        stage_high_water = stage_expected = 0;
        write_status_locked(response, capacity);
        unlock_pass();
        return ESP_OK;
    }

    if (!strcmp(request, "ble-pass-clear") || !strcmp(request, "ble-pass-reset")) {
        bool full_reset = !strcmp(request, "ble-pass-reset");
        lock_pass();
        esp_err_t err = ESP_OK;
        uint8_t intent = full_reset ? CLEAR_ALL : CLEAR_RECORDS;
        if (rtc_state.pending_clear < intent) {
            err = save_nvs_u8("pending_clear", intent);
            if (err == ESP_OK) {
                rtc_state.pending_clear = intent;
                rtc_seal();
            }
        }
        if (err == ESP_OK) err = finish_clear_locked();
        if (err != ESP_OK) {
            snprintf(response, capacity, "streetpass clear failed, retry");
            unlock_pass();
            return err;
        }
        write_status_locked(response, capacity);
        unlock_pass();
        return ESP_OK;
    }

    if (!strcmp(request, "ble-pass-pop") || !strncmp(request, "ble-pass-pop ", 13)) {
        uint32_t ack_seq = 0;
        if (request[12] == ' ') {
            char *end = NULL;
            unsigned long v = strtoul(request + 13, &end, 10);
            if (end == request + 13 || *end != '\0' || v > UINT32_MAX)
                return ESP_ERR_INVALID_ARG;
            ack_seq = (uint32_t)v;
        }
        lock_pass();
        esp_err_t err = handle_pop_locked(ack_seq, response, capacity);
        unlock_pass();
        return err;
    }

    bool block = !strncmp(request, "ble-pass-block ", 15);
    if (block || !strncmp(request, "ble-pass-unblock ", 17)) {
        const char *arg = request + (block ? 15 : 17);
        bool all = !block && !strcmp(arg, "all");
        uint64_t id = 0;
        if (!all && !parse_peer_id_hex(arg, &id)) {
            snprintf(response, capacity, "expected 16-hex non-zero peer_id");
            return ESP_ERR_INVALID_ARG;
        }
        lock_pass();
        uint64_t next[BMC_PASS_MAX_BLOCKS];
        memcpy(next, rtc_state.blocked, sizeof(next));
        uint8_t count = rtc_state.blocked_count, cursor = rtc_state.blocked_cursor;
        if (all) {
            memset(next, 0, sizeof(next));
            count = cursor = 0;
        } else if (block && !is_blocked_locked(id)) {
            if (count < BMC_PASS_MAX_BLOCKS) {
                next[count++] = id;
                cursor = count % BMC_PASS_MAX_BLOCKS;
            } else {
                next[cursor] = id;
                cursor = (cursor + 1u) % BMC_PASS_MAX_BLOCKS;
            }
        } else if (!block) {
            for (uint8_t i = 0; i < count; ++i) {
                if (next[i] != id) continue;
                memmove(next + i, next + i + 1, (count - i - 1u) * sizeof(*next));
                next[--count] = 0;
                cursor = count % BMC_PASS_MAX_BLOCKS;
                break;
            }
        }
        if (count != rtc_state.blocked_count || memcmp(next, rtc_state.blocked, sizeof(next))) {
            esp_err_t err = save_nvs_blob("blocked", next, count * sizeof(*next));
            if (err != ESP_OK) {
                snprintf(response, capacity, "nvs blocked save failed: %d", (int)err);
                unlock_pass();
                return err;
            }
            memcpy(rtc_state.blocked, next, sizeof(next));
            rtc_state.blocked_count = count;
            rtc_state.blocked_cursor = cursor;
        }
        if (block) purge_peer_from_arena_locked(id);
        rtc_seal();
        write_status_locked(response, capacity);
        unlock_pass();
        return ESP_OK;
    }

    snprintf(response, capacity, "unknown ble-pass command");
    return ESP_ERR_INVALID_ARG;
}
