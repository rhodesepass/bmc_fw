#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "identity.h"

#define BOOTINFO_OFFSET 0x80u
#define BOOTINFO_SIZE 768u

extern char bootinfo_text[BOOTINFO_SIZE];
extern uint32_t bootinfo_sum;
esp_err_t bootinfo_init(void);
/* Build a transient BI01 slot from the normal boot snapshot, without reading NVS. */
esp_err_t BootinfoBuildCharge(char text[BOOTINFO_SIZE], uint32_t *sum);
esp_err_t bootinfo_set(const char *setting, char *response, size_t capacity);
