#pragma once
#include "esp_err.h"
#include "bmc_sleep.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
esp_err_t bmc_debug_init(bmc_boot_t boot);
bool BmcDebugChargeAllowed(void);
bool bmc_debug_hci_allowed(void);
void BmcDebugChargeHandoff(void);
void bmc_debug_watch_boot(void);
bool BmcDebugDataGrowth(bool active);
esp_err_t bmc_debug_set_uart_baud(unsigned baud);
void bmc_debug_uart_brom_reset(void);
void bmc_debug_uart_boot_finished(void);
bool bmc_debug_prepare_sleep(void);
#ifdef EPASS_DISPLAY_RESCUE
esp_err_t bmc_debug_key_rescue(void);
esp_err_t bmc_debug_enter_rescue(const char *reason);
#endif
bool bmc_debug_in_rescue(void);
void bmc_debug_exit_rescue(void);
void bmc_debug_note_rescue_key(void);
bool bmc_debug_rescue_idle_eligible(void);
esp_err_t bmc_debug_self_ota_begin(void);
bool bmc_debug_network_reserved(void);
void bmc_debug_self_ota_end(void);
esp_err_t bmc_debug_boot_default(bmc_boot_t boot);
esp_err_t bmc_debug_command(const char *request, char *response, size_t capacity);
esp_err_t bmc_debug_link_command(const char *request, char *response, size_t capacity, uint32_t link_epoch);
