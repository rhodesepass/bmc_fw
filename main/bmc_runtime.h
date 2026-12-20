#pragma once

#include "bat_gauge.h"
#include <stddef.h>
#include <stdint.h>

esp_err_t bmc_runtime_init(void);
void bmc_runtime_resume_key_boot(void);
esp_err_t BmcRuntimeBootCharge(void);
bool BmcRuntimeChargePending(void);
typedef esp_err_t (*bmc_runtime_control_fn)(const char *request, char *response, size_t capacity);
void bmc_runtime_set_control(bmc_runtime_control_fn handler);
esp_err_t bmc_runtime_power_on(void);
uint32_t bmc_runtime_battery_generation(void);
void bmc_runtime_battery(const bat_gauge_snapshot_t *snapshot, uint32_t generation);
int bmc_runtime_backlight_pwm(void);
unsigned bmc_runtime_sample_load(void);
void bmc_runtime_pocket_battery(int *soc_pct, bool *vbus_present, bool *valid);
/* Reset/boot paths and poll run under the debug control lock. */
void bmc_runtime_reset(void);
void bmc_runtime_boot_seen(void);
void bmc_runtime_poll(void);
bool bmc_runtime_can_sleep(void);
bool bmc_runtime_app_ready(void);
void bmc_runtime_status(char *out, size_t size);
const uint8_t *bmc_runtime_spi_done(const uint8_t *rx, size_t bits);
