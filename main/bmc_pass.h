#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifndef BMC_PASS_HOST_TEST
#include "esp_err.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define BMC_PASS_COMPANY_LO    0xa5u
#define BMC_PASS_COMPANY_HI    0xe9u
#define BMC_PASS_FRAME_TYPE    0x02u
#define BMC_PASS_CONT_TYPE     0x82u

#define BMC_PASS_FLAG_AWAKE    0x01u
#define BMC_PASS_FLAG_DEFLATE  0x02u

#define BMC_PASS_MIN_FRAME     14u
#define BMC_PASS_MAX_FRAME     480u
#define BMC_PASS_SEG1_MAX      238u
#define BMC_PASS_MAX_ADV_BYTES 493u

#define BMC_PASS_POCKET_LIMIT_MS (24u * 60u * 60u * 1000u)
#define BMC_PASS_MIN_SOC_PCT     15
#define BMC_PASS_COOLDOWN_S      (30u * 60u)

typedef enum {
    BMC_PASS_AUTO  = 1,
    BMC_PASS_AWAKE = 2,
} bmc_pass_mode_t;

typedef enum {
    BMC_PASS_RF_OFF = 0,
    BMC_PASS_RF_L1  = 1,
    BMC_PASS_RF_L2  = 2,
    BMC_PASS_RF_L3  = 3,
    BMC_PASS_RF_PARTIAL = 4, /* Poll result only, never a policy target. */
} bmc_pass_rf_tier_t;

uint16_t bmc_pass_crc16(const uint8_t *data, size_t len);

/* Build 1 or 2 AD Type 0xFF (0xE9A5) structures from a valid logical card frame.
 * Updates flags bit0 (BMC_PASS_FLAG_AWAKE) and trailing CRC16 for the active state. */
bool bmc_pass_encode_adv(const uint8_t *frame, size_t frame_len, bool awake,
                         uint8_t *adv_out, size_t adv_cap, size_t *adv_len_out);

/* Extract and validate a logical card frame (CRC16 + non-zero peer_id) from raw BLE AdvData. */
bool bmc_pass_decode_adv(const uint8_t *adv_data, size_t adv_len,
                         uint8_t *frame_out, size_t frame_cap, size_t *frame_len_out);

bool bmc_flight_mode(void);
#ifdef EPASS_LAYOUT_MIGRATOR
bool bmc_pass_migration_freeze(void);
void bmc_pass_migration_release(void);
void bmc_pass_migration_reset_rtc(void);
#endif
esp_err_t bmc_set_flight_mode(bool enabled);

/* Initialize StreetPass state. In deep-sleep pocket wakeups (fast_wake=true),
 * skips NVS/partition open when the RTC retained arena is intact. */
void bmc_pass_init(bool fast_wake);

/* Reset accumulated 24h pocket timer when D1s powers on. */
void bmc_pass_note_app_awake(void);

/* Advance monotonic & pocket timers across sleep/active intervals. */
void bmc_pass_advance_time(uint32_t delta_ms, bool in_pocket);

/* Check whether 24h pocket mode should run on shutdown / deep-sleep timer wake. */
bool bmc_pass_pocket_allowed(int bat_soc_pct, bool vbus_present, bool bat_valid);

/* Compute randomized pocket deep-sleep timer interval in microseconds (25s + 0..6s jitter). */
uint64_t bmc_pass_next_pocket_sleep_us(uint32_t random_word);

bmc_pass_mode_t bmc_pass_get_mode(void);
bool bmc_pass_is_configured(void);
uint32_t bmc_pass_unread_count(void);

/* Build current advertising payload for Instance 1 if enabled & configured.
 * Clears dirty bit when clear_dirty=true. */
bool bmc_pass_build_tx_adv(bool awake, uint8_t *adv_out, size_t adv_cap,
                           size_t *adv_len_out, bool *was_dirty, bool clear_dirty);

#define BMC_PASS_EXT_DISC_COMPLETE   0u
#define BMC_PASS_EXT_DISC_INCOMPLETE 1u
#define BMC_PASS_EXT_DISC_TRUNCATED  2u

/* Ingest a raw BLE advertisement report from passive scan.
 * Returns true if a valid, non-blocked, non-self peer was accepted (and sets *is_fresh_peer
 * if it is a new peer or past cooldown, useful to extend pocket sweep window). */
bool bmc_pass_ingest_adv(const uint8_t *adv_data, size_t adv_len, int8_t rssi,
                         uint32_t unix_ts, bool *is_fresh_peer);

/* Reassemble split HCI BLE_GAP_EVENT_EXT_DISC chunks (>229B chained reports) by (addr[7], sid)
 * before calling bmc_pass_ingest_adv. Ignores non-0xE9A5 leading frames without claiming slots. */
bool bmc_pass_ingest_ext_disc(const uint8_t addr[7], uint8_t sid, uint8_t data_status,
                              const uint8_t *data, size_t len, int8_t rssi,
                              uint32_t unix_ts, bool *is_fresh_peer);

/* Compute desired RF tier when D1s is awake. */
bmc_pass_rf_tier_t bmc_pass_compute_rf_tier(bool app_ready, bool ble_connected,
                                            bool high_throughput_busy);
/* Publish the GAP readback and errors together after both operations. */
void bmc_pass_set_rf_status(bmc_pass_rf_tier_t target, bool adv_active, bool scan_active,
                            int adv_err, int scan_err);
bool bmc_pass_scan_active(void);
/* For callers that have already applied the full tier. */
void bmc_pass_set_rf_tier(bmc_pass_rf_tier_t tier);
bmc_pass_rf_tier_t bmc_pass_get_rf_tier(void);

esp_err_t bmc_pass_command(const char *request, char *response, size_t capacity);
/* Owner 0 is the local SPI client. BLE connections and link sessions use
 * distinct nonzero owners for the lifetime of one transport session. */
esp_err_t bmc_pass_command_from(uint64_t owner, const char *request, char *response, size_t capacity);

#ifdef __cplusplus
}
#endif
