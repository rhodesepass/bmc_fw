#pragma once
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

bool bmc_sleep_boot(void);
void bmc_sleep_mark_off(bool wait_release);
void bmc_sleep_mark_awake(void);
void bmc_sleep_start_key_boot(void);
uint64_t bmc_sleep_key_elapsed_ms(void);
void bmc_sleep_confirm_key_boot(bool app_ready);
void bmc_sleep_poll(void);
void bmc_sleep_status(char *out, size_t size);
