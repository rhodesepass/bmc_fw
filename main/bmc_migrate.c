#ifdef EPASS_LAYOUT_MIGRATOR
#include "bmc_layout.h"
#include "bmc_pass.h"
#include "bmc_recovery.h"
#include "board_pins.h"
#include "boot_logo.h"
#include "bq25601.h"
#include "driver/gpio.h"
#include "esp_app_desc.h"
#include "esp_flash.h"
#include "esp_image_format.h"
#include "esp_mac.h"
#include "esp_ota_ops.h"
#include "esp_rom_crc.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "esp_private/esp_flash_internal.h"
#include "nvs.h"
#include "psa/crypto.h"
#include "soc/efuse_reg.h"
#include "soc/soc.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TABLE 0x8000u
#define TABLE_LEN 0xc00u
#define SECTOR 4096u
#define OLD0 0x20000u
#define OLD1 0x1a0000u
#define NEW0 0x220000u
#define SCRATCH (OLD1 + SECTOR)
#define NEW_STORAGE 0x12000u
#define NEW_META 0x2f000u
#define NEW_LOGO 0x30000u
#define NEW1 0x40000u
#define PLAN_KEY "move2"
#define TRY(op) do { esp_err_t e_ = (op); if (e_ != ESP_OK) return e_; } while (0)
#define REQUIRE(test) do { if (!(test)) return ESP_ERR_INVALID_STATE; } while (0)

_Static_assert(SCRATCH + SECTOR + BOOT_LOGO_MAX <= NEW0, "snapshot crosses new app");
_Static_assert(NEW0 + BMC_LEGACY_SLOT_BYTES == 0x3a0000, "would overwrite old inbox");
_Static_assert(NEW1 + BMC_LARGE_SLOT_BYTES == NEW0, "unexpected layout");

extern const uint8_t _binary_migration_table_start[], _binary_migration_table_end[];
static const char old_table[] = "93440517a2e5c2bcde8cc3ee3be0cae3ec27e50995a566018b45b7c38f06d2b8";
static const char new_table[] = "2f945b340086c49e7ca216687a970f81b59b91bbe722b35c806d7907c73696d9";
static const char old_loader[] = "d03b10649c5b2abb65761cd9fdeff91f4517efa7baf7995dfdf74423207adc29";
static atomic_bool restarting;

enum { REQUESTED = 1, SNAPSHOT_READY = 2, RESTORED = 3 };
typedef struct {
    uint32_t phase, logo, length, snapshot_crc;
    uint8_t firmware[32];
    uint8_t mac[6];
} move_plan_t;

static bool on_power(void)
{
    bool present = false;
    return Bq25601ReadExternalPower(&present) == ESP_OK && present;
}

static esp_err_t wait_for_power(void)
{
    /* PG may still be settling on a cold start. Keep D1s held and never
     * wait with the table write guard disabled. */
    for (unsigned i = 0; i < 150; ++i) {
        bool present = false;
        esp_err_t err = Bq25601ReadExternalPower(&present);
        if (err == ESP_OK && present) return ESP_OK;
        if (err == ESP_ERR_INVALID_STATE && i % 10 == 0) (void)bq25601_init();
        TRY(esp_task_wdt_reset());
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    return ESP_ERR_INVALID_STATE;
}

static bool matches(uint32_t addr, const uint8_t *data, size_t size, const char *digest)
{
    uint8_t buf[256], sum[32];
    size_t len;
    psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
    bool ok = psa_crypto_init() == PSA_SUCCESS &&
              psa_hash_setup(&op, PSA_ALG_SHA_256) == PSA_SUCCESS;
    for (size_t pos = 0; ok && pos < size; pos += sizeof(buf)) {
        size_t n = size - pos < sizeof(buf) ? size - pos : sizeof(buf);
        if (!data && esp_flash_read(NULL, buf, addr + pos, n) != ESP_OK) ok = false;
        if (ok && psa_hash_update(&op, data ? data + pos : buf, n) != PSA_SUCCESS) ok = false;
    }
    ok = ok && psa_hash_finish(&op, sum, sizeof(sum), &len) == PSA_SUCCESS && len == sizeof(sum);
    psa_hash_abort(&op);
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; ok && i < sizeof(sum); ++i)
        ok = hex[sum[i] >> 4] == digest[2 * i] && hex[sum[i] & 15] == digest[2 * i + 1];
    return ok;
}

