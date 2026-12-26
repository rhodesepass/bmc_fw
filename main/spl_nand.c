#include "spl_nand.h"
#include "app_ota.h"
#include "bmc_runtime.h"
#include "bmc_files.h"
#include "sdkconfig.h"
#if !CONFIG_BMC_FAST_SPI_SLAVE
#include "fel_spl.h"
#endif
#include "boot_logo.h"
#include "bootinfo.h"

#include <stdio.h>
#include <stdint.h>
#include <stdatomic.h>
#include <string.h>
#include "board_pins.h"
#include "driver/spi_slave.h"
#include "esp_private/spi_slave_internal.h"
#include "esp_attr.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#if CONFIG_BMC_FAST_SPI_SLAVE
#include "fast_spi_slave.h"
#endif
#include "esp_heap_caps.h"
#include "esp_intr_alloc.h"
#include "esp_log.h"
#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#define SLOT_SIZE 0x20000u
#define PAGE_SIZE 0x800u
#define PAGE_COUNT (SLOT_SIZE / PAGE_SIZE)
#define HEADER_SIZE 4u
#define FRAME_SIZE (HEADER_SIZE + PAGE_SIZE)
#define CHECKSUM_STAMP 0x5f0a6c39u
#define RESET_HOLD_MS 20

static const char *TAG = "spl_nand";
#define CACHE_COUNT 5u
#define INVALID_PAGE UINT32_MAX
#define LOGO_ROW (8 * PAGE_COUNT)
#define LOGO_BLANK 3u
#ifdef EPASS_UNIFIED_SPL
#define STREAM_LOGO 1
#else
#define STREAM_LOGO 0
#endif
static DMA_ATTR uint8_t cache_frames[CACHE_COUNT][FRAME_SIZE];
static uint32_t cache_tags[CACHE_COUNT];
static portMUX_TYPE cache_lock = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t cache_writer;
static TaskHandle_t cache_task;
static const uint8_t *slot_data;
static uint32_t image_length, cache_epoch, requested_page;
static boot_logo_info_t logo_views[LOGO_BLANK + 1];
static const uint8_t *logo_data[LOGO_BLANK + 1];
#if !STREAM_LOGO
static DMA_ATTR uint8_t logo_heads[2][FRAME_SIZE];
#endif
static unsigned desired_view, active_view, reading_view;
static bool recovery_image, bootinfo_ready;
static bool recovery_bootinfo_ready;
static char recovery_bootinfo_text[BOOTINFO_SIZE];
static uint32_t recovery_checksum;
static uint32_t stock_checksum;
static bool rom_window_advanced;
static int selected_cache = -1;
static bool cache_enabled;
static DMA_ATTR uint8_t empty_frame[FRAME_SIZE];
static DMA_ATTR uint8_t busy_frame[FRAME_SIZE];
static uint32_t pending_row = INVALID_PAGE;
static const uint8_t *pending_frame;
#if CONFIG_BMC_FAST_SPI_SLAVE
_Static_assert(FRAME_SIZE == FAST_SPI_SLAVE_FRAME_SIZE && BMC_FILES_BURST_FRAME_SIZE == FAST_SPI_SLAVE_MAX_SIZE,
               "boot and runtime DMA buffer lengths must match the SPI backend");
