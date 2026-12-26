#include "boot_logo.h"
#include "bootinfo.h"
#include "puff/puff.h"

#include <string.h>
#include "esp_app_desc.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define LEGACY_BASE 0x320000u
#define LEGACY_SIZE 0x80000u
#define BANK_SIZE (LEGACY_SIZE / 2)
#define META_BASE 0x2f000u
#define LOGO_BASE 0x30000u
#define SECTOR 4096u
#define RECORD_MAGIC 0x314c3843u
#ifdef EPASS_UNIFIED_SPL
#define LOGO_FORMAT 0x53384353u /* SC8S */
#else
#define LOGO_FORMAT 0x4c384353u /* SC8L */
#endif

typedef struct {
    uint32_t magic, generation, gzip_len, gzip_crc32, payload_sum;
    uint32_t base_len, base_checksum, egon_len, egon_checksum;
    uint8_t firmware[32];
    uint32_t record_crc;
} logo_record_t;

static const esp_partition_t *part, *meta;
static SemaphoreHandle_t writer;
static const uint8_t *mapped[2];
static esp_partition_mmap_handle_t map_handles[2];
static unsigned active_bank, generation, stored_len;
static bool have_record;
static uint32_t base_len, base_checksum, image_limit;
static boot_logo_info_t current;
static uint8_t buffer[1024];

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool valid_gzip_size(const uint8_t *p, size_t size)
{
    if (size < 18 || memcmp(p, "\x1f\x8b\x08", 3) || (p[3] & 0xe0) ||
        le32(p + size - 4) != BOOT_LOGO_RAW_SIZE) return false;
    size_t pos = 10, end = size - 8;
    if (p[3] & 4) {
        if (end - pos < 2) return false;
        size_t extra = p[pos] | (size_t)p[pos + 1] << 8;
        pos += 2;
        if (extra > end - pos) return false;
        pos += extra;
    }
    for (unsigned flag = 8; flag <= 16; flag <<= 1) {
        if (!(p[3] & flag)) continue;
        const uint8_t *nul = memchr(p + pos, 0, end - pos);
        if (!nul) return false;
        pos = (size_t)(nul - p) + 1;
    }
    if (p[3] & 2) {
        if (end - pos < 2 || (esp_rom_crc32_le(0, p, pos) & 0xffff) !=
            (p[pos] | (unsigned)p[pos + 1] << 8)) return false;
        pos += 2;
    }
    /* Count the actual deflate output, including back-references. The C3
     * cannot allocate a full framebuffer or a 32 KiB window under Wi-Fi. */
    unsigned long in = end - pos, out = 0;
    return puff(NULL, &out, p + pos, &in) == 0 && in == end - pos && out == BOOT_LOGO_RAW_SIZE;
}

static uint32_t checksum_bytes(uint32_t sum, const uint8_t *p, size_t n)
{
    for (; n >= 4; p += 4, n -= 4) sum += le32(p);
    for (unsigned i = 0; i < n; ++i) sum += (uint32_t)p[i] << (8 * i);
    return sum;
}

static bool valid(const logo_record_t *r)
{
    return r->magic == RECORD_MAGIC && r->gzip_len <= BOOT_LOGO_MAX &&
           r->record_crc == esp_rom_crc32_le(0, (const uint8_t *)r, offsetof(logo_record_t, record_crc));
}

static boot_logo_info_t compose(uint32_t len, uint32_t crc, uint32_t payload_sum)
{
#ifdef EPASS_UNIFIED_SPL
    (void)payload_sum;
    return (boot_logo_info_t){.gzip_len = len, .gzip_crc32 = crc, .egon_len = base_len,
        .egon_checksum = base_checksum, .capacity = BOOT_LOGO_MAX};
#else
    uint32_t total = (base_len + len + 1023u) & ~1023u;
    return (boot_logo_info_t){.gzip_len = len, .gzip_crc32 = crc, .egon_len = total,
        .egon_checksum = base_checksum + (total - base_len) + len + payload_sum,
        .capacity = image_limit - base_len < BOOT_LOGO_MAX ? image_limit - base_len : BOOT_LOGO_MAX};
#endif
}

static esp_err_t map_bank(unsigned bank)
{
    if (mapped[bank]) return ESP_OK;
    const void *data = NULL;
    size_t offset = meta == part ? bank * BANK_SIZE + SECTOR : 0;
    esp_err_t err = esp_partition_mmap(part, offset, BOOT_LOGO_MAX,
                                       ESP_PARTITION_MMAP_DATA, &data, &map_handles[bank]);
    if (err == ESP_OK) mapped[bank] = data;
    return err;
}

