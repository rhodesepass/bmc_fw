#include "ble_sec.h"
#include "ble_crypto.h"
#include "identity.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "bmc_time.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#endif

typedef struct __attribute__((packed)) {
    uint8_t ver;
    uint8_t flags;
    uint8_t name_len;
    uint8_t reserved;
    uint32_t lru_gen;
    uint32_t created_s;
    uint8_t bond_id[8];
    uint8_t ltk[32];
    char client_name[20];
} ble_bond_record_t;

_Static_assert(sizeof(ble_bond_record_t) == 72, "ble_bond_record_t must be 72 bytes");

enum {
    PAIR_WINDOW_MS = 120000u,
    NC_CONFIRM_TIMEOUT_MS = 30000u,
    RESCUE_KEY_TIMEOUT_MS = 15000u,
    RESUME_BACKOFF_MS = 2000u,
    RESUME_FAIL_LIMIT = 5u,
    PAIR_FAIL_LIMIT = 3u,
    LRU_FLUSH_DELTA = 16u,
};

typedef enum {
    HS_IDLE = 0,
    HS_RESUME_WAIT_FIN,
    HS_PAIR_WAIT_NONCE,
    HS_PAIR_WAIT_CONFIRM,
    HS_PAIR_WAIT_USER,
} hs_state_t;

typedef struct {
    bool valid;
    ble_bond_record_t rec;
    uint32_t nvs_lru_gen;
} bond_slot_t;

static uint8_t dev_mac[6];
static char dev_id[13];
static char dev_default_name[11];
static char dev_alias[BLE_SEC_ALIAS_MAX + 1];
static bond_slot_t bonds[BLE_SEC_MAX_BONDS];
static uint32_t global_lru_gen;

static bool flag_rescue, flag_app_ready, adv_dirty;

/* Regular pairing window (opened by D1s UI via SPI ble-pair-open). */
static bool pair_window_open;
static uint64_t pair_window_until;
static uint8_t pair_ticket_raw[16];
static char pair_ticket_b64[23];
static bool pair_ticket_used;
static unsigned pair_window_fails;

/* Active BLE connection security state. */
static uint32_t cur_conn_id;
static uint16_t cur_mtu = 23;
static bool cur_authenticated;
static int cur_bond_slot = -1;
static uint8_t sess_k_c2s[16], sess_k_s2c[16], sess_conn_salt[4];
static uint32_t c2s_seq[10], s2c_seq[10];

/* Handshake scratch state. */
static hs_state_t hs_state;
static uint8_t hs_mode;
static uint32_t hs_session_id;
static uint64_t hs_wait_until;
static ble_crypto_p256_key_t hs_sk;
static uint8_t hs_pk_c[65], hs_pk_s[65];
static uint8_t hs_nc[16], hs_ns[16];
static uint8_t hs_cand_ltk[32], hs_cand_c2s[16], hs_cand_s2c[16], hs_cand_conf[32], hs_cand_salt[4];
static uint8_t hs_prev_bond_id[8];
static char hs_client_name[25];
static uint32_t hs_nc_code;
static int hs_resume_slot = -1;

/* Recently completed pairing info for D1s UI ble-pair-status polling. */
static bool last_paired_valid;
static char last_paired_name[25];
static uint8_t last_paired_bond_id[8];

/* Cached 0x0a read reply. */
static bool auth_reply_valid;
static bool auth_notify_pending;
static uint8_t auth_reply_buf[BLE_SEC_AUTH_MAX];
static size_t auth_reply_len;

/* Resume brute-force rate limiting. */
static unsigned resume_fails;
static uint64_t resume_blocked_until;

#ifdef ESP_PLATFORM
static SemaphoreHandle_t sec_lock;
static void lock_sec(void) { if (sec_lock) xSemaphoreTake(sec_lock, portMAX_DELAY); }
static void unlock_sec(void) { if (sec_lock) xSemaphoreGive(sec_lock); }
#else
static void lock_sec(void) {}
static void unlock_sec(void) {}
static char mock_nvs_alias[BLE_SEC_ALIAS_MAX + 1];
static bool mock_nvs_bond_present[BLE_SEC_MAX_BONDS];
static ble_bond_record_t mock_nvs_bonds[BLE_SEC_MAX_BONDS];
static uint32_t mock_unix_time;
void ble_sec_test_reset_nvs(void)
{
    memset(mock_nvs_alias, 0, sizeof(mock_nvs_alias));
    memset(mock_nvs_bond_present, 0, sizeof(mock_nvs_bond_present));
    memset(mock_nvs_bonds, 0, sizeof(mock_nvs_bonds));
    mock_unix_time = 0;
}
void ble_sec_test_set_unix_time(uint32_t unix_s) { mock_unix_time = unix_s; }
#endif

static uint32_t current_unix_s(void)
{
#ifdef ESP_PLATFORM
    char buf[96];
    if (bmc_time_command("time-status", buf, sizeof(buf)) == ESP_OK) {
        int valid = 0, automatic = 0, offset = 0;
        unsigned long rev = 0;
        long long epoch = 0;
        if (sscanf(buf, "%d %d %d %lu %lld", &valid, &automatic, &offset, &rev, &epoch) == 5 &&
            valid && epoch > 0 && epoch < 0xffffffffLL)
            return (uint32_t)epoch;
    }
    return 0;
#else
    return mock_unix_time;
#endif
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void encode_b64url_16(const uint8_t in[16], char out[23])
{
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    uint32_t bits = 0;
    unsigned rem = 0;
    char *p = out;
    for (unsigned i = 0; i < 16; ++i) {
        bits = (bits << 8) | in[i];
        rem += 8;
        while (rem >= 6) {
            rem -= 6;
            *p++ = alphabet[(bits >> rem) & 63u];
        }
    }
    *p++ = alphabet[(bits << (6 - rem)) & 63u];
    *p = 0;
}

static void format_hex(const uint8_t *in, size_t n, char *out)
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < n; ++i) {
        out[2 * i] = hex[in[i] >> 4];
        out[2 * i + 1] = hex[in[i] & 15u];
    }
    out[2 * n] = 0;
}

static bool parse_hex_8(const char *s, uint8_t out[8])
{
    if (!s || strlen(s) != 16) return false;
    for (unsigned i = 0; i < 8; ++i) {
        unsigned v = 0;
        for (unsigned j = 0; j < 2; ++j) {
            char c = s[2 * i + j];
            unsigned d;
            if (c >= '0' && c <= '9') d = (unsigned)(c - '0');
            else if (c >= 'a' && c <= 'f') d = (unsigned)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') d = (unsigned)(c - 'A' + 10);
            else return false;
            v = (v << 4) | d;
        }
        out[i] = (uint8_t)v;
    }
    return true;
}

static bool is_all_zero(const uint8_t *p, size_t n)
{
    uint8_t acc = 0;
    for (size_t i = 0; i < n; ++i) acc |= p[i];
    return acc == 0;
}

