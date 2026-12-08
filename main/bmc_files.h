#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define BMC_FILES_SIZE 1948
#define BMC_FILES_WIRE_SIZE (BMC_FILES_SIZE + 4)
#define BMC_FILES_MAGIC 0x31465342u
#define BMC_FILES_FRAME_SIZE 2052
#define BMC_FILES_HEADROOM 384
#define BMC_FILES_TAILROOM 8

esp_err_t bmc_files_init(void);
void bmc_files_epoch(uint32_t epoch);
void bmc_files_allow(bool allowed);
bool bmc_files_spi_done(const uint8_t *data, size_t bits, const uint8_t **next);

esp_err_t bmc_files_call(const uint8_t *data, size_t length, uint8_t *reply, size_t *capacity);
/* The caller owns the reply and its framing room until release, including across cancellation. */
esp_err_t bmc_files_acquire(const uint8_t *data, size_t length, uint8_t **reply, size_t *size);
void bmc_files_release(void);
size_t bmc_files_poll(uint8_t *data);
bool bmc_files_reply(const uint8_t *data, size_t length);
void bmc_files_cancel(void);
