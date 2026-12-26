#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define BOOT_LOGO_MAX 65536u
#define BOOT_LOGO_RAW_SIZE (1024u + 480u * 480u)

typedef struct {
    uint32_t gzip_len, gzip_crc32, egon_len, egon_checksum, capacity;
} boot_logo_info_t;

/* The zero-length final callback checks the upload session before committing. */
typedef bool (*boot_logo_read_cb)(void *ctx, uint8_t *dst, size_t len);

esp_err_t boot_logo_init(const uint8_t *base, size_t size);
esp_err_t boot_logo_get(boot_logo_info_t *info);
esp_err_t boot_logo_set(size_t size, boot_logo_read_cb read, void *ctx);
#ifdef EPASS_LAYOUT_MIGRATOR
esp_err_t boot_logo_freeze(uint32_t *record, uint32_t *length);
void boot_logo_unfreeze(void);
#endif

/* Slot 0 serves the embedded image. Slots 1 and 2 are immutable while in use. */
bool spl_nand_logo_begin_write(unsigned slot);
void spl_nand_logo_publish(unsigned slot, const uint8_t *gzip, const boot_logo_info_t *info);