static DMA_ATTR uint8_t rx_frame[FAST_SPI_SLAVE_MAX_SIZE];
#else
static DMA_ATTR uint8_t rx_frame[FRAME_SIZE];
#endif
static spi_slave_transaction_t transaction;
static volatile bool armed;
static volatile spl_nand_stats_t stats;
static DMA_ATTR uint8_t charge_frame[FRAME_SIZE];
#if !CONFIG_BMC_FAST_SPI_SLAVE
static const uint8_t *fel_frame;
#endif
static bool charge_boot, charge_reset;
static uint32_t charge_delta;
static volatile bool serve_fel;
static bool initialized;
static int64_t first_reset_ready_us;
static esp_err_t image_error;
static portMUX_TYPE trace_lock = portMUX_INITIALIZER_UNLOCKED;
static unsigned trace_count;
static atomic_bool trace_enabled;
static spl_nand_trace_t *trace;

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
           (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void patch_logo_word(uint8_t *p, uint32_t v)
{
    memcpy(p, &v, sizeof(v));
}

static uint32_t IRAM_ATTR view_length(unsigned view)
{
    if (!view) return image_length;
    return STREAM_LOGO ? PAGE_SIZE + logo_views[view].gzip_len : logo_views[view].egon_len;
}

static void copy_page(unsigned index, unsigned page, unsigned view)
{
    uint8_t *frame = cache_frames[index];
    size_t offset = page * PAGE_SIZE;
    size_t count = view_length(view) - offset;
    if (count > PAGE_SIZE) count = PAGE_SIZE;
    memset(frame, 0xff, FRAME_SIZE);
    frame[2] = 0;
    if (STREAM_LOGO && view) {
        /* Mapped flash cannot be accessed by the IRAM transaction callback. */
        if (!page) {
            memcpy(frame + HEADER_SIZE, "LOG1", 4);
            patch_logo_word(frame + HEADER_SIZE + 4, logo_views[view].gzip_len);
            patch_logo_word(frame + HEADER_SIZE + 8, logo_views[view].gzip_crc32);
        } else {
            memcpy(frame + HEADER_SIZE, logo_data[view] + (offset - PAGE_SIZE), count);
        }
        /* READ_CACHE starts with four dummy bytes. Byte 2 also carries
         * the ready bit in the preceding GET_FEATURE transaction. */
        uint32_t crc = esp_rom_crc32_le(0, frame + HEADER_SIZE, PAGE_SIZE);
        frame[0] = (uint8_t)crc;
        frame[1] = (uint8_t)(crc >> 8);
        frame[3] = 0x80 | page;
        return;
    }
    size_t prefix = offset < image_length ? image_length - offset : 0;
    if (prefix > count) prefix = count;
    if (prefix) memcpy(frame + HEADER_SIZE, slot_data + offset, prefix);
    if (!page && !recovery_image && bootinfo_ready) {
        memcpy(frame + HEADER_SIZE + BOOTINFO_OFFSET, bootinfo_text, BOOTINFO_SIZE);
        patch_logo_word(frame + HEADER_SIZE + 12, stock_checksum);
    } else if (!page && recovery_image && recovery_bootinfo_ready) {
        memcpy(frame + HEADER_SIZE + BOOTINFO_OFFSET, recovery_bootinfo_text, BOOTINFO_SIZE);
        patch_logo_word(frame + HEADER_SIZE + 12, recovery_checksum);
    }
    if (prefix < count) {
        unsigned asset = offset + prefix - image_length;
        unsigned tail = count - prefix;
        unsigned n = asset < logo_views[view].gzip_len ? logo_views[view].gzip_len - asset : 0;
        if (n > tail) n = tail;
        if (n) memcpy(frame + HEADER_SIZE + prefix, logo_data[view] + asset, n);
        memset(frame + HEADER_SIZE + prefix + n, 0, tail - n);
    }
}

bool spl_nand_logo_begin_write(unsigned slot)
{
    /* A transfer already using this mapping must finish with the same header and bytes. */
    xSemaphoreTake(cache_writer, portMAX_DELAY);
    portENTER_CRITICAL(&cache_lock);
    bool ready = slot != reading_view;
    if (ready) {
        if (desired_view == slot) desired_view = 0;
        if (active_view == slot) {
            active_view = 0;
            ++cache_epoch;
        }
    }
    portEXIT_CRITICAL(&cache_lock);
    xSemaphoreGive(cache_writer);
    return ready;
}

void spl_nand_logo_publish(unsigned slot, const uint8_t *gzip, const boot_logo_info_t *info)
{
    xSemaphoreTake(cache_writer, portMAX_DELAY);
#if !STREAM_LOGO
    extern const uint8_t _binary_falcon_spl_start[];
    if (slot) {
        uint8_t *head = logo_heads[slot - 1];
        memset(head, 0xff, HEADER_SIZE);
        head[2] = 0;
        memcpy(head + HEADER_SIZE, _binary_falcon_spl_start, PAGE_SIZE);
        memcpy(head + HEADER_SIZE + BOOTINFO_OFFSET, bootinfo_text, BOOTINFO_SIZE);
        patch_logo_word(head + HEADER_SIZE + 12, info->egon_checksum);
        patch_logo_word(head + HEADER_SIZE + 16, info->egon_len);
        patch_logo_word(head + HEADER_SIZE + 0x3c, info->gzip_len);
    }
#endif
    portENTER_CRITICAL(&cache_lock);
    logo_views[slot] = *info;
    logo_data[slot] = gzip;
    if (slot) {
        for (unsigned i = 1; i < CACHE_COUNT; ++i)
            if (cache_tags[i] / PAGE_COUNT == slot) cache_tags[i] = INVALID_PAGE;
    }
    desired_view = slot;
    portEXIT_CRITICAL(&cache_lock);
    xSemaphoreGive(cache_writer);
}

static uint32_t IRAM_ATTR page_tag(uint32_t page, unsigned view)
{
    return page + ((STREAM_LOGO || (page + 1) * PAGE_SIZE > image_length) ? view * PAGE_COUNT : 0);
}

static void prefetch_pages(void)
{
    xSemaphoreTake(cache_writer, portMAX_DELAY);
    portENTER_CRITICAL(&cache_lock);
    uint32_t epoch = cache_epoch, page = requested_page;
    unsigned view = active_view;
    uint32_t length = view_length(view);
    bool enabled = cache_enabled;
    portEXIT_CRITICAL(&cache_lock);
    for (uint32_t wanted = page; enabled && wanted <= page + 2 && wanted * PAGE_SIZE < length; ++wanted) {
        uint32_t tag = page_tag(wanted, view);
        portENTER_CRITICAL(&cache_lock);
        if (!cache_enabled || epoch != cache_epoch || requested_page != page) {
            portEXIT_CRITICAL(&cache_lock);
            break;
        }
        int available = -1;
        bool found = false;
        for (unsigned i = 0; i < CACHE_COUNT; ++i) {
            if (cache_tags[i] == tag) found = true;
            if (i && (int)i != selected_cache && (cache_tags[i] == INVALID_PAGE ||
                (STREAM_LOGO && cache_tags[i] / PAGE_COUNT != view) ||
                cache_tags[i] % PAGE_COUNT + 1 < page || cache_tags[i] % PAGE_COUNT > page + 2)) available = i;
        }
        if (found || available < 0) { portEXIT_CRITICAL(&cache_lock); continue; }
        cache_tags[available] = INVALID_PAGE;
        portEXIT_CRITICAL(&cache_lock);
        copy_page((unsigned)available, wanted, view);
        portENTER_CRITICAL(&cache_lock);
        if (cache_enabled && epoch == cache_epoch) cache_tags[available] = tag;
        portEXIT_CRITICAL(&cache_lock);
    }
    xSemaphoreGive(cache_writer);
}

static void cache_worker(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        prefetch_pages();
    }
}

