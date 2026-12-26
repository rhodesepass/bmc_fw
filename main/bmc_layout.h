#pragma once

#include <stdint.h>

#define BMC_LEGACY_SLOT_BYTES 0x180000u
#define BMC_LARGE_SLOT_BYTES  0x1e0000u
#define BMC_LAYOUT_TAG "EPN-LAY2"
#define BMC_BRIDGE_TAG "EPN-MIG2"

unsigned bmc_layout_id(void);
const char *bmc_layout_slot(void);
uint32_t bmc_layout_slot_size(void);
unsigned bmc_layout_bridge(void);

#ifdef EPASS_LAYOUT_MIGRATOR
#include <stdbool.h>
#include "esp_err.h"
bool bmc_migration_idle(void);
const char *bmc_migration_request(const char *device);
esp_err_t bmc_migration_resume(void);
void bmc_migration_poll(void);
#endif
