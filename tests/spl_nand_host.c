#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>
#include "bootinfo_stub.h"
#include "../main/bootinfo.c"

static uint8_t flash_data[2 * 128 * 1024];
__asm__(".set _binary_falcon_spl_start,flash_data\n"
        ".set _binary_falcon_spl_end,flash_data+131072");
#ifndef EPASS_UNIFIED_SPL
__asm__(
        ".set _binary_d1s_recovery_spl_start,flash_data+131072\n"
        ".set _binary_d1s_recovery_spl_end,flash_data+262144");
#endif
#define EPASS_DISPLAY_RESCUE 1
static const esp_partition_t partition = { sizeof(flash_data) };
static spi_slave_interface_config_t callbacks;
static spi_slave_transaction_t *active;
static int reset_level = -1;
static unsigned reset_releases;
static unsigned queued, notifications, task_count, map_count;
static bool run_cache = true;
static int writer_mutex;
static bool invalidate_during_copy;
static const uint8_t *(*fast_done)(size_t, void *, bool *);
static void *copy_with_interrupt(void *dst, const void *src, size_t length);
#define memcpy copy_with_interrupt
static int64_t clock_us, reset_asserted_us;
#define esp_timer_get_time() (++clock_us)
static inline uint32_t esp_rom_crc32_le(uint32_t seed, const uint8_t *data, size_t n)
{
    return crc32(seed, data, n);
}

#include "../main/spl_nand.c"
#undef memcpy
esp_err_t boot_logo_init(const uint8_t *base, size_t size)
{
    assert(base == flash_data && size == image_length);
    return ESP_OK;
}
#if CONFIG_BMC_FAST_SPI_SLAVE
#include "../main/fast_spi_slave_dma.h"
static bool extended_tx, test_wide;
static uint8_t wide_file[4056], short_control[2052];
#endif
static void *copy_with_interrupt(void *dst, const void *src, size_t length)
{
    void *result = memcpy(dst, src, length);
    if (invalidate_during_copy && length && (uintptr_t)dst >= (uintptr_t)cache_frames &&
        (uintptr_t)dst < (uintptr_t)(cache_frames + CACHE_COUNT)) {
        cache_enabled = false;
        ++cache_epoch;
        invalidate_during_copy = false;
    }
    return result;
}
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return &writer_mutex; }
int xSemaphoreTake(SemaphoreHandle_t mutex, unsigned timeout) { (void)timeout; assert(mutex && !*mutex); *mutex=1; return 1; }
int xSemaphoreGive(SemaphoreHandle_t mutex) { assert(mutex && *mutex); *mutex=0; return 1; }
int xTaskCreate(void (*fn)(void *),const char *name,unsigned stack,void *arg,unsigned priority,TaskHandle_t *handle)
{
    (void)fn;(void)arg;assert(!strcmp(name,"spl_cache") && stack == 2048 && priority == 24);
    ++task_count;*handle=(void *)1;return pdPASS;
}
unsigned ulTaskNotifyTake(int clear,unsigned timeout) { (void)clear;(void)timeout;return 1; }
void vTaskNotifyGiveFromISR(TaskHandle_t task,BaseType_t *wake) { assert(task); ++notifications; *wake=pdTRUE; }
esp_err_t esp_partition_mmap(const esp_partition_t *part,size_t offset,size_t size,int memory,const void **out,esp_partition_mmap_handle_t *handle)
{
    assert(part == &partition && offset == 0 && size == 2*SLOT_SIZE && memory == ESP_PARTITION_MMAP_DATA);
    ++map_count;*out=flash_data;*handle=1;return ESP_OK;
}
#if CONFIG_BMC_FAST_SPI_SLAVE
esp_err_t fast_spi_slave_init(uint8_t *rx, fast_spi_slave_done_cb_t done, void *ctx)
{ assert(rx == rx_frame && sizeof(rx_frame) == 4056 && !ctx); fast_done=done; return ESP_OK; }
esp_err_t fast_spi_slave_arm(const uint8_t *tx)
{ assert(reset_level==0 && tx==empty_frame); transaction.tx_buffer=tx; active=&transaction; armed=true; extended_tx=false; return ESP_OK; }
static bool passive_fel_pause_allowed;
esp_err_t fast_spi_slave_pause(void)
{ assert(reset_level==0 || passive_fel_pause_allowed); active=NULL; return ESP_OK; }
#endif
void app_ota_spi_reset(void) {}
void bmc_runtime_reset(void) {}
static unsigned boot_seen_count;
void bmc_runtime_boot_seen(void) { ++boot_seen_count; }
bool bmc_files_spi_extended_tx(const uint8_t *frame)
{
#if CONFIG_BMC_FAST_SPI_SLAVE
    return frame == wide_file;
#else
    (void)frame;
    return false;
#endif
}
bool bmc_files_spi_done(const uint8_t *data, size_t bits, const uint8_t **next)
{
#if CONFIG_BMC_FAST_SPI_SLAVE
    if (test_wide && bits == 16 * 8 && data[0] == 0x42) { *next = wide_file; return true; }
    if (test_wide && bits == sizeof(wide_file) * 8 && data[0] == 0x43) {
        assert(data[4055] == 0xad); *next = NULL; return true;
    }
#endif
    (void)data; (void)bits; (void)next; return false;
}
const uint8_t *bmc_runtime_spi_done(const uint8_t *rx, size_t bits)
{
    static uint8_t reply[2052];
    if (bits == 64 * 8 && !memcmp(rx, "EPCT", 4)) return reply;
#if CONFIG_BMC_FAST_SPI_SLAVE
    if (test_wide && bits == sizeof(short_control) * 8 && rx[0] == 0x44) return short_control;
#endif
    (void)rx; (void)bits; return NULL;
}
const uint8_t *app_ota_spi_done(const uint8_t *rx, size_t bits) { (void)rx; (void)bits; return NULL; }