static esp_err_t find_area(void)
{
    part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x41, "boot_logo");
    meta = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x42, "logo_meta");
    if (meta || (part && part->address == LOGO_BASE)) {
        return meta && meta->address == META_BASE && meta->size == SECTOR &&
               part && part->address == LOGO_BASE && part->size == BOOT_LOGO_MAX ?
               ESP_OK : ESP_ERR_INVALID_SIZE;
    }
    if (!part) part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "d1s_spl");
    if (!part) {
        /* IDF refuses to register a legacy gap overlapping a real partition. */
        esp_err_t err = esp_partition_register_external(NULL, LEGACY_BASE, LEGACY_SIZE,
            "boot_logo", ESP_PARTITION_TYPE_DATA, 0x41, &part);
        if (err != ESP_OK) return err;
    }
    meta = part;
    return part->address == LEGACY_BASE && part->size == LEGACY_SIZE ?
           ESP_OK : ESP_ERR_INVALID_SIZE;
}

esp_err_t boot_logo_init(const uint8_t *base, size_t size)
{
    if (size < 2048 || le32(base + 0x30) != LOGO_FORMAT || le32(base + 0x34) != size ||
        le32(base + 16) != size || (size & 1023) || le32(base + 0x3c))
        return ESP_ERR_INVALID_SIZE;
    image_limit = le32(base + 0x38);
    if (image_limit > 0x1e000 || image_limit < size || (image_limit & 1023))
        return ESP_ERR_INVALID_SIZE;
    base_len = size;
    base_checksum = le32(base + 12) + bootinfo_sum;
    current = compose(0, 0, 0);
    esp_err_t err = find_area();
    if (err != ESP_OK) return err;
    logo_record_t records[2];
    unsigned banks = part == meta ? 2 : 1;
    for (unsigned i = 0; i < banks; ++i) {
        err = esp_partition_read(meta, i * BANK_SIZE, &records[i], sizeof(records[i]));
        if (err != ESP_OK) return err;
    }
    writer = xSemaphoreCreateMutex();
    if (!writer) return ESP_ERR_NO_MEM;
    for (unsigned i = 0; i < banks; ++i) {
        if (valid(&records[i]) && (!have_record || (int32_t)(records[i].generation - generation) > 0)) {
            generation = records[i].generation;
            active_bank = i;
            have_record = true;
        }
    }
    if (!have_record) return ESP_OK;
    const logo_record_t *r = &records[active_bank];
    stored_len = r->gzip_len;
    if (r->gzip_len < 18 || r->gzip_len > current.capacity) return ESP_OK;
    err = map_bank(active_bank);
    if (err != ESP_OK) return err;
    /* Older full-panel records remain available in flash until replaced. */
    if (le32(mapped[active_bank] + r->gzip_len - 4) != BOOT_LOGO_RAW_SIZE) return ESP_OK;
    /* The record CRC covers only metadata. Check the mapped bytes before
     * publishing either the original or a rebound eGON checksum. */
    if (esp_rom_crc32_le(0, mapped[active_bank], r->gzip_len) != r->gzip_crc32) return ESP_OK;
#ifdef EPASS_UNIFIED_SPL
    /* SC8L records may still describe a combined image. Only their asset is reused. */
    current = compose(r->gzip_len, r->gzip_crc32, 0);
#else
    if (r->base_len == base_len && r->base_checksum == base_checksum &&
        !memcmp(r->firmware, esp_app_get_description()->app_elf_sha256, sizeof(r->firmware))) {
        if (r->egon_len != ((base_len + r->gzip_len + 1023u) & ~1023u)) return ESP_ERR_INVALID_SIZE;
        current.gzip_len = r->gzip_len;
        current.gzip_crc32 = r->gzip_crc32;
        current.egon_len = r->egon_len;
        current.egon_checksum = r->egon_checksum;
    } else {
        /* The appended data starts on a word boundary. Its CRC-checked record
         * already contains the addend needed to rebind to a new firmware. */
        current = compose(r->gzip_len, r->gzip_crc32, r->payload_sum);
    }
#endif
    spl_nand_logo_publish(active_bank + 1, mapped[active_bank], &current);
    return ESP_OK;
}

esp_err_t boot_logo_get(boot_logo_info_t *info)
{
    if (!writer || xSemaphoreTake(writer, 0) != pdTRUE) return ESP_ERR_INVALID_STATE;
    *info = current;
    xSemaphoreGive(writer);
    return ESP_OK;
}