static void cache_quiesce(void)
{
    portENTER_CRITICAL(&cache_lock);
    cache_enabled = false;
    charge_boot = false;
    charge_reset = false;
    reading_view = 0;
    active_view = 0;
    rom_window_advanced = false;
    pending_row = INVALID_PAGE;
    pending_frame = NULL;
    ++cache_epoch;
    portEXIT_CRITICAL(&cache_lock);
    if (cache_writer) {
        xSemaphoreTake(cache_writer, portMAX_DELAY);
        xSemaphoreGive(cache_writer);
    }
}

static esp_err_t load_frames(bool recovery)
{
    extern const uint8_t _binary_falcon_spl_start[], _binary_falcon_spl_end[];
    const uint8_t *data = _binary_falcon_spl_start;
    size_t capacity = _binary_falcon_spl_end - data;
#if !defined(EPASS_DISPLAY_RESCUE)
    if (recovery) return ESP_ERR_NOT_SUPPORTED;
#elif !STREAM_LOGO
    if (recovery) {
        extern const uint8_t _binary_d1s_recovery_spl_start[], _binary_d1s_recovery_spl_end[];
        data = _binary_d1s_recovery_spl_start;
        capacity = _binary_d1s_recovery_spl_end - data;
    }
#endif
    if (capacity < 32 || capacity > SLOT_SIZE) return ESP_ERR_INVALID_SIZE;
    cache_quiesce();
    if (!cache_writer) cache_writer = xSemaphoreCreateMutex();
    if (!cache_writer) return ESP_ERR_NO_MEM;
    if (!cache_task && xTaskCreate(cache_worker, "spl_cache", 2048, NULL, 24, &cache_task) != pdPASS)
        return ESP_ERR_NO_MEM;
    xSemaphoreTake(cache_writer, portMAX_DELAY);
    for (unsigned i = 0; i < CACHE_COUNT; ++i) cache_tags[i] = INVALID_PAGE;
    selected_cache = -1;
    slot_data = data;
    image_length = get_le32(slot_data + 16);
    esp_err_t err = ESP_ERR_INVALID_SIZE;
    if (memcmp(slot_data + 4, "eGON.BT0", 8) || image_length < 32 ||
        image_length > capacity || (image_length & 0x3ff)) goto done;
    static const uint8_t *checked[2];
    /* The ROM validates the actual stream including the injected BootInfo. */
    if (!checked[recovery] && (recovery || image_length < 0x60 ||
                              memcmp(data + 0x30, STREAM_LOGO ? "SC8S" : "SC8L", 4))) {
        uint32_t checksum = 0;
        for (unsigned i = 0; i < image_length; i += 4)
            checksum += i == 12 ? CHECKSUM_STAMP : get_le32(slot_data + i);
        err = ESP_ERR_INVALID_CRC;
        if (checksum != get_le32(slot_data + 12)) goto done;
        checked[recovery] = data;
    }
    if (!recovery) {
        if (image_length < BOOTINFO_OFFSET + BOOTINFO_SIZE ||
            memcmp(data + BOOTINFO_OFFSET - 8, "BI01", 4) ||
            get_le32(data + BOOTINFO_OFFSET - 4) != BOOTINFO_SIZE)
            goto done;
        if (!bootinfo_ready) {
            err = bootinfo_init();
            if (err != ESP_OK) goto done;
            stock_checksum = get_le32(data + 12) + bootinfo_sum;
            bootinfo_ready = true;
        }
    } else {
        recovery_bootinfo_ready = false;
        if (image_length < BOOTINFO_OFFSET + BOOTINFO_SIZE ||
            memcmp(data + BOOTINFO_OFFSET - 8, "BI01", 4) ||
            get_le32(data + BOOTINFO_OFFSET - 4) != BOOTINFO_SIZE ||
            !recovery_bootinfo_text[0]) {
            err = ESP_ERR_INVALID_SIZE;
            goto done;
        }
        uint32_t sum = 0;
        for (size_t i = 0; i < BOOTINFO_SIZE; ++i)
            sum += (uint32_t)(uint8_t)recovery_bootinfo_text[i] << (8 * (i % 4));
        recovery_checksum = get_le32(data + 12) + sum;
        recovery_bootinfo_ready = true;
    }
    recovery_image = recovery;
    for (unsigned i = 0; i < 3 && i * PAGE_SIZE < image_length; ++i) {
        copy_page(i, i, 0);
        cache_tags[i] = i;
    }
    requested_page = 0;
    err = ESP_OK;
    ESP_LOGI(TAG, "%s: %lu bytes; %u cached pages", recovery ? "recovery" : "Falcon",
             (unsigned long)image_length, CACHE_COUNT);
done:
    if (err != ESP_OK) image_length = 0;
    xSemaphoreGive(cache_writer);
    return err;
}