static bool supported(unsigned layout)
{
    uint32_t size;
    return (layout == 1 || layout == 2) &&
        esp_flash_get_size(NULL, &size) == ESP_OK && size == 0x400000 &&
        !(REG_READ(EFUSE_RD_REPEAT_DATA0_REG) & EFUSE_DIS_FORCE_DOWNLOAD) &&
        !(REG_READ(EFUSE_RD_REPEAT_DATA3_REG) & EFUSE_DIS_DOWNLOAD_MODE) &&
        _binary_migration_table_end - _binary_migration_table_start == TABLE_LEN &&
        matches(0, _binary_migration_table_start, TABLE_LEN, new_table) &&
        matches(0, NULL, 14752, old_loader) &&
        matches(TABLE, NULL, TABLE_LEN, layout == 1 ? old_table : new_table);
}

static esp_err_t save_plan(nvs_handle_t nvs, const move_plan_t *plan)
{
    TRY(nvs_set_blob(nvs, PLAN_KEY, plan, sizeof(*plan)));
    TRY(nvs_commit(nvs));
    move_plan_t saved;
    size_t len = sizeof(saved);
    TRY(nvs_get_blob(nvs, PLAN_KEY, &saved, &len));
    REQUIRE(len == sizeof(saved) && !memcmp(plan, &saved, len));
    return ESP_OK;
}

bool bmc_migration_idle(void)
{
    if (atomic_load(&restarting) || bmc_layout_id() != 1) return false;
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("layout", NVS_READONLY, &nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) return true;
    if (err != ESP_OK) return false;
    size_t length = 0;
    err = nvs_get_blob(nvs, PLAN_KEY, NULL, &length);
    nvs_close(nvs);
    return err == ESP_ERR_NVS_NOT_FOUND;
}

const char *bmc_migration_request(const char *device)
{
    move_plan_t p = {.phase = REQUESTED};
    char id[13];
    if (esp_read_mac(p.mac, ESP_MAC_BT) != ESP_OK) return "unsupported";
    for (int i = 0; i < 6; ++i) snprintf(id + 2*i, 3, "%02x", p.mac[i]);
    if (strcmp(id, device) || bmc_layout_id() != 1 || !supported(1)) return "unsupported";
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *boot = esp_ota_get_boot_partition();
    if (!running || !boot || running->address != boot->address) return "busy";
    if (!on_power()) return "power_required";
    if (!bmc_pass_migration_freeze()) return "sync_required";
    esp_err_t logo = boot_logo_freeze(&p.logo, &p.length);
    if (logo != ESP_OK) {
        bmc_pass_migration_release();
        return logo == ESP_ERR_INVALID_CRC ? "logo_invalid" : "busy";
    }
    memcpy(p.firmware, esp_app_get_description()->app_elf_sha256, sizeof(p.firmware));
    nvs_handle_t nvs;
    bool writing = false;
    esp_err_t err = nvs_open("layout", NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        size_t len = 0;
        err = nvs_get_blob(nvs, PLAN_KEY, NULL, &len);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            writing = true;
            err = save_plan(nvs, &p);
        } else err = ESP_ERR_INVALID_STATE;
        nvs_close(nvs);
    }
    /* A failed commit or readback can still leave a durable plan. Reboot
     * with both writers frozen and let the boot path read the decision. */
    if (err != ESP_OK && !writing) {
        boot_logo_unfreeze();
        bmc_pass_migration_release();
        return "busy";
    }
    atomic_store(&restarting, true);
    return "restarting";
}

void bmc_migration_poll(void)
{
    if (atomic_load(&restarting)) {
        vTaskDelay(pdMS_TO_TICKS(500));
        esp_restart();
    }
}