#ifdef EPASS_LAYOUT_MIGRATOR
esp_err_t boot_logo_freeze(uint32_t *record, uint32_t *length)
{
    if (!writer || meta != part || xSemaphoreTake(writer, 0) != pdTRUE) return ESP_ERR_INVALID_STATE;
    if (stored_len != current.gzip_len) {
        xSemaphoreGive(writer);
        return ESP_ERR_INVALID_CRC;
    }
    *record = part->address + active_bank * BANK_SIZE;
    *length = current.gzip_len;
    return ESP_OK;
}

void boot_logo_unfreeze(void)
{
    xSemaphoreGive(writer);
}
#endif

esp_err_t boot_logo_set(size_t size, boot_logo_read_cb read, void *ctx)
{
    if (!writer || xSemaphoreTake(writer, 0) != pdTRUE) return ESP_ERR_INVALID_STATE;
    esp_err_t err = ESP_ERR_INVALID_SIZE;
    if (size > current.capacity || (size && size < 18)) goto done;
    if (!size && !stored_len) {
        err = ESP_OK;
        goto done;
    }
    bool single = part != meta;
    unsigned bank = !single && have_record ? active_bank ^ 1 : 0;
    unsigned addr = bank * BANK_SIZE;
    unsigned data_addr = single ? 0 : addr + SECTOR;
    size_t first = size > sizeof(buffer) ? sizeof(buffer) : size;
    if (first && (!read || !read(ctx, buffer, first))) { err = ESP_FAIL; goto done; }
    if (first && (memcmp(buffer, "\x1f\x8b\x08", 3) || (buffer[3] & 0xe0))) {
        err = ESP_ERR_INVALID_ARG; goto done;
    }
    if (read && !read(ctx, NULL, 0)) { err = ESP_ERR_INVALID_STATE; goto done; }
    if (!spl_nand_logo_begin_write(bank + 1)) { err = ESP_ERR_INVALID_STATE; goto done; }
    unsigned span = (size + SECTOR - 1) & ~(SECTOR - 1);
    if (single) {
        current = compose(0, 0, 0);
        err = esp_partition_erase_range(meta, 0, SECTOR);
        if (err == ESP_OK && span) err = esp_partition_erase_range(part, 0, span);
    } else {
        err = esp_partition_erase_range(part, addr, SECTOR + span);
    }
    if (err != ESP_OK) goto done;
    uint32_t sum = 0, crc = 0;
    for (size_t pos = 0; pos < size;) {
        size_t n = size - pos > sizeof(buffer) ? sizeof(buffer) : size - pos;
        if (pos && !read(ctx, buffer, n)) { err = ESP_FAIL; goto done; }
        crc = esp_rom_crc32_le(crc, buffer, n);
        sum = checksum_bytes(sum, buffer, n);
        err = esp_partition_write(part, data_addr + pos, buffer, n);
        if (err != ESP_OK) goto done;
        pos += n;
    }
    if (size) {
        err = map_bank(bank);
        if (err != ESP_OK) goto done;
        if (!valid_gzip_size(mapped[bank], size)) {
            err = ESP_ERR_INVALID_ARG; goto done;
        }
        if (esp_rom_crc32_le(0, mapped[bank], size) != crc) {
            err = ESP_ERR_INVALID_CRC; goto done;
        }
    }
    boot_logo_info_t next = compose(size, crc, sum);
    logo_record_t r = {.magic = RECORD_MAGIC, .generation = generation + 1, .gzip_len = size,
        .gzip_crc32 = crc, .payload_sum = sum, .base_len = base_len, .base_checksum = base_checksum,
        .egon_len = next.egon_len, .egon_checksum = next.egon_checksum};
    memcpy(r.firmware, esp_app_get_description()->app_elf_sha256, sizeof(r.firmware));
    r.record_crc = esp_rom_crc32_le(0, (const uint8_t *)&r, offsetof(logo_record_t, record_crc));
    if (read && !read(ctx, NULL, 0)) { err = ESP_ERR_INVALID_STATE; goto done; }
    /* Data and record body are durable before the magic becomes visible. */
    err = esp_partition_write(meta, addr + 4, (const uint8_t *)&r + 4, sizeof(r) - 4);
    if (err != ESP_OK) goto done;
    err = esp_partition_write(meta, addr, &r.magic, sizeof(r.magic));
    if (err != ESP_OK) goto done;
    current = next;
    have_record = true;
    active_bank = bank;
    generation = r.generation;
    stored_len = r.gzip_len;
    spl_nand_logo_publish(size ? bank + 1 : 0, mapped[bank], &current);
done:
    xSemaphoreGive(writer);
    return err;
}