static const uint8_t *IRAM_ATTR select_page(unsigned row, bool begin)
{
    const uint8_t *frame = empty_frame;
    bool notify = false;
    bool asset = STREAM_LOGO && row >= LOGO_ROW;
    unsigned page = row % PAGE_COUNT;
    portENTER_CRITICAL_ISR(&cache_lock);
    selected_cache = -1;
    if (begin && (!page || (STREAM_LOGO && !asset && active_view))) {
        /* A RESET before a backup copy is still part of the same ROM scan.
         * A watchdog reset starts over at row zero, even before APP traffic. */
        if (!row && charge_reset) charge_boot = false;
        unsigned view;
        if (STREAM_LOGO)
            view = asset ? (desired_view ? desired_view : LOGO_BLANK) : 0;
        else
            view = row < 6 * PAGE_COUNT && !recovery_image ? desired_view : 0;
        if (view != active_view) ++cache_epoch;
        active_view = view;
        reading_view = view;
    }
    uint32_t length = view_length(active_view);
    if (cache_enabled && (!asset || reading_view) && page * PAGE_SIZE < length) {
        if (!page && !asset) {
            /* Cache slot 0 is pinned for the whole session. */
#if STREAM_LOGO
            frame = cache_frames[0];
#else
            frame = active_view ? logo_heads[active_view - 1] : cache_frames[0];
#endif
            if (charge_boot) {
                /* Only these three words vary between stock and Logo headers.
                 * The BI01 slot and checksum delta are ready before SPI arm. */
                const uint32_t *normal = (const uint32_t *)(frame + HEADER_SIZE);
                uint32_t *head = (uint32_t *)(charge_frame + HEADER_SIZE);
                head[12 / 4] = normal[12 / 4] + charge_delta;
                head[16 / 4] = normal[16 / 4];
                head[0x3c / 4] = normal[0x3c / 4];
                frame = charge_frame;
            }
        } else {
            uint32_t tag = page_tag(page, active_view);
            for (unsigned i = 0; i < CACHE_COUNT; ++i)
                if (cache_tags[i] == tag) { selected_cache = i; frame = cache_frames[i]; break; }
            if (selected_cache < 0) {
                frame = NULL;
                if (begin) stats.cache_misses++;
            }
        }
        requested_page = page;
        if (page >= 3 || asset) rom_window_advanced = true;
        notify = begin;
    }
    portEXIT_CRITICAL_ISR(&cache_lock);
    if (notify) {
        BaseType_t wake = pdFALSE;
        vTaskNotifyGiveFromISR(cache_task, &wake);
        if (wake) portYIELD_FROM_ISR();
    }
    return frame;
}