/* All copies run before Wi-Fi, BLE, the NAND emulator and background writers
 * start. Only the source of a verified copy may be used to resume it. */
static esp_err_t copy_sectors(uint32_t src, uint32_t dst, size_t n, uint8_t *buf)
{
    REQUIRE(!(src % SECTOR) && !(dst % SECTOR) && dst >= NEW_STORAGE && n);
    for (size_t i = 0; i < n; i += SECTOR) {
        if (i % (16 * SECTOR) == 0) TRY(wait_for_power());
        size_t length = n - i > SECTOR ? SECTOR : n - i;
        TRY(esp_flash_read(NULL, buf, src + i, length));
        TRY(esp_flash_erase_region(NULL, dst + i, SECTOR));
        TRY(esp_flash_write(NULL, buf, dst + i, length));
        TRY(esp_flash_read(NULL, buf + SECTOR, dst + i, length));
        REQUIRE(!memcmp(buf, buf + SECTOR, length));
        TRY(esp_task_wdt_reset());
    }
    return ESP_OK;
}

static esp_err_t retire_sectors(uint32_t address, size_t bytes)
{
    for (size_t i = 0; i < bytes; i += SECTOR) {
        if (i % (16 * SECTOR) == 0) TRY(wait_for_power());
        TRY(esp_flash_erase_region(NULL, address + i, SECTOR));
        TRY(esp_task_wdt_reset());
    }
    return ESP_OK;
}

static esp_err_t snapshot_crc(size_t size, uint8_t *buf, uint32_t *crc)
{
    *crc = 0;
    for (size_t i = 0; i < size; i += SECTOR) {
        size_t n = size - i > SECTOR ? SECTOR : size - i;
        TRY(esp_flash_read(NULL, buf, SCRATCH + i, n));
        *crc = esp_rom_crc32_le(*crc, buf, n);
    }
    return ESP_OK;
}

static esp_err_t verify_image(uint32_t addr, uint32_t *len)
{
    esp_image_metadata_t image;
    esp_partition_pos_t pos = {.offset = addr, .size = BMC_LEGACY_SLOT_BYTES};
    TRY(esp_image_verify(ESP_IMAGE_VERIFY, &pos, &image));
    REQUIRE(image.image_len >= 296 && image.image_len <= pos.size);
    *len = image.image_len;
    return ESP_OK;
}

static esp_err_t switch_table(uint8_t *buf)
{
    const esp_partition_t *table;
    TRY(esp_partition_register_external(NULL, TABLE, SECTOR, "layout", ESP_PARTITION_TYPE_PARTITION_TABLE,
        ESP_PARTITION_SUBTYPE_PARTITION_TABLE_PRIMARY, &table));
    REQUIRE(table && table->address == TABLE && table->size == SECTOR);
    memcpy(buf, _binary_migration_table_start, TABLE_LEN);
    TRY(wait_for_power());
    esp_ota_handle_t handle;
    esp_err_t err = esp_ota_begin(table, OTA_WITH_SEQUENTIAL_WRITES, &handle);
    if (err == ESP_OK) {
        err = esp_ota_write(handle, buf, TABLE_LEN);
        if (err == ESP_OK) err = esp_ota_end(handle);
        else esp_ota_abort(handle);
    }
    /* IDF 6.0.2 leaves the flash driver's write guard open after table OTA. */
    TRY(esp_flash_set_dangerous_write_protection(esp_flash_default_chip, true));
    if (err != ESP_OK) return err;
    REQUIRE(matches(TABLE, NULL, TABLE_LEN, new_table));
    return ESP_OK;
}

