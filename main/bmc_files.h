#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define BMC_FILES_SIZE 1948
#define BMC_FILES_WIRE_SIZE (BMC_FILES_SIZE + 4)
#define BMC_FILES_PROBE_MAGIC 0x32465342u
#define BMC_FILES_REPLY_MAGIC 0x32525342u
#define BMC_FILES_HEADER_SIZE 16u
#define BMC_FILES_FRAME_SIZE 2052
#define BMC_FILES_BURST_SIZE 12288u
#define BMC_FILES_BURST_CHUNK 4032u
#define BMC_FILES_BURST_FRAME_SIZE (24u + BMC_FILES_BURST_CHUNK)
#define BMC_FILES_HEADROOM 384
#define BMC_FILES_TAILROOM 8

#define BMC_STM_MAGIC 0x314d5453u
#define BMC_STM_HEADER_SIZE 32u
enum {
    BMC_STM_BEGIN = 1,
    BMC_STM_DATA = 2,
    BMC_STM_END = 3,
    BMC_STM_POLL_ACK = 4,
};
enum {
    BMC_STM_FLAG_ACK = 1u,
    BMC_STM_FLAG_NO_ACK = 2u,
};

esp_err_t bmc_files_init(void);
void bmc_files_epoch(uint32_t epoch);
void bmc_files_allow(bool allowed);
bool bmc_files_set_stream_session(uint32_t session);
uint32_t bmc_files_stream_session(void);
bool bmc_files_activity(bool *streaming);
bool bmc_files_spi_done(const uint8_t *data, size_t bits, const uint8_t **next);
bool bmc_files_spi_extended_tx(const uint8_t *frame);

esp_err_t bmc_files_call(const uint8_t *data, size_t length, uint8_t *reply, size_t *capacity);
/* Both non-overlapping buffers must remain in internal byte-accessible RAM until completion. */
esp_err_t bmc_files_burst(const uint8_t *request, size_t length, uint8_t *reply, size_t *capacity);
/* The caller owns the reply and its framing room until release, including across cancellation. */
esp_err_t bmc_files_acquire(const uint8_t *data, size_t length, uint8_t **reply, size_t *size);
void bmc_files_release(void);
size_t bmc_files_poll(uint8_t *data);
bool bmc_files_reply(const uint8_t *data, size_t length);
void bmc_files_cancel(void);
/* Zero denotes local/BLE traffic. Wi-Fi requests carry a nonzero session. */
void bmc_files_cancel_link(uint32_t link);
esp_err_t bmc_files_link_call(uint32_t link, const uint8_t *data, size_t length, uint8_t *reply, size_t *capacity);
esp_err_t bmc_files_link_burst(uint32_t link, const uint8_t *request, size_t length, uint8_t *reply, size_t *capacity);
esp_err_t bmc_files_link_acquire(uint32_t link, const uint8_t *data, size_t length, uint8_t **reply, size_t *size);