static void IRAM_ATTR unselect_page(void)
{
    portENTER_CRITICAL_ISR(&cache_lock);
    selected_cache = -1;
    pending_row = INVALID_PAGE;
    pending_frame = NULL;
    portEXIT_CRITICAL_ISR(&cache_lock);
}

static void IRAM_ATTR prime_next_rom(void)
{
    bool notify = false;
    portENTER_CRITICAL_ISR(&cache_lock);
    charge_boot = false;
    if (cache_enabled && rom_window_advanced) {
        /* The last completed scan can leave the cache at the end of the
         * previous image. Rewind in idle/app time, before a watchdog reset. */
        requested_page = 0;
        active_view = STREAM_LOGO || recovery_image ? 0 : desired_view;
        reading_view = 0;
        ++cache_epoch;
        rom_window_advanced = false;
        notify = true;
    }
    portEXIT_CRITICAL_ISR(&cache_lock);
    if (notify) {
        BaseType_t wake = pdFALSE;
        vTaskNotifyGiveFromISR(cache_task, &wake);
        if (wake) portYIELD_FROM_ISR();
    }
}

static void IRAM_ATTR transaction_ready(spi_slave_transaction_t *trans)
{
    (void)trans;
    armed = true;
}

static void IRAM_ATTR transaction_done(spi_slave_transaction_t *trans)
{
    if (atomic_load_explicit(&trace_enabled, memory_order_relaxed)) {
        portENTER_CRITICAL_ISR(&trace_lock);
        if (atomic_load_explicit(&trace_enabled, memory_order_relaxed) && trace_count < SPL_NAND_TRACE_COUNT) {
            spl_nand_trace_t *entry = &trace[trace_count++];
            entry->cycles = (uint32_t)esp_timer_get_time();
            entry->bits = trans->trans_len;
            entry->rx = *(uint32_t *)rx_frame;
            entry->tx = *(const uint32_t *)((const uint8_t *)trans->tx_buffer + HEADER_SIZE);
        }
        portEXIT_CRITICAL_ISR(&trace_lock);
    }
    size_t bits = trans->trans_len;
    /* A short GDMA RX tail can be stale. Between PAGE_READ and READ_CACHE
     * the ROM only sends 3-byte GET_FEATURE C0 transactions. */
    if (pending_row != INVALID_PAGE && (bits == 24 || bits == 23)) {
        if (!pending_frame) pending_frame = select_page(pending_row, false);
        trans->tx_buffer = pending_frame ? pending_frame : busy_frame;
        goto rearm;
    }
    if (bits == 32 && rx_frame[0] == 0x13) {
        stats.page_reads++;
        uint32_t row = (uint32_t)rx_frame[1] << 16 | (uint32_t)rx_frame[2] << 8 | rx_frame[3];
        unselect_page();
        if (row >= LOGO_ROW && (!STREAM_LOGO || recovery_image || serve_fel ||
            row > LOGO_ROW + BOOT_LOGO_MAX / PAGE_SIZE))
            trans->tx_buffer = empty_frame;
#if !CONFIG_BMC_FAST_SPI_SLAVE
        else if (serve_fel)
            trans->tx_buffer = row % PAGE_COUNT == 0 ? fel_frame : empty_frame;
#endif
        else {
            pending_row = row;
            pending_frame = select_page(row, true);
            /* The first status poll observes OIP=1 while the page is armed.
             * A cache miss holds OIP until this exact row is DMA-readable. */
            trans->tx_buffer = busy_frame;
        }
        goto rearm;
    }
    if (pending_row != INVALID_PAGE && rx_frame[0] == 0x0b &&
        (bits == FRAME_SIZE * 8 || bits == (FRAME_SIZE + 1) * 8)) {
        stats.cache_reads++;
        portENTER_CRITICAL_ISR(&cache_lock);
        if (reading_view && selected_cache >= 0 &&
            (requested_page + 1) * PAGE_SIZE >= view_length(reading_view))
            reading_view = 0;
        portEXIT_CRITICAL_ISR(&cache_lock);
        unselect_page();
        trans->tx_buffer = busy_frame;
        goto rearm;
    }
    /* The APP can reset itself without going through our GPIO reset path. */
    if (trans->trans_len == 8) {
        portENTER_CRITICAL_ISR(&cache_lock);
        charge_reset = charge_boot && stats.page_reads;
        portEXIT_CRITICAL_ISR(&cache_lock);
        bmc_runtime_boot_seen();
    }
    const uint8_t *file_next;
    if (bmc_files_spi_done(rx_frame, trans->trans_len, &file_next)) {
        unselect_page();
        prime_next_rom();
        trans->tx_buffer = file_next ? file_next : empty_frame;
        goto rearm;
    }
    const uint8_t *ota = bmc_runtime_spi_done(rx_frame, trans->trans_len);
    if (!ota) ota = app_ota_spi_done(rx_frame, trans->trans_len);
    if (ota) {
        unselect_page();
        prime_next_rom();
        trans->tx_buffer = ota;
        goto rearm;
    }
    size_t bytes = trans->trans_len / 8;
    /* GDMA may discard a short RX tail; ROM reset/status are identified by length. */
    if (bytes == FRAME_SIZE && rx_frame[0] == 0x0b) {
        stats.cache_reads++;
    } else if (bytes != 3) {
        if (bytes != 1) stats.unexpected++;
        unselect_page();
        trans->tx_buffer = busy_frame;
    }
    /* The ROM can clock the next command before a task could re-arm the slave. */
rearm:
#if !CONFIG_BMC_FAST_SPI_SLAVE
    stats.queue_error = spi_slave_queue_trans_isr(SPI2_HOST, trans);
#endif
    return;
}

