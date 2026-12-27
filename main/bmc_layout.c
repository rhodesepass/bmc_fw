#include "bmc_layout.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"

/* The flash tools read these eight bytes immediately after esp_app_desc_t. */
const char epass_layout_tag[] __attribute__((section(".rodata_custom_desc"), used)) =
#ifdef EPASS_LAYOUT_MIGRATOR
    BMC_BRIDGE_TAG;
#else
    BMC_LAYOUT_TAG;
#endif

unsigned bmc_layout_bridge(void)
{
#ifdef EPASS_LAYOUT_MIGRATOR
    return 1;
#else
    return 0;
#endif
}

static bool data_at(unsigned sub, const char *name, unsigned address, unsigned size)
{
    const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, sub, name);
    return p && p->address == address && p->size == size && !p->encrypted;
}

unsigned bmc_layout_id(void)
{
    const esp_partition_t *a = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, "ota_0");
    const esp_partition_t *b = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_1, "ota_1");
    if (!a || !b || a->size != b->size || a->encrypted || b->encrypted ||
        !data_at(2, "nvs", 0x9000, 0x6000) || !data_at(0, "otadata", 0xf000, 0x2000) ||
        !data_at(1, "phy_init", 0x11000, 0x1000)) return 0;
    unsigned count = 0;
    for (esp_partition_iterator_t it = esp_partition_find(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, NULL);
         it; it = esp_partition_next(it)) ++count;
    if (count == 8 && a->address == 0x220000 && b->address == 0x40000 && a->size == BMC_LARGE_SLOT_BYTES &&
        data_at(0x82, "storage", 0x12000, 0x1d000) &&
        data_at(0x42, "logo_meta", 0x2f000, 0x1000) &&
        data_at(0x41, "boot_logo", 0x30000, 0x10000)) return 2;
    if (a->address == 0x20000 && b->address == 0x1a0000 && a->size == BMC_LEGACY_SLOT_BYTES &&
        data_at(0x82, "storage", 0x3a0000, 0x60000)) {
        /* BootInfo precedes the optional registration of the old logo gap. */
        if (count == 6 || (count == 7 && (data_at(0x41, "boot_logo", 0x320000, 0x80000) ||
            data_at(0x40, "d1s_spl", 0x320000, 0x80000)))) return 1;
    }
    return 0;
}

const char *bmc_layout_slot(void)
{
    const esp_partition_t *slot = esp_ota_get_running_partition();
    return slot ? slot->label : "unknown";
}

uint32_t bmc_layout_slot_size(void)
{
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    return next ? next->size : 0;
}