bool ble_sec_valid_utf8_text(const char *s, size_t len)
{
    if (!s) return false;
    size_t i = 0;
    while (i < len) {
        uint8_t c = (uint8_t)s[i];
        if (c < 0x20 || c == 0x7f) return false;
        if (c < 0x80) {
            ++i;
        } else if ((c & 0xe0u) == 0xc0u) {
            if (i + 1 >= len) return false;
            uint8_t c1 = (uint8_t)s[i + 1];
            if ((c1 & 0xc0u) != 0x80u) return false;
            uint32_t cp = ((uint32_t)(c & 0x1fu) << 6) | (c1 & 0x3fu);
            if (cp < 0x80u) return false;
            i += 2;
        } else if ((c & 0xf0u) == 0xe0u) {
            if (i + 2 >= len) return false;
            uint8_t c1 = (uint8_t)s[i + 1], c2 = (uint8_t)s[i + 2];
            if ((c1 & 0xc0u) != 0x80u || (c2 & 0xc0u) != 0x80u) return false;
            uint32_t cp = ((uint32_t)(c & 0x0fu) << 12) | ((uint32_t)(c1 & 0x3fu) << 6) | (c2 & 0x3fu);
            if (cp < 0x800u || (cp >= 0xd800u && cp <= 0xdfffu)) return false;
            i += 3;
        } else if ((c & 0xf8u) == 0xf0u) {
            if (i + 3 >= len) return false;
            uint8_t c1 = (uint8_t)s[i + 1], c2 = (uint8_t)s[i + 2], c3 = (uint8_t)s[i + 3];
            if ((c1 & 0xc0u) != 0x80u || (c2 & 0xc0u) != 0x80u || (c3 & 0xc0u) != 0x80u) return false;
            uint32_t cp = ((uint32_t)(c & 0x07u) << 18) | ((uint32_t)(c1 & 0x3fu) << 12) |
                          ((uint32_t)(c2 & 0x3fu) << 6) | (c3 & 0x3fu);
            if (cp < 0x10000u || cp > 0x10ffffu) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

size_t ble_sec_utf8_truncate(const char *s, size_t max_bytes, char *out)
{
    if (!s || !out || !max_bytes) {
        if (out) out[0] = 0;
        return 0;
    }
    size_t len = strlen(s);
    if (len <= max_bytes) {
        memcpy(out, s, len + 1);
        return len;
    }
    size_t cut = max_bytes;
    while (cut > 0 && (((uint8_t)s[cut] & 0xc0u) == 0x80u))
        --cut;
    memcpy(out, s, cut);
    out[cut] = 0;
    return cut;
}

static size_t json_escape(const char *src, char *out, size_t cap)
{
    size_t used = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p; ++p) {
        if (*p == '"' || *p == '\\' || *p < 0x20) {
            if (used + (*p < 0x20 ? 6 : 2) >= cap) break;
            if (*p == '"' || *p == '\\') {
                out[used++] = '\\';
                out[used++] = (char)*p;
            } else {
                used += (size_t)snprintf(out + used, cap - used, "\\u%04x", *p);
            }
        } else {
            if (used + 1 >= cap) break;
            out[used++] = (char)*p;
        }
    }
    if (cap) out[used] = 0;
    return used;
}

static bool nvs_save_alias(const char *alias)
{
#ifdef ESP_PLATFORM
    nvs_handle_t h;
    if (nvs_open("ble_cfg", NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t err = *alias ? nvs_set_str(h, "alias", alias) : nvs_erase_key(h, "alias");
    if (!*alias && err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK;
#else
    snprintf(mock_nvs_alias, sizeof(mock_nvs_alias), "%s", alias);
    return true;
#endif
}

static void nvs_load_all(void)
{
    memset(dev_alias, 0, sizeof(dev_alias));
    memset(bonds, 0, sizeof(bonds));
    global_lru_gen = 0;
#ifdef ESP_PLATFORM
    nvs_handle_t h;
    if (nvs_open("ble_cfg", NVS_READONLY, &h) == ESP_OK) {
        size_t sz = sizeof(dev_alias);
        if (nvs_get_str(h, "alias", dev_alias, &sz) != ESP_OK ||
            !ble_sec_valid_utf8_text(dev_alias, strlen(dev_alias)))
            dev_alias[0] = 0;
        nvs_close(h);
    }
    if (nvs_open("ble_bonds", NVS_READONLY, &h) == ESP_OK) {
        for (unsigned i = 0; i < BLE_SEC_MAX_BONDS; ++i) {
            char key[4];
            snprintf(key, sizeof(key), "b%u", i);
            size_t sz = sizeof(ble_bond_record_t);
            ble_bond_record_t rec;
            if (nvs_get_blob(h, key, &rec, &sz) == ESP_OK &&
                sz == sizeof(rec) && rec.ver == 1 &&
                rec.name_len <= sizeof(rec.client_name) && !is_all_zero(rec.bond_id, 8)) {
                bonds[i].valid = true;
                bonds[i].rec = rec;
                bonds[i].nvs_lru_gen = rec.lru_gen;
                if (rec.lru_gen > global_lru_gen) global_lru_gen = rec.lru_gen;
            }
        }
        nvs_close(h);
    }
#else
    snprintf(dev_alias, sizeof(dev_alias), "%s", mock_nvs_alias);
    for (unsigned i = 0; i < BLE_SEC_MAX_BONDS; ++i) {
        if (mock_nvs_bond_present[i] && mock_nvs_bonds[i].ver == 1 &&
            !is_all_zero(mock_nvs_bonds[i].bond_id, 8)) {
            bonds[i].valid = true;
            bonds[i].rec = mock_nvs_bonds[i];
            bonds[i].nvs_lru_gen = mock_nvs_bonds[i].lru_gen;
            if (mock_nvs_bonds[i].lru_gen > global_lru_gen)
                global_lru_gen = mock_nvs_bonds[i].lru_gen;
        }
    }
#endif
}

/* A failed LRU flush must stay dirty so the next flush can retry it. */
static bool nvs_save_bond_slot(unsigned slot, const ble_bond_record_t *record)
{
    if (slot >= BLE_SEC_MAX_BONDS || !record) return false;
#ifdef ESP_PLATFORM
    nvs_handle_t h;
    if (nvs_open("ble_bonds", NVS_READWRITE, &h) != ESP_OK) return false;
    char key[4];
    snprintf(key, sizeof(key), "b%u", slot);
    esp_err_t err = nvs_set_blob(h, key, record, sizeof(*record));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) return false;
#else
    mock_nvs_bond_present[slot] = true;
    mock_nvs_bonds[slot] = *record;
#endif
    bonds[slot].nvs_lru_gen = record->lru_gen;
    return true;
}

/* Keep the live slot usable for a retry until its removal is confirmed. */
static bool nvs_remove_bond_slot(unsigned slot)
{
    if (slot >= BLE_SEC_MAX_BONDS) return false;
#ifdef ESP_PLATFORM
    nvs_handle_t h;
    if (nvs_open("ble_bonds", NVS_READWRITE, &h) != ESP_OK) return false;
    char key[4];
    snprintf(key, sizeof(key), "b%u", slot);
    esp_err_t err = nvs_erase_key(h, key);
    if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) return false;
#else
    mock_nvs_bond_present[slot] = false;
    ble_zeroize(&mock_nvs_bonds[slot], sizeof(mock_nvs_bonds[slot]));
#endif
    ble_zeroize(&bonds[slot], sizeof(bonds[slot]));
    return true;
}

static void reset_handshake_locked(void)
{
    ble_crypto_p256_destroy(&hs_sk);
    hs_state = HS_IDLE;
    hs_mode = 0;
    hs_wait_until = 0;
    hs_nc_code = 0;
    hs_resume_slot = -1;
    ble_zeroize(hs_pk_c, sizeof(hs_pk_c));
    ble_zeroize(hs_pk_s, sizeof(hs_pk_s));
    ble_zeroize(hs_nc, sizeof(hs_nc));
    ble_zeroize(hs_ns, sizeof(hs_ns));
    ble_zeroize(hs_cand_ltk, sizeof(hs_cand_ltk));
    ble_zeroize(hs_cand_c2s, sizeof(hs_cand_c2s));
    ble_zeroize(hs_cand_s2c, sizeof(hs_cand_s2c));
    ble_zeroize(hs_cand_conf, sizeof(hs_cand_conf));
    ble_zeroize(hs_cand_salt, sizeof(hs_cand_salt));
    ble_zeroize(hs_prev_bond_id, sizeof(hs_prev_bond_id));
    memset(hs_client_name, 0, sizeof(hs_client_name));
}

static void close_pair_window_locked(void)
{
    if (pair_window_open) adv_dirty = true;
    pair_window_open = false;
    pair_window_until = 0;
    pair_ticket_used = true;
    pair_window_fails = 0;
    ble_zeroize(pair_ticket_raw, sizeof(pair_ticket_raw));
    ble_zeroize(pair_ticket_b64, sizeof(pair_ticket_b64));
}

static size_t set_auth_reply_locked(const uint8_t *data, size_t len, uint8_t *out, size_t out_cap)
{
    if (len > sizeof(auth_reply_buf)) len = sizeof(auth_reply_buf);
    memcpy(auth_reply_buf, data, len);
    auth_reply_len = len;
    auth_reply_valid = true;
    if (out && out_cap >= len) {
        memcpy(out, data, len);
        return len;
    }
    return 0;
}

static size_t set_auth_error_locked(uint8_t err_code, uint8_t *out, size_t out_cap)
{
    uint8_t pkt[2] = {BLE_AUTH_OP_ERROR, err_code};
    return set_auth_reply_locked(pkt, sizeof(pkt), out, out_cap);
}

static size_t build_hello_json_locked(uint64_t now_ms, uint8_t *out, size_t cap)
{
    if (pair_window_open && now_ms >= pair_window_until)
        close_pair_window_locked();
    char esc_name[BLE_SEC_ALIAS_MAX * 2 + 1];
    json_escape(dev_alias, esc_name, sizeof(esc_name));
    char model[EPASS_MODEL_MAX * 2 + 1];
    json_escape(boot_model, model, sizeof(model));
    int n = snprintf((char *)out, cap,
                     "{\"v\":1,\"id\":\"%s\",\"model\":\"%s\",\"name\":\"%s\","
                     "\"platform\":\"" EPASS_PLATFORM "\","
                     "\"pairable\":%s,\"rescue\":%s,\"app_ready\":%s}",
                     dev_id, model, esc_name,
                     pair_window_open ? "true" : "false",
                     flag_rescue ? "true" : "false",
                     flag_app_ready ? "true" : "false");
    if (n < 0 || (size_t)n >= cap) return 0;
    return (size_t)n;
}

static int find_bond_by_id_locked(const uint8_t bond_id[8])
{
    if (is_all_zero(bond_id, 8)) return -1;
    for (unsigned i = 0; i < BLE_SEC_MAX_BONDS; ++i) {
        if (bonds[i].valid && ble_ct_equal(bonds[i].rec.bond_id, bond_id, 8))
            return (int)i;
    }
    return -1;
}

static int select_bond_slot_locked(const uint8_t prev_bond_id[8])
{
    int existing = find_bond_by_id_locked(prev_bond_id);
    if (existing >= 0) return existing;
    for (unsigned i = 0; i < BLE_SEC_MAX_BONDS; ++i)
        if (!bonds[i].valid) return (int)i;
    unsigned oldest = 0;
    for (unsigned i = 1; i < BLE_SEC_MAX_BONDS; ++i)
        if (bonds[i].rec.lru_gen < bonds[oldest].rec.lru_gen)
            oldest = i;
    return (int)oldest;
}

static bool activate_session_locked(const uint8_t k_c2s[16], const uint8_t k_s2c[16],
                                    const uint8_t salt[4], int slot)
{
    memcpy(sess_k_c2s, k_c2s, 16);
    memcpy(sess_k_s2c, k_s2c, 16);
    memcpy(sess_conn_salt, salt, 4);
    memset(c2s_seq, 0, sizeof(c2s_seq));
    memset(s2c_seq, 0, sizeof(s2c_seq));
    cur_authenticated = true;
    cur_bond_slot = slot;
    return true;
}

static size_t finalize_pair_locked(uint8_t *out, size_t out_cap)
{
    uint8_t bond_id[8];
    do {
        ble_crypto_random(bond_id, sizeof(bond_id));
    } while (is_all_zero(bond_id, sizeof(bond_id)) || find_bond_by_id_locked(bond_id) >= 0);

    int slot = select_bond_slot_locked(hs_prev_bond_id);
    ble_bond_record_t rec = {0};
    rec.ver = 1;
    rec.lru_gen = global_lru_gen + 1;
    rec.created_s = current_unix_s();
    memcpy(rec.bond_id, bond_id, 8);
    memcpy(rec.ltk, hs_cand_ltk, 32);
    char trunc[21];
    size_t nlen = ble_sec_utf8_truncate(hs_client_name, sizeof(rec.client_name), trunc);
    rec.name_len = (uint8_t)nlen;
    memcpy(rec.client_name, trunc, nlen);

    /* Keep the previous binding available until the replacement is durable. */
    if (!nvs_save_bond_slot((unsigned)slot, &rec)) {
        ble_zeroize(&rec, sizeof(rec));
        last_paired_valid = false;
        if (hs_mode != BLE_PAIR_MODE_RESCUE) close_pair_window_locked();
        reset_handshake_locked();
        return set_auth_error_locked(BLE_AUTH_ERR_AUTH_FAILED, out, out_cap);
    }
    bonds[slot].rec = rec;
    bonds[slot].valid = true;
    global_lru_gen = rec.lru_gen;
    ble_zeroize(&rec, sizeof(rec));

    /* Compute tag_s = HMAC-SHA256(k_conf, "PAIR-S2C" || bond_id || N_C || N_S)[0..15] */
    uint8_t msg[8 + 8 + 16 + 16];
    memcpy(msg, "PAIR-S2C", 8);
    memcpy(msg + 8, bond_id, 8);
    memcpy(msg + 16, hs_nc, 16);
    memcpy(msg + 32, hs_ns, 16);
    uint8_t mac[32];
    ble_crypto_hmac_sha256(hs_cand_conf, 32, msg, sizeof(msg), mac);

    activate_session_locked(hs_cand_c2s, hs_cand_s2c, hs_cand_salt, slot);

    last_paired_valid = true;
    snprintf(last_paired_name, sizeof(last_paired_name), "%s", hs_client_name);
    memcpy(last_paired_bond_id, bond_id, 8);

    if (hs_mode == BLE_PAIR_MODE_QR || hs_mode == BLE_PAIR_MODE_NC)
        close_pair_window_locked();

    uint8_t done[26];
    done[0] = BLE_AUTH_OP_PAIR_STATUS;
    done[1] = 0x00; /* DONE */
    memcpy(done + 2, bond_id, 8);
    memcpy(done + 10, mac, 16);

    ble_zeroize(mac, sizeof(mac));
    reset_handshake_locked();
    return set_auth_reply_locked(done, sizeof(done), out, out_cap);
}

static bool compute_pair_commit(const uint8_t pk_s[65], const uint8_t pk_c[65],
                                const uint8_t ns[16], uint8_t out[32])
{
    uint8_t buf[19 + 65 + 65 + 16];
    memcpy(buf, "epass-ble-commit-v1", 19);
    memcpy(buf + 19, pk_s, 65);
    memcpy(buf + 84, pk_c, 65);
    memcpy(buf + 149, ns, 16);
    return ble_crypto_sha256(buf, sizeof(buf), out);
}

static uint32_t compute_nc_code(void)
{
    uint8_t buf[15 + 6 + 65 + 65 + 16 + 16];
    memcpy(buf, "epass-ble-nc-v1", 15);
    memcpy(buf + 15, dev_mac, 6);
    memcpy(buf + 21, hs_pk_c, 65);
    memcpy(buf + 86, hs_pk_s, 65);
    memcpy(buf + 151, hs_nc, 16);
    memcpy(buf + 167, hs_ns, 16);
    uint8_t hash[32];
    ble_crypto_sha256(buf, sizeof(buf), hash);
    return get_be32(hash) % 1000000u;
}

static void note_pair_failure_locked(void)
{
    if (pair_window_open) {
        if (++pair_window_fails >= PAIR_FAIL_LIMIT)
            close_pair_window_locked();
    }
}

bool ble_sec_init(const uint8_t bt_mac[6])
{
#ifdef ESP_PLATFORM
    if (!sec_lock) sec_lock = xSemaphoreCreateMutex();
    if (!sec_lock) return false;
#endif
    if (!ble_crypto_init()) return false;
    lock_sec();
    memcpy(dev_mac, bt_mac, 6);
    format_hex(dev_mac, 6, dev_id);
    snprintf(dev_default_name, sizeof(dev_default_name), "EPASS-%02X%02X", dev_mac[4], dev_mac[5]);
    cur_conn_id = 0;
    cur_mtu = 23;
    cur_authenticated = false;
    cur_bond_slot = -1;
    auth_reply_valid = false;
    auth_notify_pending = false;
    pair_window_open = false;
    last_paired_valid = false;
    resume_fails = 0;
    resume_blocked_until = 0;
    flag_rescue = false;
    flag_app_ready = false;
    adv_dirty = true;
    reset_handshake_locked();
    nvs_load_all();
    unlock_sec();
    return true;
}

void ble_sec_set_runtime_flags(bool rescue_mode, bool app_ready)
{
    lock_sec();
    if (flag_rescue != rescue_mode || flag_app_ready != app_ready) {
        flag_rescue = rescue_mode;
        flag_app_ready = app_ready;
        adv_dirty = true;
    }
    unlock_sec();
}

void ble_sec_on_connect(uint32_t conn_id, uint16_t mtu)
{
    lock_sec();
    cur_conn_id = conn_id;
    cur_mtu = mtu;
    cur_authenticated = false;
    cur_bond_slot = -1;
    auth_reply_valid = false;
    auth_notify_pending = false;
    ble_zeroize(sess_k_c2s, sizeof(sess_k_c2s));
    ble_zeroize(sess_k_s2c, sizeof(sess_k_s2c));
    ble_zeroize(sess_conn_salt, sizeof(sess_conn_salt));
    memset(c2s_seq, 0, sizeof(c2s_seq));
    memset(s2c_seq, 0, sizeof(s2c_seq));
    reset_handshake_locked();
    unlock_sec();
}

void ble_sec_on_mtu(uint32_t conn_id, uint16_t mtu)
{
    lock_sec();
    if (conn_id == cur_conn_id) cur_mtu = mtu;
    unlock_sec();
}

void ble_sec_on_disconnect(void)
{
    lock_sec();
    cur_conn_id = 0;
    cur_mtu = 23;
    cur_authenticated = false;
    cur_bond_slot = -1;
    auth_reply_valid = false;
    auth_notify_pending = false;
    ble_zeroize(sess_k_c2s, sizeof(sess_k_c2s));
    ble_zeroize(sess_k_s2c, sizeof(sess_k_s2c));
    ble_zeroize(sess_conn_salt, sizeof(sess_conn_salt));
    memset(c2s_seq, 0, sizeof(c2s_seq));
    memset(s2c_seq, 0, sizeof(s2c_seq));
    reset_handshake_locked();
    unlock_sec();
}

bool ble_sec_is_authenticated(uint32_t conn_id)
{
    lock_sec();
    bool ok = cur_authenticated && conn_id && conn_id == cur_conn_id;
    unlock_sec();
    return ok;
}

bool ble_sec_active_bond(uint32_t conn_id, uint8_t id[8])
{
    lock_sec();
    bool ok = cur_authenticated && conn_id && conn_id == cur_conn_id &&
              cur_bond_slot >= 0 && bonds[cur_bond_slot].valid;
    if (ok) memcpy(id, bonds[cur_bond_slot].rec.bond_id, 8);
    unlock_sec();
    return ok;
}

bool ble_sec_need_fast_adv(void)
{
    lock_sec();
    bool fast = pair_window_open || flag_rescue;
    unlock_sec();
    return fast;
}

uint8_t ble_sec_adv_flags(void)
{
    lock_sec();
    uint8_t f = 0;
    if (pair_window_open || flag_rescue) f |= BLE_ADV_FLAG_PAIRABLE;
    if (flag_rescue) f |= BLE_ADV_FLAG_RESCUE;
    if (flag_app_ready) f |= BLE_ADV_FLAG_APP_READY;
    if (dev_alias[0]) f |= BLE_ADV_FLAG_HAS_ALIAS;
    unlock_sec();
    return f;
}

void ble_sec_device_id(char out[13])
{
    lock_sec();
    memcpy(out, dev_id, 13);
    unlock_sec();
}

void ble_sec_default_name(char out[11])
{
    lock_sec();
    memcpy(out, dev_default_name, 11);
    unlock_sec();
}

bool ble_sec_get_alias(char out[BLE_SEC_ALIAS_MAX + 1])
{
    lock_sec();
    memcpy(out, dev_alias, sizeof(dev_alias));
    bool has = dev_alias[0] != 0;
    unlock_sec();
    return has;
}

bool ble_sec_has_alias(void)
{
    lock_sec();
    bool has = dev_alias[0] != 0;
    unlock_sec();
    return has;
}

void ble_sec_scan_name(char out[30], bool *is_complete)
{
    lock_sec();
    if (!dev_alias[0]) {
        memcpy(out, dev_default_name, sizeof(dev_default_name));
        if (is_complete) *is_complete = true;
    } else {
        size_t len = strlen(dev_alias);
        if (len <= 29) {
            memcpy(out, dev_alias, len + 1);
            if (is_complete) *is_complete = true;
        } else {
            ble_sec_utf8_truncate(dev_alias, 29, out);
            if (is_complete) *is_complete = false;
        }
    }
    unlock_sec();
}

bool ble_sec_take_adv_dirty(void)
{
    lock_sec();
    bool dirty = adv_dirty;
    adv_dirty = false;
    unlock_sec();
    return dirty;
}

size_t ble_sec_auth_read(uint32_t conn_id, uint64_t now_ms, uint8_t *out, size_t capacity)
{
    lock_sec();
    size_t len = 0;
    if (conn_id && conn_id == cur_conn_id) {
        if (auth_reply_valid) {
            len = auth_reply_len <= capacity ? auth_reply_len : capacity;
            memcpy(out, auth_reply_buf, len);
        } else {
            len = build_hello_json_locked(now_ms, out, capacity);
        }
    }
    unlock_sec();
    return len;
}

size_t ble_sec_auth_write(uint32_t conn_id, uint64_t now_ms, const uint8_t *in, size_t len,
                          uint8_t *reply, size_t reply_cap)
{
    lock_sec();
    size_t out_len = 0;
    if (!conn_id || conn_id != cur_conn_id || !in || !len) {
        out_len = set_auth_error_locked(BLE_AUTH_ERR_BAD_PACKET, reply, reply_cap);
        goto done;
    }
    if (pair_window_open && now_ms >= pair_window_until)
        close_pair_window_locked();

    uint8_t op = in[0];
    if (op == BLE_AUTH_OP_HELLO) {
        if (len != 2 || in[1] != 0x01) {
            out_len = set_auth_error_locked(BLE_AUTH_ERR_BAD_PACKET, reply, reply_cap);
            goto done;
        }
        reset_handshake_locked();
        auth_reply_valid = false;
        uint8_t hello[BLE_SEC_AUTH_MAX];
        size_t hlen = build_hello_json_locked(now_ms, hello, sizeof(hello));
        out_len = set_auth_reply_locked(hello, hlen, reply, reply_cap);
        goto done;
    }

    if (cur_mtu < 128) {
        out_len = set_auth_error_locked(BLE_AUTH_ERR_BAD_PACKET, reply, reply_cap);
        goto done;
    }

    if (op == BLE_AUTH_OP_RESUME_INIT) {
        reset_handshake_locked();
        if (len != 91 || in[1] != 0x01) {
            out_len = set_auth_error_locked(BLE_AUTH_ERR_BAD_PACKET, reply, reply_cap);
            goto done;
        }
        if (resume_blocked_until && now_ms < resume_blocked_until) {
            out_len = set_auth_error_locked(BLE_AUTH_ERR_RATE_LIMITED, reply, reply_cap);
            goto done;
        }
        const uint8_t *bond_id = in + 2;
        const uint8_t *nc = in + 10;
        const uint8_t *pk_c = in + 26;
        if (!ble_crypto_p256_validate_pub(pk_c)) {
            out_len = set_auth_error_locked(BLE_AUTH_ERR_BAD_PACKET, reply, reply_cap);
            goto done;
        }
        int slot = find_bond_by_id_locked(bond_id);
        if (slot < 0) {
            if (++resume_fails >= RESUME_FAIL_LIMIT)
                resume_blocked_until = now_ms + RESUME_BACKOFF_MS;
            out_len = set_auth_error_locked(BLE_AUTH_ERR_UNKNOWN_BOND, reply, reply_cap);
            goto done;
        }
        if (!ble_crypto_p256_keygen(&hs_sk, hs_pk_s)) {
            out_len = set_auth_error_locked(BLE_AUTH_ERR_BAD_PACKET, reply, reply_cap);
            goto done;
        }
        uint8_t z[32];
        if (!ble_crypto_p256_ecdh(&hs_sk, pk_c, z)) {
            reset_handshake_locked();
            out_len = set_auth_error_locked(BLE_AUTH_ERR_BAD_PACKET, reply, reply_cap);
            goto done;
        }
        ble_crypto_random(hs_ns, 16);
        ble_crypto_random(hs_cand_salt, 4);
        memcpy(hs_nc, nc, 16);
        memcpy(hs_pk_c, pk_c, 65);
        hs_resume_slot = slot;

        uint8_t salt[32], ikm[64];
        memcpy(salt, hs_nc, 16);
        memcpy(salt + 16, hs_ns, 16);
        memcpy(ikm, z, 32);
        memcpy(ikm + 32, bonds[slot].rec.ltk, 32);

        uint8_t info[19 + 6 + 8 + 65 + 65 + 4];
        memcpy(info, "epass-ble-resume-v1", 19);
        memcpy(info + 19, dev_mac, 6);
        memcpy(info + 25, bond_id, 8);
        memcpy(info + 33, hs_pk_c, 65);
        memcpy(info + 98, hs_pk_s, 65);
        memcpy(info + 163, hs_cand_salt, 4);

        uint8_t okm[64];
        bool ok = ble_crypto_hkdf_sha256(salt, sizeof(salt), ikm, sizeof(ikm),
                                         info, sizeof(info), okm, sizeof(okm));
        ble_zeroize(z, sizeof(z));
        ble_zeroize(ikm, sizeof(ikm));
        if (!ok) {
            reset_handshake_locked();
            out_len = set_auth_error_locked(BLE_AUTH_ERR_BAD_PACKET, reply, reply_cap);
            goto done;
        }
        memcpy(hs_cand_c2s, okm, 16);
        memcpy(hs_cand_s2c, okm + 16, 16);
        memcpy(hs_cand_conf, okm + 32, 32);
        ble_zeroize(okm, sizeof(okm));
        ble_crypto_p256_destroy(&hs_sk);

        uint8_t mac_msg[3 + 16 + 16], mac[32];
        memcpy(mac_msg, "S2C", 3);
        memcpy(mac_msg + 3, hs_nc, 16);
        memcpy(mac_msg + 19, hs_ns, 16);
        ble_crypto_hmac_sha256(hs_cand_conf, 32, mac_msg, sizeof(mac_msg), mac);

        uint8_t ack[103];
        ack[0] = BLE_AUTH_OP_RESUME_ACK;
        ack[1] = 0x00;
        memcpy(ack + 2, hs_cand_salt, 4);
        memcpy(ack + 6, hs_ns, 16);
        memcpy(ack + 22, hs_pk_s, 65);
        memcpy(ack + 87, mac, 16);
        ble_zeroize(mac, sizeof(mac));
        hs_state = HS_RESUME_WAIT_FIN;
        out_len = set_auth_reply_locked(ack, sizeof(ack), reply, reply_cap);
        goto done;
    }

    if (op == BLE_AUTH_OP_RESUME_FIN) {
        if (hs_state != HS_RESUME_WAIT_FIN || len != 17 || hs_resume_slot < 0) {
            reset_handshake_locked();
            out_len = set_auth_error_locked(BLE_AUTH_ERR_BAD_PACKET, reply, reply_cap);
            goto done;
        }
        uint8_t mac_msg[3 + 16 + 16], expected[32];
        memcpy(mac_msg, "C2S", 3);
        memcpy(mac_msg + 3, hs_nc, 16);
        memcpy(mac_msg + 19, hs_ns, 16);
        ble_crypto_hmac_sha256(hs_cand_conf, 32, mac_msg, sizeof(mac_msg), expected);
        bool match = ble_ct_equal(expected, in + 1, 16);
        ble_zeroize(expected, sizeof(expected));
        if (!match) {
            if (++resume_fails >= RESUME_FAIL_LIMIT)
                resume_blocked_until = now_ms + RESUME_BACKOFF_MS;
            reset_handshake_locked();
            out_len = set_auth_error_locked(BLE_AUTH_ERR_AUTH_FAILED, reply, reply_cap);
            goto done;
        }
        int slot = hs_resume_slot;
        activate_session_locked(hs_cand_c2s, hs_cand_s2c, hs_cand_salt, slot);
        resume_fails = 0;
        resume_blocked_until = 0;
        bonds[slot].rec.lru_gen = ++global_lru_gen;
        if (bonds[slot].valid && bonds[slot].rec.lru_gen - bonds[slot].nvs_lru_gen >= LRU_FLUSH_DELTA)
            (void)nvs_save_bond_slot((unsigned)slot, &bonds[slot].rec);
        reset_handshake_locked();
        uint8_t ok_pkt[2] = {BLE_AUTH_OP_AUTH_OK, 0x00};
        out_len = set_auth_reply_locked(ok_pkt, sizeof(ok_pkt), reply, reply_cap);
        goto done;
    }

    if (op == BLE_AUTH_OP_PAIR_INIT) {
        reset_handshake_locked();
        if (len < 70 || len > 93 || in[1] != 0x01) {
            out_len = set_auth_error_locked(BLE_AUTH_ERR_BAD_PACKET, reply, reply_cap);
            goto done;
        }
        uint8_t mode = in[2];
        const uint8_t *pk_c = in + 3;
        uint8_t name_len = in[68];
        if ((mode != BLE_PAIR_MODE_QR && mode != BLE_PAIR_MODE_NC && mode != BLE_PAIR_MODE_RESCUE) ||
            name_len < 1 || name_len > 24 || len != (size_t)(69 + name_len) ||
            !ble_crypto_p256_validate_pub(pk_c) ||
            !ble_sec_valid_utf8_text((const char *)(in + 69), name_len)) {
            out_len = set_auth_error_locked(BLE_AUTH_ERR_BAD_PACKET, reply, reply_cap);
            goto done;
        }
        if ((mode == BLE_PAIR_MODE_QR || mode == BLE_PAIR_MODE_NC) && !pair_window_open) {
            out_len = set_auth_error_locked(BLE_AUTH_ERR_PAIRING_CLOSED, reply, reply_cap);
            goto done;
        }
        if (mode == BLE_PAIR_MODE_RESCUE && !flag_rescue) {
            out_len = set_auth_error_locked(BLE_AUTH_ERR_RESCUE_INACTIVE, reply, reply_cap);
            goto done;
        }
        if (!ble_crypto_p256_keygen(&hs_sk, hs_pk_s)) {
            out_len = set_auth_error_locked(BLE_AUTH_ERR_BAD_PACKET, reply, reply_cap);
            goto done;
        }
        ble_crypto_random(hs_ns, 16);
        memcpy(hs_pk_c, pk_c, 65);
        memcpy(hs_client_name, in + 69, name_len);
        hs_client_name[name_len] = 0;
        hs_mode = mode;

        uint8_t commit[32];
        compute_pair_commit(hs_pk_s, hs_pk_c, hs_ns, commit);
        uint8_t resp[99];
        resp[0] = BLE_AUTH_OP_PAIR_COMMIT;
        resp[1] = mode;
        memcpy(resp + 2, hs_pk_s, 65);
        memcpy(resp + 67, commit, 32);
        hs_state = HS_PAIR_WAIT_NONCE;
        out_len = set_auth_reply_locked(resp, sizeof(resp), reply, reply_cap);
        goto done;
    }

    if (op == BLE_AUTH_OP_PAIR_NONCE) {
        if (hs_state != HS_PAIR_WAIT_NONCE || len != 17) {
            reset_handshake_locked();
            out_len = set_auth_error_locked(BLE_AUTH_ERR_BAD_PACKET, reply, reply_cap);
            goto done;
        }
        memcpy(hs_nc, in + 1, 16);
        if (hs_mode == BLE_PAIR_MODE_NC)
            hs_nc_code = compute_nc_code();
        uint8_t rev[17];
        rev[0] = BLE_AUTH_OP_PAIR_REVEAL;
        memcpy(rev + 1, hs_ns, 16);
        hs_state = HS_PAIR_WAIT_CONFIRM;
        out_len = set_auth_reply_locked(rev, sizeof(rev), reply, reply_cap);
        goto done;
    }

    if (op == BLE_AUTH_OP_PAIR_CONFIRM) {
        if (hs_state != HS_PAIR_WAIT_CONFIRM || len != 25) {
            reset_handshake_locked();
            out_len = set_auth_error_locked(BLE_AUTH_ERR_BAD_PACKET, reply, reply_cap);
            goto done;
        }
        if ((hs_mode == BLE_PAIR_MODE_QR || hs_mode == BLE_PAIR_MODE_NC) && !pair_window_open) {
            reset_handshake_locked();
            out_len = set_auth_error_locked(BLE_AUTH_ERR_PAIRING_CLOSED, reply, reply_cap);
            goto done;
        }
        if (hs_mode == BLE_PAIR_MODE_QR && pair_ticket_used) {
            reset_handshake_locked();
            out_len = set_auth_error_locked(BLE_AUTH_ERR_AUTH_FAILED, reply, reply_cap);
            goto done;
        }
        if (hs_mode == BLE_PAIR_MODE_RESCUE && !flag_rescue) {
            reset_handshake_locked();
            out_len = set_auth_error_locked(BLE_AUTH_ERR_RESCUE_INACTIVE, reply, reply_cap);
            goto done;
        }
        uint8_t z[32];
        if (!ble_crypto_p256_ecdh(&hs_sk, hs_pk_c, z)) {
            reset_handshake_locked();
            out_len = set_auth_error_locked(BLE_AUTH_ERR_BAD_PACKET, reply, reply_cap);
            goto done;
        }
        ble_crypto_p256_destroy(&hs_sk);

        uint8_t salt[32], ikm[48];
        memcpy(salt, hs_nc, 16);
        memcpy(salt + 16, hs_ns, 16);
        memcpy(ikm, z, 32);
        size_t ikm_len = 32;
        if (hs_mode == BLE_PAIR_MODE_QR) {
            memcpy(ikm + 32, pair_ticket_raw, 16);
            ikm_len = 48;
        }
        uint8_t info[17 + 1 + 6 + 65 + 65];
        memcpy(info, "epass-ble-pair-v1", 17);
        info[17] = hs_mode;
        memcpy(info + 18, dev_mac, 6);
        memcpy(info + 24, hs_pk_c, 65);
        memcpy(info + 89, hs_pk_s, 65);

        uint8_t okm[100];
        bool ok = ble_crypto_hkdf_sha256(salt, sizeof(salt), ikm, ikm_len,
                                         info, sizeof(info), okm, sizeof(okm));
        ble_zeroize(z, sizeof(z));
        ble_zeroize(ikm, sizeof(ikm));
        if (!ok) {
            reset_handshake_locked();
            out_len = set_auth_error_locked(BLE_AUTH_ERR_BAD_PACKET, reply, reply_cap);
            goto done;
        }
        memcpy(hs_cand_ltk, okm, 32);
        memcpy(hs_cand_c2s, okm + 32, 16);
        memcpy(hs_cand_s2c, okm + 48, 16);
        memcpy(hs_cand_conf, okm + 64, 32);
        memcpy(hs_cand_salt, okm + 96, 4);
        ble_zeroize(okm, sizeof(okm));

        uint8_t mac_msg[8 + 16 + 16], expected[32];
        memcpy(mac_msg, "PAIR-C2S", 8);
        memcpy(mac_msg + 8, hs_nc, 16);
        memcpy(mac_msg + 24, hs_ns, 16);
        ble_crypto_hmac_sha256(hs_cand_conf, 32, mac_msg, sizeof(mac_msg), expected);
        bool match = ble_ct_equal(expected, in + 1 + 8, 16);
        ble_zeroize(expected, sizeof(expected));
        if (!match) {
            note_pair_failure_locked();
            reset_handshake_locked();
            out_len = set_auth_error_locked(BLE_AUTH_ERR_AUTH_FAILED, reply, reply_cap);
            goto done;
        }
        memcpy(hs_prev_bond_id, in + 1, 8);
        if (hs_mode == BLE_PAIR_MODE_QR) {
            pair_ticket_used = true;
            out_len = finalize_pair_locked(reply, reply_cap);
        } else {
            if (!++hs_session_id) ++hs_session_id;
            hs_state = HS_PAIR_WAIT_USER;
            hs_wait_until = now_ms + (hs_mode == BLE_PAIR_MODE_NC ? NC_CONFIRM_TIMEOUT_MS : RESCUE_KEY_TIMEOUT_MS);
            uint8_t pending[2] = {BLE_AUTH_OP_PAIR_STATUS, 0x01};
            out_len = set_auth_reply_locked(pending, sizeof(pending), reply, reply_cap);
        }
        goto done;
    }

    out_len = set_auth_error_locked(BLE_AUTH_ERR_BAD_PACKET, reply, reply_cap);
done:
    unlock_sec();
    return out_len;
}

bool ble_sec_poll(uint64_t now_ms, uint32_t *target_conn_id,
                  uint8_t *notify_buf, size_t notify_cap, size_t *notify_len)
{
    bool emit = false;
    lock_sec();
    if (pair_window_open && now_ms >= pair_window_until)
        close_pair_window_locked();
    if (hs_state == HS_PAIR_WAIT_USER && now_ms >= hs_wait_until) {
        if (hs_mode == BLE_PAIR_MODE_NC) note_pair_failure_locked();
        reset_handshake_locked();
        if (cur_conn_id && notify_buf && notify_len) {
            *notify_len = set_auth_error_locked(BLE_AUTH_ERR_TIMEOUT, notify_buf, notify_cap);
            if (target_conn_id) *target_conn_id = cur_conn_id;
            emit = *notify_len > 0;
        }
    } else if (auth_notify_pending && auth_reply_valid && cur_conn_id && notify_buf && notify_len) {
        auth_notify_pending = false;
        size_t n = auth_reply_len <= notify_cap ? auth_reply_len : notify_cap;
        memcpy(notify_buf, auth_reply_buf, n);
        *notify_len = n;
        if (target_conn_id) *target_conn_id = cur_conn_id;
        emit = n > 0;
    }
    unlock_sec();
    return emit;
}

bool ble_sec_note_rescue_key(uint64_t now_ms, uint32_t *target_conn_id,
                             uint8_t *notify_buf, size_t notify_cap, size_t *notify_len)
{
    bool emit = false;
    lock_sec();
    if (hs_state == HS_PAIR_WAIT_USER && hs_mode == BLE_PAIR_MODE_RESCUE &&
        flag_rescue && now_ms < hs_wait_until && cur_conn_id) {
        size_t len = finalize_pair_locked(notify_buf, notify_cap);
        if (notify_len) *notify_len = len;
        if (target_conn_id) *target_conn_id = cur_conn_id;
        emit = len > 0;
    }
    unlock_sec();
    return emit;
}

static void build_nonce_aad(uint8_t dir, uint8_t chr_id, uint32_t seq,
                            uint8_t nonce[12], uint8_t aad[6])
{
    nonce[0] = dir;
    nonce[1] = chr_id;
    nonce[2] = 0;
    nonce[3] = 0;
    memcpy(nonce + 4, sess_conn_salt, 4);
    put_le32(nonce + 8, seq);

    aad[0] = dir;
    aad[1] = chr_id;
    put_le32(aad + 2, seq);
}

bool ble_sec_open(uint32_t conn_id, uint8_t chr_id, const uint8_t *pkt, size_t pkt_len,
                  uint8_t *plain, size_t plain_cap, size_t *plain_len)
{
    lock_sec();
    bool ok = false;
    if (!cur_authenticated || !conn_id || conn_id != cur_conn_id ||
        chr_id < 2 || chr_id > 9 || !pkt || pkt_len < BLE_SEC_AEAD_OVERHEAD)
        goto done;
    size_t ct_len = pkt_len - BLE_SEC_AEAD_OVERHEAD;
    if (ct_len > plain_cap) goto done;
    uint32_t seq = get_le32(pkt);
    if (!seq || seq == 0xffffffffu || seq != c2s_seq[chr_id] + 1u) goto done;
    uint8_t nonce[12], aad[6];
    build_nonce_aad(0x00, chr_id, seq, nonce, aad);
    if (!ble_crypto_aes128_gcm_open(sess_k_c2s, nonce, aad, sizeof(aad),
                                    pkt + 4, pkt_len - 4, plain))
        goto done;
    c2s_seq[chr_id] = seq;
    if (plain_len) *plain_len = ct_len;
    ok = true;
done:
    unlock_sec();
    return ok;
}

bool ble_sec_seal(uint32_t conn_id, uint8_t chr_id, const uint8_t *plain, size_t plain_len,
                  uint8_t *pkt, size_t pkt_cap, size_t *pkt_len)
{
    lock_sec();
    bool ok = false;
    if (!cur_authenticated || !conn_id || conn_id != cur_conn_id ||
        chr_id < 2 || chr_id > 9 || !pkt || plain_len + BLE_SEC_AEAD_OVERHEAD > pkt_cap)
        goto done;
    if (s2c_seq[chr_id] >= 0xfffffffeu) goto done;
    uint32_t seq = s2c_seq[chr_id] + 1u;
    uint8_t nonce[12], aad[6];
    build_nonce_aad(0x01, chr_id, seq, nonce, aad);
    put_le32(pkt, seq);
    if (!ble_crypto_aes128_gcm_seal(sess_k_s2c, nonce, aad, sizeof(aad),
                                    plain, plain_len, pkt + 4))
        goto done;
    s2c_seq[chr_id] = seq;
    if (pkt_len) *pkt_len = plain_len + BLE_SEC_AEAD_OVERHEAD;
    ok = true;
done:
    unlock_sec();
    return ok;
}

void ble_sec_flush_nvs(void)
{
    lock_sec();
    for (unsigned i = 0; i < BLE_SEC_MAX_BONDS; ++i) {
        if (bonds[i].valid && bonds[i].rec.lru_gen != bonds[i].nvs_lru_gen)
            (void)nvs_save_bond_slot(i, &bonds[i].rec);
    }
    unlock_sec();
}

int ble_sec_command(bool from_ble, uint32_t active_conn_id, uint64_t now_ms,
                    const char *cmd, char *response, size_t capacity,
                    bool *disconnect_after)
{
    if (disconnect_after) *disconnect_after = false;
    if (!cmd || !response || !capacity) return -1;
    int rc = 0;
    lock_sec();
    if (pair_window_open && now_ms >= pair_window_until)
        close_pair_window_locked();

    if (!strcmp(cmd, "ble-pair-open")) {
        if (from_ble) { snprintf(response, capacity, "local SPI only"); rc = -1; goto done; }
        ble_crypto_random(pair_ticket_raw, sizeof(pair_ticket_raw));
        encode_b64url_16(pair_ticket_raw, pair_ticket_b64);
        pair_ticket_used = false;
        pair_window_fails = 0;
        pair_window_open = true;
        pair_window_until = now_ms + PAIR_WINDOW_MS;
        last_paired_valid = false;
        adv_dirty = true;
        char esc_name[BLE_SEC_ALIAS_MAX * 2 + 1];
        json_escape(dev_alias, esc_name, sizeof(esc_name));
        snprintf(response, capacity,
                 "{\"id\":\"%s\",\"name\":\"%s\",\"default_name\":\"%s\","
                 "\"ticket\":\"%s\",\"expires_in\":%u}",
                 dev_id, esc_name, dev_default_name, pair_ticket_b64, PAIR_WINDOW_MS / 1000u);
    } else if (!strcmp(cmd, "ble-pair-close")) {
        if (from_ble) { snprintf(response, capacity, "local SPI only"); rc = -1; goto done; }
        close_pair_window_locked();
        if (hs_state == HS_PAIR_WAIT_USER && hs_mode == BLE_PAIR_MODE_NC)
            reset_handshake_locked();
        snprintf(response, capacity, "{\"state\":\"idle\"}");
    } else if (!strcmp(cmd, "ble-pair-status")) {
        if (from_ble) { snprintf(response, capacity, "local SPI only"); rc = -1; goto done; }
        if (hs_state == HS_PAIR_WAIT_USER && hs_mode == BLE_PAIR_MODE_NC) {
            char esc[64];
            json_escape(hs_client_name, esc, sizeof(esc));
            unsigned left = hs_wait_until > now_ms ? (unsigned)((hs_wait_until - now_ms + 999u) / 1000u) : 0u;
            snprintf(response, capacity,
                     "{\"state\":\"confirm\",\"session_id\":%lu,\"code\":\"%06lu\","
                     "\"client_name\":\"%s\",\"expires_in\":%u}",
                     (unsigned long)hs_session_id, (unsigned long)hs_nc_code, esc, left);
        } else if (last_paired_valid) {
            char esc[64], bhex[17];
            json_escape(last_paired_name, esc, sizeof(esc));
            format_hex(last_paired_bond_id, 8, bhex);
            snprintf(response, capacity,
                     "{\"state\":\"paired\",\"bond_id\":\"%s\",\"client_name\":\"%s\"}",
                     bhex, esc);
        } else if (pair_window_open) {
            unsigned left = pair_window_until > now_ms ? (unsigned)((pair_window_until - now_ms + 999u) / 1000u) : 0u;
            snprintf(response, capacity, "{\"state\":\"waiting\",\"expires_in\":%u}", left);
        } else {
            snprintf(response, capacity, "{\"state\":\"idle\"}");
        }
    } else if (!strncmp(cmd, "ble-pair-confirm ", 17)) {
        if (from_ble) { snprintf(response, capacity, "local SPI only"); rc = -1; goto done; }
        unsigned long sid = 0;
        int accept = -1;
        char extra = 0;
        if (sscanf(cmd + 17, "%lu %d%c", &sid, &accept, &extra) != 2 || (accept != 0 && accept != 1)) {
            snprintf(response, capacity, "usage: ble-pair-confirm <session_id> <1|0>");
            rc = -1;
            goto done;
        }
        if (hs_state != HS_PAIR_WAIT_USER || hs_mode != BLE_PAIR_MODE_NC || sid != hs_session_id) {
            snprintf(response, capacity, "no matching pairing confirmation");
            rc = -1;
            goto done;
        }
        if (accept) {
            finalize_pair_locked(NULL, 0);
            auth_notify_pending = cur_conn_id != 0;
            if (!last_paired_valid) {
                snprintf(response, capacity, "bond not saved");
                rc = -1;
                goto done;
            }
            snprintf(response, capacity, "{\"state\":\"paired\"}");
        } else {
            note_pair_failure_locked();
            reset_handshake_locked();
            set_auth_error_locked(BLE_AUTH_ERR_USER_REJECTED, NULL, 0);
            auth_notify_pending = cur_conn_id != 0;
            snprintf(response, capacity, "{\"state\":\"rejected\"}");
        }
    } else if (!strcmp(cmd, "ble-bonds")) {
        size_t used = (size_t)snprintf(response, capacity, "{\"bonds\":[");
        bool first = true;
        for (unsigned i = 0; i < BLE_SEC_MAX_BONDS; ++i) {
            if (!bonds[i].valid) continue;
            char bhex[17], raw_name[21], esc_name[48];
            format_hex(bonds[i].rec.bond_id, 8, bhex);
            size_t nlen = bonds[i].rec.name_len <= 20 ? bonds[i].rec.name_len : 20;
            memcpy(raw_name, bonds[i].rec.client_name, nlen);
            raw_name[nlen] = 0;
            json_escape(raw_name, esc_name, sizeof(esc_name));
            bool active = cur_authenticated && active_conn_id == cur_conn_id && cur_bond_slot == (int)i;
            int n = snprintf(response + used, capacity - used,
                             "%s{\"slot\":%u,\"bond_id\":\"%s\",\"client_name\":\"%s\","
                             "\"created_s\":%lu,\"active\":%s}",
                             first ? "" : ",", i, bhex, esc_name,
                             (unsigned long)bonds[i].rec.created_s, active ? "true" : "false");
            if (n < 0 || used + (size_t)n + 3 >= capacity) break;
            used += (size_t)n;
            first = false;
        }
        snprintf(response + used, capacity - used, "]}");
    } else if (!strncmp(cmd, "ble-unpair ", 11)) {
        const char *arg = cmd + 11;
        if (!strcmp(arg, "all")) {
            unsigned remaining = 0;
            for (unsigned i = 0; i < BLE_SEC_MAX_BONDS; ++i) {
                if (!bonds[i].valid) continue;
                if (!nvs_remove_bond_slot(i)) {
                    ++remaining;
                    continue;
                }
                if (cur_authenticated && cur_bond_slot == (int)i && disconnect_after)
                    *disconnect_after = true;
            }
            if (remaining) {
                snprintf(response, capacity, "{\"remaining\":%u}", remaining);
                rc = -1;
            } else {
                snprintf(response, capacity, "{\"unpaired\":\"all\"}");
            }
        } else {
            uint8_t target[8];
            if (!parse_hex_8(arg, target)) {
                snprintf(response, capacity, "invalid bond_id");
                rc = -1;
                goto done;
            }
            int slot = find_bond_by_id_locked(target);
            if (slot < 0) {
                snprintf(response, capacity, "bond not found");
                rc = -1;
                goto done;
            }
            if (!nvs_remove_bond_slot((unsigned)slot)) {
                snprintf(response, capacity, "bond not removed");
                rc = -1;
                goto done;
            }
            if (cur_authenticated && cur_bond_slot == slot && disconnect_after)
                *disconnect_after = true;
            snprintf(response, capacity, "{\"unpaired\":\"%s\"}", arg);
        }
    } else if (!strcmp(cmd, "ble-name")) {
        char esc_name[BLE_SEC_ALIAS_MAX * 2 + 1];
        json_escape(dev_alias, esc_name, sizeof(esc_name));
        snprintf(response, capacity, "{\"name\":\"%s\",\"default_name\":\"%s\",\"id\":\"%s\"}",
                 esc_name, dev_default_name, dev_id);
    } else if (!strcmp(cmd, "ble-name-set") || !strncmp(cmd, "ble-name-set ", 13)) {
        const char *val = !strcmp(cmd, "ble-name-set") ? "" : cmd + 13;
        while (*val == ' ' || *val == '\t') ++val;
        size_t len = strlen(val);
        while (len > 0 && (val[len - 1] == ' ' || val[len - 1] == '\t')) --len;
        if (len > BLE_SEC_ALIAS_MAX || !ble_sec_valid_utf8_text(val, len)) {
            snprintf(response, capacity, "invalid UTF-8 name (0..32 bytes, no control chars)");
            rc = -1;
            goto done;
        }
        char alias[sizeof(dev_alias)] = {0};
        memcpy(alias, val, len);
        if (!nvs_save_alias(alias)) {
            snprintf(response, capacity, "name not saved");
            rc = -1;
            goto done;
        }
        memcpy(dev_alias, alias, sizeof(dev_alias));
        adv_dirty = true;
        char esc_name[BLE_SEC_ALIAS_MAX * 2 + 1];
        json_escape(dev_alias, esc_name, sizeof(esc_name));
        snprintf(response, capacity, "{\"name\":\"%s\",\"default_name\":\"%s\"}",
                 esc_name, dev_default_name);
    } else {
        snprintf(response, capacity, "unknown ble command");
        rc = -1;
    }

done:
    unlock_sec();
    return rc;
}