#if CONFIG_BMC_FAST_SPI_SLAVE
static const uint8_t *IRAM_ATTR fast_transaction_done(size_t bits, void *ctx, bool *extended_tx)
{
    (void)ctx;
    transaction.trans_len = bits;
    transaction_done(&transaction);
    *extended_tx = bmc_files_spi_extended_tx(transaction.tx_buffer);
    return transaction.tx_buffer;
}
#endif

esp_err_t spl_nand_prepare(void)
{
    if (initialized)
        return ESP_ERR_INVALID_STATE;
    ESP_RETURN_ON_ERROR(gpio_set_level(BMC_PIN_APP_RESET, 0), TAG, "assert initial reset");
    gpio_config_t reset = {
        .pin_bit_mask = 1ULL << BMC_PIN_APP_RESET,
        .mode = GPIO_MODE_OUTPUT_OD,
    };
    esp_err_t err = gpio_config(&reset);
    if (err != ESP_OK)
        return err;
    first_reset_ready_us = esp_timer_get_time() + RESET_HOLD_MS * 1000;
    image_error = load_frames(false);
    if (image_error != ESP_OK)
        ESP_LOGE(TAG, "SPL unavailable: %s; FEL recovery remains available", esp_err_to_name(image_error));
    else {
        esp_err_t logo = boot_logo_init(slot_data, image_length);
        if (logo != ESP_OK) ESP_LOGW(TAG, "using bare srgnboot: %s", esp_err_to_name(logo));
    }

    memset(empty_frame, 0xff, sizeof(empty_frame));
    empty_frame[2] = 0;
    memcpy(busy_frame, empty_frame, sizeof(busy_frame));
    busy_frame[2] = 1;
#if CONFIG_BMC_FAST_SPI_SLAVE
    err = fast_spi_slave_init(rx_frame, fast_transaction_done, NULL);
#else
    spi_bus_config_t bus = {
        .mosi_io_num = BMC_PIN_SPI_MOSI,
        .miso_io_num = BMC_PIN_SPI_MISO,
        .sclk_io_num = BMC_PIN_SPI_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = FRAME_SIZE,
        .intr_flags = ESP_INTR_FLAG_IRAM | ESP_INTR_FLAG_LEVEL3,
    };
    spi_slave_interface_config_t slave = {
        .spics_io_num = BMC_PIN_SPI_CS,
        .mode = 0,
        .queue_size = 1,
        .flags = SPI_SLAVE_NO_RETURN_RESULT,
        .post_setup_cb = transaction_ready,
        .post_trans_cb = transaction_done,
    };
    err = spi_slave_initialize(SPI2_HOST, &bus, &slave, SPI_DMA_CH_AUTO);
#endif
    if (err != ESP_OK) return err;
    initialized = true;
    return ESP_OK;
}

esp_err_t spl_nand_hold(void)
{
    esp_err_t err = gpio_set_level(BMC_PIN_APP_RESET, 0);
    if (err == ESP_OK) {
        bmc_runtime_reset();
        cache_quiesce();
    }
    return err;
}