static esp_err_t migrate(nvs_handle_t nvs, move_plan_t *p, uint8_t *buf)
{
    unsigned layout = bmc_layout_id();
    uint8_t mac[6];
    TRY(esp_read_mac(mac, ESP_MAC_BT));
    REQUIRE(!memcmp(mac, p->mac, sizeof(mac)) && !memcmp(p->firmware,
            esp_app_get_description()->app_elf_sha256, sizeof(p->firmware)));
    REQUIRE((p->phase == REQUESTED || p->phase == SNAPSHOT_READY || p->phase == RESTORED) &&
            (p->logo == 0x320000 || p->logo == 0x360000) && p->length <= BOOT_LOGO_MAX);
    REQUIRE(supported(layout));
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *boot = esp_ota_get_boot_partition();
    REQUIRE(running && boot && running->address == boot->address);
    uint32_t length, check, crc;
    TRY(verify_image(running->address, &length));
    TRY(wait_for_power());
    if (layout == 1 && running->address == OLD1) {
        REQUIRE(p->phase == REQUESTED);
        const esp_partition_t *dest = esp_ota_get_next_update_partition(NULL);
        REQUIRE(dest && dest->address == OLD0 && dest->size == BMC_LEGACY_SLOT_BYTES);
        TRY(copy_sectors(OLD1, OLD0, length, buf));
        TRY(verify_image(OLD0, &check));
        REQUIRE(length == check);
        TRY(wait_for_power());
        TRY(esp_ota_set_boot_partition(dest));
        bmc_recovery_mark_bmc_alive();
        esp_restart();
    }
    size_t snapshot = p->length ? SECTOR + p->length : 0;
    if (p->phase == REQUESTED) {
        REQUIRE(layout == 1 && running->address == OLD0);
        if (snapshot) TRY(copy_sectors(p->logo, SCRATCH, snapshot, buf));
        TRY(snapshot_crc(snapshot, buf, &p->snapshot_crc));
        p->phase = SNAPSHOT_READY;
        TRY(save_plan(nvs, p));
    }
    if (p->phase != RESTORED) {
        TRY(snapshot_crc(snapshot, buf, &crc));
        REQUIRE(crc == p->snapshot_crc);
    }
    if (layout == 1) {
        REQUIRE(p->phase == SNAPSHOT_READY && running->address == OLD0);
        TRY(copy_sectors(OLD0, NEW0, length, buf));
        TRY(verify_image(NEW0, &check));
        REQUIRE(length == check);
        /* otadata still selects subtype zero, which now points to NEW0. */
        TRY(switch_table(buf));
        bmc_recovery_mark_bmc_alive();
        esp_restart();
    }
    /* This range includes the first sector of OLD0. Only a verified boot
     * from NEW0 may retire it. No old ring pages remain unacknowledged. */
    REQUIRE(layout == 2 && running->address == NEW0);
    if (p->phase != RESTORED) {
        REQUIRE(p->phase == SNAPSHOT_READY);
        TRY(retire_sectors(NEW_STORAGE, NEW1 - NEW_STORAGE));
        if (snapshot) {
            TRY(copy_sectors(SCRATCH + SECTOR, NEW_LOGO, p->length, buf));
            TRY(copy_sectors(SCRATCH, NEW_META, SECTOR, buf));
        }
        p->phase = RESTORED;
        TRY(save_plan(nvs, p));
    }
    TRY(retire_sectors(NEW1, SECTOR));
    if (snapshot) TRY(retire_sectors(SCRATCH, snapshot));
    bmc_pass_migration_reset_rtc();
    TRY(nvs_erase_key(nvs, PLAN_KEY));
    TRY(nvs_commit(nvs));
    return ESP_OK;
}

esp_err_t bmc_migration_resume(void)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("layout", NVS_READONLY, &nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
    move_plan_t p;
    size_t size = sizeof(p);
    err = nvs_get_blob(nvs, PLAN_KEY, &p, &size);
    nvs_close(nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    REQUIRE(err == ESP_OK && size == sizeof(p));
    TRY(gpio_set_level(BMC_PIN_APP_RESET, 0));
    TRY(gpio_set_direction(BMC_PIN_APP_RESET, GPIO_MODE_OUTPUT_OD));
    TRY(nvs_open("layout", NVS_READWRITE, &nvs));
    uint8_t *buf = malloc(2 * SECTOR);
    err = buf ? migrate(nvs, &p, buf) : ESP_ERR_NO_MEM;
    free(buf);
    nvs_close(nvs);
    return err;
}
#endif