int gpio_set_level(gpio_num_t pin, int level)
{
    assert(pin == BMC_PIN_APP_RESET);
    if (level) {
        assert(reset_level == 0 && clock_us - reset_asserted_us >= 20000);
        assert((active && armed) || (serve_fel && active == NULL));
        reset_releases++;
    } else if (reset_level != 0) reset_asserted_us = clock_us;
    reset_level = level;
    return ESP_OK;
}

esp_err_t gpio_config(const gpio_config_t *config)
{
    assert(reset_level == 0);
    assert(config->mode == GPIO_MODE_OUTPUT_OD);
    return ESP_OK;
}

const esp_partition_t *esp_partition_find_first(int type, int subtype, const char *name)
{
    assert(type == ESP_PARTITION_TYPE_DATA && subtype == 0x40);
    assert(strcmp(name, "d1s_spl") == 0);
    return &partition;
}

esp_err_t esp_partition_read(const esp_partition_t *part, size_t offset, void *out, size_t length)
{
    assert(part == &partition && offset + length <= sizeof(flash_data));
    memcpy(out, flash_data + offset, length);
    return ESP_OK;
}

static unsigned trace_allocations;
static bool fail_trace_allocation;

void *heap_caps_malloc(size_t length, int flags)
{
    if (flags == (MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL)) {
        assert(length == SPL_NAND_TRACE_COUNT * sizeof(spl_nand_trace_t));
        trace_allocations++;
        return fail_trace_allocation ? NULL : malloc(length);
    }
    assert(flags == (MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    assert(length <= 4096);
    return malloc(length);
}

void heap_caps_free(void *ptr) { free(ptr); }

esp_err_t spi_slave_initialize(int host, const spi_bus_config_t *bus,
                               const spi_slave_interface_config_t *slave, int dma)
{
    assert(host == SPI2_HOST && dma == SPI_DMA_CH_AUTO);
    assert(bus->mosi_io_num == BMC_PIN_SPI_MOSI && bus->miso_io_num == BMC_PIN_SPI_MISO);
    assert(bus->sclk_io_num == BMC_PIN_SPI_SCLK && slave->spics_io_num == BMC_PIN_SPI_CS);
    assert(slave->mode == 0 && slave->queue_size == 1);
    callbacks = *slave;
    return ESP_OK;
}

esp_err_t spi_slave_queue_trans_isr(int host, spi_slave_transaction_t *trans)
{
    assert(host == SPI2_HOST);
    active = trans;
    queued++;
    callbacks.post_setup_cb(trans);
    return ESP_OK;
}

esp_err_t spi_slave_queue_trans(int host, spi_slave_transaction_t *trans, int timeout)
{
    (void)timeout;
    return spi_slave_queue_trans_isr(host, trans);
}

esp_err_t spi_slave_queue_reset(int host)
{
    assert(host == SPI2_HOST && reset_level == 0);
    active = NULL;
    return ESP_OK;
}

esp_err_t spi_slave_free(int host) { (void)host; return ESP_OK; }
void vTaskDelay(int ticks) { clock_us += (int64_t)ticks * 1000; }

static void put_le32(uint8_t *p, uint32_t value)
{
    for (unsigned i = 0; i < 4; i++)
        p[i] = value >> (8 * i);
}

static void exchange(const uint8_t *command, size_t length, uint8_t *response)
{
    assert(active && length * 8 <= active->length);
#if CONFIG_BMC_FAST_SPI_SLAVE
    dma_descriptor_t chain[2];
    fast_spi_set_tx_chain(chain, active->tx_buffer, extended_tx, empty_frame);
    size_t total = 0;
    for (dma_descriptor_t *d = chain; d; d = d->next) {
        size_t segment = d->dw0 & 0xfff;
        assert(segment == ((d->dw0 >> 12) & 0xfff) && (d->dw0 >> 31) == 1);
        assert(((d->dw0 >> 30) & 1) == !d->next);
        if (d == chain) {
            assert(d->buffer == active->tx_buffer && segment == (extended_tx ? 4056 : 2052));
            assert(d->next == (extended_tx ? NULL : chain + 1));
        } else {
            assert(d == chain + 1 && d->buffer == empty_frame && segment == 2004);
        }
        if (response && length > total) {
            size_t copy = length - total < segment ? length - total : segment;
            memcpy(response + total, d->buffer, copy);
        }
        total += segment;
    }
    assert(total == 4056);
#else
    if (response) memcpy(response, active->tx_buffer, length);
#endif
    /* Model GDMA dropping an incomplete receive word. */
    memcpy(active->rx_buffer, command, length & ~(size_t)3);
    active->trans_len = length * 8;
    unsigned before = queued;
#if CONFIG_BMC_FAST_SPI_SLAVE
    active->tx_buffer=fast_done(length*8,NULL,&extended_tx);
    ++queued;
#else
    (void)fast_done;
    callbacks.post_trans_cb(active);
#endif
    assert(queued == before + 1);
    if (run_cache && notifications) { notifications=0; prefetch_pages(); }
}

static bool cache_busy(void)
{
    const uint8_t command[] = {0x0f, 0xc0, 0xff};
    uint8_t response[sizeof(command)];
    exchange(command,sizeof(command),response);
    return (response[2] & 1) != 0;
}

static void ExpectedHead(uint8_t *head, const uint8_t *base, const char *text)
{
    memcpy(head, base, PAGE_SIZE);
    memcpy(head + BOOTINFO_OFFSET, text, BOOTINFO_SIZE);
    uint32_t sum = 0;
    for (unsigned i = 0; i < get_le32(base + 16); i += 4)
        sum += i == 12 ? CHECKSUM_STAMP : get_le32((i < PAGE_SIZE ? head : base) + i);
    put_le32(head + 12, sum);
}

static void check_cache(const uint8_t *expected)
{
    uint8_t head[PAGE_SIZE];
    uint32_t row = pending_row;
    if (expected == flash_data) {
        ExpectedHead(head, flash_data, bootinfo_text);
        expected = head;
    }
    uint8_t command[4 + 2048] = { 0x0b, 0, 0, 0 };
    uint8_t response[sizeof(command)];
    if (pending_row != INVALID_PAGE) {
        unsigned polls = 0;
        while (cache_busy()) assert(++polls < 8);
    }
    exchange(command, sizeof(command), response);
    for (unsigned i = 0; i < 2048; i++)
        assert(response[4 + i] == (expected ? expected[i] : 0xff));
    if (STREAM_LOGO && expected && row >= LOGO_ROW && row <= LOGO_ROW + 32) {
        uint32_t crc = crc32(0, expected, PAGE_SIZE);
        assert(response[0] == (uint8_t)crc && response[1] == (uint8_t)(crc >> 8));
        assert(!response[2] && response[3] == (0x80 | (row - LOGO_ROW)));
    }
    if (expected && row < LOGO_ROW)
        assert(response[0]==0xff && response[1]==0xff && !response[2] && response[3]==0xff);
}

static void check_trace(void)
{
    const uint8_t page[] = {0x13, 0, 0, 0};
    spl_nand_trace_t first, after;
    assert(!trace_allocations && !spl_nand_get_trace(0, &first));
    fail_trace_allocation = true;
    assert(spl_nand_trace_enable(true) == ESP_ERR_NO_MEM);
    exchange(page, sizeof(page), NULL);
    assert(!spl_nand_get_trace(0, &first));
    assert(spl_nand_trace_enable(false) == ESP_OK && trace_allocations == 1);
    fail_trace_allocation = false;
    assert(spl_nand_trace_enable(true) == ESP_OK);
    exchange(page, sizeof(page), NULL);
    assert(spl_nand_get_trace(0, &first) && first.bits == 32 && first.rx == 0x13);
    assert(spl_nand_trace_enable(false) == ESP_OK);
    exchange(page, sizeof(page), NULL);
    assert(!spl_nand_get_trace(1, &after));
    assert(spl_nand_get_trace(0, &after) && !memcmp(&first, &after, sizeof(after)));
    assert(spl_nand_trace_enable(true) == ESP_OK && trace_allocations == 2);
    exchange(page, sizeof(page), NULL);
    assert(spl_nand_get_trace(1, &after));
    assert(spl_nand_boot(false) == ESP_OK);
    assert(!spl_nand_get_trace(0, &after));
    exchange(page, sizeof(page), NULL);
    assert(spl_nand_get_trace(0, &after));
    assert(spl_nand_trace_enable(false) == ESP_OK);
    assert(spl_nand_boot(false) == ESP_OK && !trace);
    assert(!spl_nand_get_trace(0, &after));
    puts("on-demand trace allocation, readback and reset passed");
}

static void CheckHead(unsigned copy, const uint8_t *expected)
{
    unsigned row = copy * PAGE_COUNT;
    uint8_t read[] = {0x13, 0, row >> 8, row};
    exchange(read, sizeof(read), NULL);
    check_cache(expected);
}

static void CheckFel(void)
{
    assert(spl_nand_is_fel());
#if CONFIG_BMC_FAST_SPI_SLAVE
    assert(!active);
#else
    uint8_t fel[PAGE_SIZE];
    memset(fel, 0xff, sizeof(fel));
    memcpy(fel, fel_spl_image, sizeof(fel_spl_image));
    CheckHead(0, fel);
#endif
}

static void CheckChargeBoot(const uint8_t *stock, const uint8_t *combined,
                            const uint8_t *asset, const boot_logo_info_t *info)
{
    assert(strstr(bootinfo_text, "\nextracmd=quiet init=/preinit -- test\n"));
    assert(!strstr(bootinfo_text, "\ncharge="));
    char text[BOOTINFO_SIZE] = {0};
    assert(strlen(bootinfo_text) + sizeof("charge=1\n") <= sizeof(text));
    strcpy(text, bootinfo_text);
    strcat(text, "charge=1\n");
    uint8_t charge[PAGE_SIZE], logo[PAGE_SIZE], reset[] = {0xff};
    ExpectedHead(charge, stock, text);
    ExpectedHead(logo, combined, text);
    unsigned opens = nvs_opens;
    assert(SplNandBootCharge() == ESP_OK);
    exchange(reset, sizeof(reset), NULL);
    CheckHead(0, charge);
    CheckHead(0, charge);
    assert(spl_nand_hold() == ESP_OK && !charge_boot);
    spl_nand_logo_publish(1, asset, info);
    assert(SplNandBootCharge() == ESP_OK);
    exchange(reset, sizeof(reset), NULL);
    for (unsigned copy = 0; copy < 8; ++copy) {
        if (copy) exchange(reset, sizeof(reset), NULL);
        CheckHead(copy, copy < 6 ? logo : charge);
        CheckHead(copy, copy < 6 ? logo : charge);
    }
    assert(!stats.cache_misses);
    /* A watchdog reset before any application traffic must also boot normally. */
    exchange(reset, sizeof(reset), NULL);
    CheckHead(0, combined);
    CheckHead(7, stock);
    assert(SplNandBootCharge() == ESP_OK);
    CheckHead(0, logo);
    spl_nand_logo_publish(2, asset, info);
    CheckHead(1, logo);
    uint8_t app[64] = {'E', 'P', 'C', 'T'};
    exchange(app, sizeof(app), NULL);
    run_cache = false;
    CheckHead(0, combined);
    CheckHead(7, stock);
    run_cache = true;
    assert(SplNandBootCharge() == ESP_OK && spl_nand_boot(false) == ESP_OK);
    CheckHead(0, combined);
    assert(SplNandBootCharge() == ESP_OK && spl_nand_boot(true) == ESP_OK);
    CheckFel();
    assert(SplNandBootCharge() == ESP_OK);
#if CONFIG_BMC_FAST_SPI_SLAVE
    passive_fel_pause_allowed = true;
    assert(spl_nand_arm_fel_passive() == ESP_OK && !active);
    passive_fel_pause_allowed = false;
#else
    uint8_t backup[] = {0x13, 0, 1, 0x80};
    exchange(backup, sizeof(backup), NULL);
    assert(cache_busy() && !cache_busy());
    assert(active->tx_buffer == charge_frame);
    assert(spl_nand_arm_fel_passive() == ESP_OK);
    check_cache(charge);
    CheckFel();
    assert(spl_nand_boot(false) == ESP_OK);
    exchange(backup, sizeof(backup), NULL);
    assert(cache_busy() && !cache_busy());
    assert(active->tx_buffer == cache_frames[0]);
    assert(spl_nand_arm_fel_passive() == ESP_OK);
    check_cache(stock);
    CheckFel();
#endif
    memcpy(flash_data + SLOT_SIZE, flash_data, SLOT_SIZE);
    assert(SplNandBootCharge() == ESP_OK && spl_nand_boot_recovery() == ESP_OK);
    assert(!strstr(recovery_bootinfo_text, "\ncharge="));
    uint8_t rescue[PAGE_SIZE];
    ExpectedHead(rescue, flash_data + SLOT_SIZE, recovery_bootinfo_text);
    CheckHead(0, rescue);
    assert(spl_nand_boot(false) == ESP_OK);
    CheckHead(0, combined);
    assert(nvs_opens == opens && !memcmp(stock + BOOTINFO_OFFSET, bootinfo_text, BOOTINFO_SIZE));
    puts("one-shot charge, eGON checksum, Logo, reset, FEL and rescue passed");
}

static void logo_pages(unsigned base_size)
{
    static uint8_t asset[65536], combined[SLOT_SIZE], stock[SLOT_SIZE];
    for (unsigned i=0;i<sizeof(asset);i++) asset[i]=(uint8_t)(i*11+5);
    memset(stock,0xff,sizeof(stock)); memcpy(stock,flash_data,base_size);
    strcpy(saved_model, "ArkEPassNext R0.6");
    strcpy(saved_extra, "quiet init=/preinit -- test");
    assert(bootinfo_init() == ESP_OK);
    memcpy(stock + BOOTINFO_OFFSET, bootinfo_text, BOOTINFO_SIZE);
    put_le32(stock+12, get_le32(stock+12) + bootinfo_sum);
    memcpy(combined,stock,sizeof(stock)); memcpy(combined+base_size,asset,sizeof(asset));
    boot_logo_info_t info = {.gzip_len=sizeof(asset),.egon_len=base_size+sizeof(asset)};
    put_le32(combined+16,info.egon_len); put_le32(combined+0x3c,info.gzip_len);
    for (unsigned i=0;i<info.egon_len;i+=4)
        info.egon_checksum+=i==12 ? CHECKSUM_STAMP : get_le32(combined+i);
    put_le32(combined+12,info.egon_checksum);
    assert(spl_nand_start()==ESP_OK);
    spl_nand_logo_publish(1,asset,&info);
    for (unsigned copy=0;copy<8;copy++) {
        const uint8_t *expected=copy>=6 ? stock : combined;
        unsigned size=copy>=6 ? base_size : info.egon_len;
        unsigned pages=(size+PAGE_SIZE-1)/PAGE_SIZE;
        for (unsigned i=0;i<pages+1;i++) {
            unsigned page=i ? i-1 : 0, row=copy*PAGE_COUNT+page;
            const uint8_t read[]={0x13,0,row >> 8,row};
            exchange(read,sizeof(read),NULL);
            if (!copy && !page) assert(!spl_nand_logo_begin_write(1));
            check_cache(expected+page*PAGE_SIZE);
        }
        assert(!reading_view);
    }
    assert(!stats.cache_misses);
    /* Let Linux own SPI0; a soft reset does not call load_frames(). Suppress
     * the scheduler for the first two ROM pages, including the repeated header. */
    uint8_t linux_frame[64] = {'E','P','C','T'};
    exchange(linux_frame,sizeof(linux_frame),NULL);
    uint8_t reset[] = {0xff};
    exchange(reset,sizeof(reset),NULL);
    run_cache=false;
    unsigned pages=(info.egon_len+PAGE_SIZE-1)/PAGE_SIZE;
    for (unsigned i=0;i<pages+1;i++) {
        unsigned page=i ? i-1 : 0;
        if (page==2) run_cache=true;
        uint8_t read[]={0x13,0,0,page};
        exchange(read,sizeof(read),NULL);
        check_cache(combined+page*PAGE_SIZE);
    }
    assert(!stats.cache_misses);
    assert(spl_nand_logo_begin_write(1));
    assert(!desired_view && !active_view);
    uint8_t read[]={0x13,0,0,0};
    exchange(read,sizeof(read),NULL); check_cache(stock);
    puts("virtual eGON crossing half-page, maximum asset, soft reset and independent ROM default copy passed");
    CheckChargeBoot(stock, combined, asset, &info);
}

static void select_row(unsigned row)
{
    const uint8_t read[] = {0x13, row >> 16, row >> 8, row};
    exchange(read,sizeof(read),NULL);
}

static void stream_pages(unsigned size)
{
    assert(STREAM_LOGO && LOGO_ROW == 0x200);
    static uint8_t asset[BOOT_LOGO_MAX], stock[SLOT_SIZE];
    uint8_t meta[PAGE_SIZE];
    memset(meta,0xff,sizeof(meta));
    memcpy(meta,"LOG1",4);
    put_le32(meta+4,0);
    put_le32(meta+8,0);
    for (unsigned i=0;i<sizeof(asset);i++) asset[i]=(uint8_t)(i*13+i/PAGE_SIZE);
    memset(stock,0xff,sizeof(stock));
    memcpy(stock,flash_data,size);
    assert(spl_nand_start()==ESP_OK);
    ExpectedHead(stock,flash_data,bootinfo_text);
    select_row(0x201); check_cache(NULL);
    select_row(0x200); check_cache(meta);
    assert(!reading_view);
    select_row(0x201); check_cache(NULL);
    unsigned initial_misses=stats.cache_misses;
    boot_logo_info_t info={.gzip_len=sizeof(asset),.gzip_crc32=crc32(0,asset,sizeof(asset)),.egon_len=size};
    spl_nand_logo_publish(1,asset,&info);
    for (unsigned copy=0;copy<8;copy++) {
        CheckHead(copy,stock);
        for (unsigned p=0;p*PAGE_SIZE<size;p++) {
            select_row(copy*PAGE_COUNT+p);
            check_cache(stock+p*PAGE_SIZE);
        }
        assert(!reading_view && !active_view);
    }
    assert(stats.cache_misses==initial_misses);
    uint8_t control[64]={'E','P','C','T'};
    exchange(control,sizeof(control),NULL);
    run_cache=false;
    select_row(0x200);
    assert(cache_busy() && cache_busy());
    run_cache=true;
    prefetch_pages();
    put_le32(meta+4,info.gzip_len);
    put_le32(meta+8,info.gzip_crc32);
    check_cache(meta);
    assert(reading_view==1 && !spl_nand_logo_begin_write(1));
    for (unsigned i=0;i<BOOT_LOGO_MAX/PAGE_SIZE;i++) {
        select_row(0x201+i);
        assert(!spl_nand_logo_begin_write(1));
        check_cache(asset+i*PAGE_SIZE);
    }
    assert(!reading_view && stats.cache_misses==initial_misses+1);
    /* A retry after READ_CACHE consumed the final page must reselect the asset. */
    select_row(0x220); check_cache(NULL);
    select_row(0x200); check_cache(meta);
    select_row(0x220); check_cache(asset+BOOT_LOGO_MAX-PAGE_SIZE);
    assert(!reading_view);
    select_row(0x221); check_cache(NULL);
    assert(spl_nand_logo_begin_write(1));
    asset[0]^=0x45;
    info.gzip_len=PAGE_SIZE+5;
    info.gzip_crc32=crc32(0,asset,info.gzip_len);
    put_le32(meta+4,info.gzip_len);
    put_le32(meta+8,info.gzip_crc32);
    spl_nand_logo_publish(1,asset,&info);
    select_row(0x200); check_cache(meta);
    select_row(0x201); check_cache(asset);
    assert(!spl_nand_logo_begin_write(1));
    select_row(0x200); check_cache(meta);
    select_row(0x201); check_cache(asset);
    /* A newly published bank must not replace the pinned transfer mid-page. */
    info.gzip_crc32=crc32(0,asset+PAGE_SIZE,info.gzip_len);
    spl_nand_logo_publish(2,asset+PAGE_SIZE,&info);
    uint8_t last[PAGE_SIZE];
    memset(last,0xff,sizeof(last));
    memcpy(last,asset+PAGE_SIZE,5);
    select_row(0x202); check_cache(last);
    assert(spl_nand_logo_begin_write(1));
    put_le32(meta+8,info.gzip_crc32);
    select_row(0x200); check_cache(meta);
    select_row(0x201); check_cache(asset+PAGE_SIZE);
    assert(!spl_nand_logo_begin_write(2));
    exchange(control,sizeof(control),NULL);
    assert(!reading_view && !active_view && spl_nand_logo_begin_write(2));
    run_cache=false;
    CheckHead(0,stock);
    select_row(1); check_cache(stock+PAGE_SIZE);
    run_cache=true;
    assert(SplNandBootCharge()==ESP_OK);
    uint8_t head[PAGE_SIZE];
    char text[BOOTINFO_SIZE]={0};
    strcpy(text,bootinfo_text);
    strcat(text,"charge=1\n");
    ExpectedHead(head,flash_data,text);
    CheckHead(0,head);
    assert(spl_nand_boot_recovery_info("ota_pending",3,"-","EPASS-BMC",false)==ESP_OK);
    assert(slot_data==flash_data && !strstr(recovery_bootinfo_text,"\ncharge="));
    assert(strstr(recovery_bootinfo_text,"\nrescue_reason=ota_pending\nboot_attempts=3\n"));
    ExpectedHead(head,flash_data,recovery_bootinfo_text);
    CheckHead(0,head);
    select_row(0x200); check_cache(NULL);
    assert(spl_nand_boot(false)==ESP_OK);
    CheckHead(0,stock);
    assert(spl_nand_boot(true)==ESP_OK);
    CheckFel();
    puts("shared SPL, native FEL, charge and rescue headers, 32 logo pages and stream isolation passed");
}

static bool held, rescue_mode, fel_default;
static esp_err_t spi_error;
static int64_t normal_boot_started_ms;
static esp_err_t persist_mode(bool fel) { fel_default = fel; return ESP_OK; }
void app_ota_normal_boot(void) {}
esp_err_t bmc_runtime_power_on(void) { return ESP_OK; }
static esp_err_t bmc_debug_enter_rescue(const char *reason)
{
    assert(held && !strcmp(reason, "boot_failed"));
    spi_error = spl_nand_boot_recovery_info(reason, 1, "-", NULL, false);
    if (!spi_error) { held = false; rescue_mode = true; }
    return spi_error;
}
static esp_err_t manual(const char *request)
{
    char response[96];
    size_t capacity = sizeof(response);
    esp_err_t err = ESP_OK;
#define esp_err_to_name(x) ((x) ? "error" : "ok")
#include "manual_boot.h"
    return err;
}

int main(int argc, char **argv)
{
    memset(flash_data, 0xff, sizeof(flash_data));
    for (unsigned i = 0; i < 128 * 1024; i++)
        flash_data[i] = (i / 2048 * 7 + i % 251) & 0xff;
    memcpy(flash_data + 4, "eGON.BT0", 8);
    unsigned image_size = argc>1 && !strcmp(argv[1],"52-pages") ? 104*1024 : 128*1024;
    if (argc>1 && !strcmp(argv[1],"logo")) image_size=0xdc00;
    if (argc>1 && !strcmp(argv[1],"stream")) image_size=0x12c00;
    memcpy(flash_data + BOOTINFO_OFFSET - 8, "BI01", 4);
    put_le32(flash_data + BOOTINFO_OFFSET - 4, BOOTINFO_SIZE);
    memset(flash_data + BOOTINFO_OFFSET, 0, BOOTINFO_SIZE);
    put_le32(flash_data + 16, image_size);
    put_le32(flash_data + 12, 0x5f0a6c39);
    uint32_t checksum = 0;
    for (unsigned i = 0; i < image_size; i += 4)
        checksum += get_le32(flash_data + i);
    put_le32(flash_data + 12, checksum);
    if (argc>1 && (!strcmp(argv[1],"logo") || !strcmp(argv[1],"stream"))) {
        if (argc > 2) {
            FILE *file = fopen(argv[2], "rb");
            assert(file);
            image_size = fread(flash_data, 1, SLOT_SIZE, file);
            assert(feof(file) && image_size == get_le32(flash_data + 16));
            assert(image_size >= PAGE_SIZE && image_size <= SLOT_SIZE);
            assert(!memcmp(flash_data+0x30, STREAM_LOGO ? "SC8S" : "SC8L",4));
            fclose(file);
        }
        if (STREAM_LOGO) stream_pages(image_size);
        else logo_pages(image_size);
        return 0;
    }

    if (argc > 1 && !strcmp(argv[1], "rescue-nvs")) {
        memcpy(flash_data + SLOT_SIZE, flash_data, SLOT_SIZE);
        nvs_open_error = ESP_FAIL;
        assert(spl_nand_prepare() == ESP_OK && image_error == ESP_FAIL);
        assert(spl_nand_boot_recovery_info("ota_pending", 1, "-", NULL, false) == ESP_OK);
        assert(strstr(recovery_bootinfo_text, "platform=" EPASS_PLATFORM "\nmodel=" EPASS_DEFAULT_MODEL "\n"));
        assert(strstr(recovery_bootinfo_text, "rescue_reason=ota_pending\n"));
        uint8_t head[PAGE_SIZE];
        ExpectedHead(head, flash_data + SLOT_SIZE, recovery_bootinfo_text);
        CheckHead(0, head);
        assert(!bootinfo_ready);
        puts("NVS unavailable: verified rescue defaults, reason and eGON checksum");
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "manual-failure")) {
        memcpy(flash_data + SLOT_SIZE, flash_data, SLOT_SIZE);
        assert(spl_nand_start() == ESP_OK);
        put_le32(flash_data + 16, 123);
        assert(manual("boot") == ESP_ERR_INVALID_SIZE);
        assert(rescue_mode && !held && reset_level && active && reset_releases == 2);
        put_le32(flash_data + 16, image_size);
        assert(manual("reset") == ESP_OK);
        assert(!rescue_mode && !held && reset_level && active && reset_releases == 3);
        puts("manual SPL fault: rescue armed automatically, original error preserved, reset recovered");
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "initial-reset")) {
        assert(spl_nand_prepare() == ESP_OK);
        clock_us += 30000;
        int64_t before = clock_us;
        assert(spl_nand_boot(false) == ESP_OK);
        assert(clock_us - before < 1000 && reset_releases == 1);
        before = clock_us;
        assert(spl_nand_boot(false) == ESP_OK);
        assert(clock_us - before >= 20000 && reset_releases == 2);
        return 0;
    }

    if (argc > 1 && strcmp(argv[1], "bad-size") == 0) {
        const unsigned lengths[]={0,31,1023,1025,SLOT_SIZE+1024};
        for(unsigned i=0;i<sizeof(lengths)/sizeof(lengths[0]);++i) {
            put_le32(flash_data+16,lengths[i]);
            assert(load_frames(0)==ESP_ERR_INVALID_SIZE);
            assert(!cache_enabled && image_length==0);
        }
        put_le32(flash_data+16,1024);put_le32(flash_data+12,CHECKSUM_STAMP);
        uint32_t short_sum=0;
        for(unsigned i=0;i<1024;i+=4) short_sum+=get_le32(flash_data+i);
        put_le32(flash_data+12,short_sum);
        assert(load_frames(0)==ESP_OK && cache_tags[0]==0 && cache_tags[1]==INVALID_PAGE);
        uint8_t head[PAGE_SIZE];
        ExpectedHead(head, flash_data, bootinfo_text);
        assert(!memcmp(cache_frames[0]+HEADER_SIZE,head,1024));
        for(unsigned i=1024;i<PAGE_SIZE;++i) assert(cache_frames[0][HEADER_SIZE+i]==0xff);
        puts("invalid image boundaries rejected; 1KiB image padded safely"); return 0;
    }
    if (argc > 1 && strcmp(argv[1], "52-pages") == 0) {
        assert(spl_nand_start()==ESP_OK);
        for(unsigned n=0;n<53;++n) {
            unsigned row=n ? n-1 : 0;
            uint8_t read[]={0x13,0,0,row};exchange(read,sizeof(read),NULL);
            check_cache(flash_data+row*PAGE_SIZE);
        }
        assert(stats.page_reads==53 && stats.cache_reads==53 && stats.cache_misses==0);
        assert(spl_nand_boot(false)==ESP_OK);
        assert(cache_tags[0]==0 && cache_tags[1]==1 && cache_tags[2]==2);
        assert(task_count==1 && map_count==0);
        puts("53 reads of 52-page SPL with repeat page zero passed");return 0;
    }
    if (argc > 1 && strcmp(argv[1], "bad-checksum") == 0) {
        flash_data[300] ^= 1;
        assert(spl_nand_start() == ESP_ERR_INVALID_CRC);
        assert(reset_level == 0 && reset_releases == 0 && active == NULL);
        puts("bad checksum keeps D1s reset asserted");
        assert(spl_nand_boot(true) == ESP_OK);
        CheckFel();
        assert(reset_releases == 1 && spl_nand_is_fel());
        return 0;
    }

    assert(spl_nand_start() == ESP_OK);
    if (argc > 1 && !strcmp(argv[1], "trace")) {
        check_trace();
        return 0;
    }
#if CONFIG_BMC_FAST_SPI_SLAVE
    if (argc > 1 && !strcmp(argv[1], "runtime-wide")) {
        uint8_t command[4056] = {0x44}, response[4056];
        test_wide = true;
        memset(short_control, 0xbc, sizeof(short_control));
        memset(wide_file, 0x9d, sizeof(wide_file));
        exchange(command, 2052, NULL);
        assert(!extended_tx && active->tx_buffer == short_control);
        command[0]=0x43; command[4055]=0xad;
        exchange(command, sizeof(command), response);
        assert(!memcmp(response, short_control, 2052) && !memcmp(response+2052, empty_frame, 2004));
        command[0]=0x42;
        exchange(command, 16, NULL);
        assert(extended_tx);
        command[0]=0x43;
        exchange(command, sizeof(command), response);
        assert(!memcmp(response, wide_file, sizeof(response)) && !extended_tx);
        command[0]=0x42; exchange(command, 16, NULL);
        assert(extended_tx);
        exchange(command, 1, NULL);
        assert(boot_seen_count == 1 && !extended_tx && active->tx_buffer == busy_frame);
        assert(fast_spi_received_bits(4056 * 8 - 1) == 4056 * 8);
        assert(fast_spi_received_bits(2052 * 8 - 1) == 2052 * 8);
        assert(fast_spi_received_bits(16 * 8 - 1) == 16 * 8 - 1);
        puts("4056-byte RX, long/short TX chains, padding, and short boot reset passed");
        return 0;
    }
#endif
    assert(reset_level == 1 && reset_releases == 1);
    check_cache(NULL);
    uint8_t reset[] = { 0xff };
    exchange(reset, sizeof(reset), NULL);
    check_cache(NULL);
    for (unsigned row = 0; row < 64; ++row) {
        uint8_t read[] = {0x13, 0, 0, row};
        exchange(read, sizeof(read), NULL);
        check_cache(flash_data + row * PAGE_SIZE);
        if (row > 1) {
            uint8_t back[] = {0x13, 0, 0, row - 1};
            exchange(back, sizeof(back), NULL);
            check_cache(flash_data + (row-1) * PAGE_SIZE);
            exchange(read, sizeof(read), NULL);
            check_cache(flash_data + row * PAGE_SIZE);
        }
    }
    assert(stats.cache_misses == 0);
    const unsigned rows[] = {0, 0, 64, 511, 512};
    for (unsigned i = 0; i < sizeof(rows)/sizeof(rows[0]); ++i) {
        unsigned row=rows[i];
        uint8_t read[]={0x13,row>>16,row>>8,row};
        exchange(read,sizeof(read),NULL);
        check_cache(row == 512 ? NULL : flash_data + (row % PAGE_COUNT)*PAGE_SIZE);
    }
    assert(stats.cache_misses == 1);
    assert(spl_nand_boot(false) == ESP_OK);
    run_cache=false;
    for (unsigned row=0;row<4;++row) {
        uint8_t read[]={0x13,0,0,row};exchange(read,sizeof(read),NULL);
        if (row<3) check_cache(flash_data+row*PAGE_SIZE);
        else assert(cache_busy() && cache_busy() && cache_busy());
    }
    assert(stats.cache_misses == 1);
    run_cache=true;
    prefetch_pages();
    check_cache(flash_data+3*PAGE_SIZE);
    assert(spl_nand_boot(false) == ESP_OK);
    run_cache=false;
    uint8_t page1[]={0x13,0,0,1};exchange(page1,sizeof(page1),NULL);
    assert(cache_busy() && !cache_busy());
    uint8_t protected_page[FRAME_SIZE];memcpy(protected_page,transaction.tx_buffer,FRAME_SIZE);
    invalidate_during_copy=true;prefetch_pages();
    assert(!cache_enabled && !memcmp(protected_page,transaction.tx_buffer,FRAME_SIZE));
    for(unsigned i=0;i<CACHE_COUNT;++i) assert(cache_tags[i]!=3);
    run_cache=true;
    assert(spl_nand_boot(false) == ESP_OK);
    exchange(reset, sizeof(reset), NULL);
    check_cache(NULL);
    assert(spl_nand_start() == ESP_ERR_INVALID_STATE);
    assert(spl_nand_boot(true) == ESP_OK);
    uint8_t row0[] = {0x13, 0, 0, 0};
    CheckFel();
    assert(spl_nand_boot(false) == ESP_OK);
    exchange(row0, sizeof(row0), NULL);
    check_cache(flash_data);
    memcpy(flash_data + SLOT_SIZE, flash_data, SLOT_SIZE);
    flash_data[SLOT_SIZE+0x400]^=0x55;
    put_le32(flash_data+SLOT_SIZE+12,CHECKSUM_STAMP);
    checksum=0;
    for(unsigned i=0;i<SLOT_SIZE;i+=4) checksum+=get_le32(flash_data+SLOT_SIZE+i);
    put_le32(flash_data+SLOT_SIZE+12,checksum);
    assert(spl_nand_boot_recovery() == ESP_OK);
    exchange(row0, sizeof(row0), NULL);
    uint8_t expected_rec[2048];
    ExpectedHead(expected_rec, STREAM_LOGO ? flash_data : flash_data + SLOT_SIZE, recovery_bootinfo_text);
    assert(strstr(recovery_bootinfo_text, "rescue_reason=manual") != NULL);
    check_cache(expected_rec);
#if CONFIG_BMC_FAST_SPI_SLAVE
    passive_fel_pause_allowed = true;
#endif
    assert(reset_level == 1);
    assert(spl_nand_arm_fel_passive() == ESP_OK);
#if CONFIG_BMC_FAST_SPI_SLAVE
    passive_fel_pause_allowed = false;
    assert(active == NULL);
#endif
    assert(reset_level == 1 && spl_nand_is_fel());
    assert(spl_nand_boot(false) == ESP_OK);
    exchange(row0, sizeof(row0), NULL);
    check_cache(flash_data);
    assert(task_count==1 && map_count==0);
    assert(sizeof(cache_frames)==5*2052);
    puts("bounded cache: sequential 64 pages, backtrack, repeat0, miss/retry, epoch, DMA exclusion, slot reset");
    return 0;
}