static void reset_trace(void)
{
    spl_nand_trace_t *discard = NULL;
    portENTER_CRITICAL(&trace_lock);
    trace_count = 0;
    if (!atomic_load_explicit(&trace_enabled, memory_order_relaxed)) {
        discard = trace;
        trace = NULL;
    }
    portEXIT_CRITICAL(&trace_lock);
    if (discard) heap_caps_free(discard);
}

#if !CONFIG_BMC_FAST_SPI_SLAVE
static void PrepareFelFrame(void)
{
    /* The cache is quiescent. The non-fast passive path can still have one
     * queued DMA transaction, so borrow a different page until the next boot. */
    uint8_t *frame = transaction.tx_buffer == cache_frames[0] ? cache_frames[1] : cache_frames[0];
    memcpy(frame, empty_frame, FRAME_SIZE);
    memcpy(frame + HEADER_SIZE, fel_spl_image, sizeof(fel_spl_image));
    fel_frame = frame;
}
#endif

typedef enum { BOOT_NORMAL, BOOT_FEL, BOOT_RECOVERY, BOOT_CHARGE } boot_mode_t;

static esp_err_t BootImage(boot_mode_t mode)
{
    if (!initialized)
        return ESP_ERR_INVALID_STATE;
    bool fel = mode == BOOT_FEL, recovery = mode == BOOT_RECOVERY;
#if CONFIG_BMC_FAST_SPI_SLAVE
    if (fel) return spl_nand_enter_fel();
#endif
    ESP_RETURN_ON_ERROR(spl_nand_hold(), TAG, "hold reset");
    /* On the first boot RESET has stayed low throughout SPI and BLE setup. */
    bool reset_ready = !fel && !recovery && first_reset_ready_us &&
                       esp_timer_get_time() >= first_reset_ready_us;
    first_reset_ready_us = 0;
    if (!reset_ready) vTaskDelay(pdMS_TO_TICKS(RESET_HOLD_MS) + 1);
#if CONFIG_BMC_FAST_SPI_SLAVE
    ESP_RETURN_ON_ERROR(fast_spi_slave_pause(), TAG, "pause SPI");
#else
    ESP_RETURN_ON_ERROR(spi_slave_queue_reset(SPI2_HOST), TAG, "reset SPI queue");
#endif
#if !CONFIG_BMC_FAST_SPI_SLAVE
    if (fel) PrepareFelFrame();
    else
#endif
    {
        image_error = load_frames(recovery);
        if (image_error != ESP_OK) return image_error;
        if (mode == BOOT_CHARGE) {
            uint32_t sum;
            memcpy(charge_frame, cache_frames[0], FRAME_SIZE);
            char *text = (char *)charge_frame + HEADER_SIZE + BOOTINFO_OFFSET;
            ESP_RETURN_ON_ERROR(BootinfoBuildCharge(text, &sum), TAG, "charge bootinfo");
            charge_delta = sum - bootinfo_sum;
        }
    }
    app_ota_spi_reset();
    serve_fel = fel;
    portENTER_CRITICAL(&cache_lock);
    selected_cache = -1;
    charge_boot = mode == BOOT_CHARGE;
    cache_enabled = !fel;
    portEXIT_CRITICAL(&cache_lock);
    stats = (spl_nand_stats_t){0};
    reset_trace();
    armed = false;
    transaction = (spi_slave_transaction_t) {
        .length = sizeof(rx_frame) * 8,
        .tx_buffer = empty_frame,
        .rx_buffer = rx_frame,
    };
#if CONFIG_BMC_FAST_SPI_SLAVE
    ESP_RETURN_ON_ERROR(fast_spi_slave_arm(empty_frame), TAG, "arm fast SPI");
    armed = true;
#else
    ESP_RETURN_ON_ERROR(spi_slave_queue_trans(SPI2_HOST, &transaction, portMAX_DELAY), TAG, "arm SPI");
#endif
    for (unsigned wait = 0; !armed && wait < 100; wait++)
        vTaskDelay(1);
    if (!armed)
        return ESP_ERR_TIMEOUT;
    ESP_LOGI(TAG, "SPI ready; releasing D1s reset, image=%s", fel ? "FEL" : "SPL");
    ESP_RETURN_ON_ERROR(gpio_set_level(BMC_PIN_APP_RESET, 1), TAG, "release reset");
    return ESP_OK;
}

bool spl_nand_is_fel(void)
{
    return serve_fel;
}

esp_err_t spl_nand_boot(bool fel)
{
    return BootImage(fel ? BOOT_FEL : BOOT_NORMAL);
}

esp_err_t SplNandBootCharge(void)
{
    return BootImage(BOOT_CHARGE);
}

esp_err_t spl_nand_start(void)
{
    esp_err_t err = spl_nand_prepare();
    return err == ESP_OK ? spl_nand_boot(false) : err;
}

void spl_nand_get_stats(spl_nand_stats_t *snapshot)
{
    *snapshot = stats;
}

bool spl_nand_get_trace(unsigned index, spl_nand_trace_t *entry)
{
    portENTER_CRITICAL(&trace_lock);
    bool available = index < trace_count;
    if (available) *entry = trace[index];
    portEXIT_CRITICAL(&trace_lock);
    return available;
}

esp_err_t spl_nand_enter_fel(void)
{
#if CONFIG_BMC_FAST_SPI_SLAVE
    if (!initialized) return ESP_ERR_INVALID_STATE;
    first_reset_ready_us = 0;
    ESP_RETURN_ON_ERROR(spl_nand_hold(), TAG, "hold for FEL");
    vTaskDelay(pdMS_TO_TICKS(RESET_HOLD_MS) + 1);
    ESP_RETURN_ON_ERROR(fast_spi_slave_pause(), TAG, "disable boot NAND");
    serve_fel = true;
    stats = (spl_nand_stats_t){0};
    reset_trace();
    return gpio_set_level(BMC_PIN_APP_RESET, 1);
#else
    return spl_nand_boot(true);
#endif
}

esp_err_t spl_nand_arm_fel_passive(void)
{
    if (!initialized) return ESP_ERR_INVALID_STATE;
    cache_quiesce();
#if CONFIG_BMC_FAST_SPI_SLAVE
    ESP_RETURN_ON_ERROR(fast_spi_slave_pause(), TAG, "disable boot NAND");
#else
    if (!serve_fel) PrepareFelFrame();
#endif
    serve_fel = true;
    return ESP_OK;
}

esp_err_t spl_nand_trace_enable(bool enabled)
{
    portENTER_CRITICAL(&trace_lock);
    if (!enabled || trace) {
        atomic_store_explicit(&trace_enabled, enabled, memory_order_relaxed);
        portEXIT_CRITICAL(&trace_lock);
        return ESP_OK;
    }
    portEXIT_CRITICAL(&trace_lock);
    spl_nand_trace_t *buffer = heap_caps_malloc(sizeof(*trace) * SPL_NAND_TRACE_COUNT,
                                                MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!buffer) return ESP_ERR_NO_MEM;
    portENTER_CRITICAL(&trace_lock);
    if (!trace) {
        trace = buffer;
        buffer = NULL;
    }
    atomic_store_explicit(&trace_enabled, true, memory_order_relaxed);
    portEXIT_CRITICAL(&trace_lock);
    if (buffer) heap_caps_free(buffer);
    return ESP_OK;
}


#ifdef EPASS_DISPLAY_RESCUE
esp_err_t spl_nand_boot_recovery_info(const char *reason, unsigned boot_attempts,
                                      const char *ble_id, const char *ble_default_name,
                                      bool ble_has_alias)
{
    /* Never copy a partially constructed normal snapshot into rescue. */
    const char *base = bootinfo_text;
    if (!bootinfo_ready && bootinfo_init() != ESP_OK) {
        ESP_LOGW(TAG, "using default rescue board information");
        base = "platform=" EPASS_PLATFORM "\nmodel=" EPASS_DEFAULT_MODEL "\nbmc_chip=esp32c3\n";
    }
    memset(recovery_bootinfo_text, 0, sizeof(recovery_bootinfo_text));
    int n = snprintf(recovery_bootinfo_text, sizeof(recovery_bootinfo_text), "%s"
                   "rescue_reason=%s\nboot_attempts=%u\nble_id=%s\nble_default_name=%s\nble_has_alias=%d\n",
                   base, reason && *reason ? reason : "manual",
                   boot_attempts,
                   ble_id && *ble_id ? ble_id : "-",
                   ble_default_name && *ble_default_name ? ble_default_name : "EPASS-BMC",
                   ble_has_alias ? 1 : 0);
    if (n < 0 || (size_t)n >= sizeof(recovery_bootinfo_text)) return ESP_ERR_INVALID_SIZE;
    return BootImage(BOOT_RECOVERY);
}

esp_err_t spl_nand_boot_recovery(void)
{
    return spl_nand_boot_recovery_info("manual", 0, "-", "EPASS-BMC", false);
}
#endif
