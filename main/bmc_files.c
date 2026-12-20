#include <stdbool.h>
#include <string.h>
#include "bmc_files.h"
#include "bmc_link.h"
#include "esp_attr.h"
#include "esp_memory_utils.h"
#include "sdkconfig.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
#if CONFIG_BMC_FAST_SPI_SLAVE
#define FILE_DMA_SIZE BMC_FILES_BURST_FRAME_SIZE
#else
#define FILE_DMA_SIZE BMC_FILES_FRAME_SIZE
#endif
static DMA_ATTR uint32_t file_frames[2][FILE_DMA_SIZE / 4];
static uint32_t *pending_frame = file_frames[0];
static const uint32_t *file_dma_active;
static uint8_t *pending = (uint8_t *)file_frames[0] + BMC_FILES_HEADER_SIZE;
#if CONFIG_BMC_FAST_SPI_SLAVE
_Static_assert(BMC_FILES_HEADROOM + BMC_FILES_SIZE + BMC_FILES_TAILROOM <= FILE_DMA_SIZE,
               "the idle DMA slot must hold the framed HTTP response");
static uint8_t *file_response;
#else
static uint8_t response_storage[BMC_FILES_HEADROOM + BMC_FILES_SIZE + BMC_FILES_TAILROOM];
static uint8_t *const file_response = response_storage + BMC_FILES_HEADROOM;
#endif
static size_t pending_length, response_length;
static uint32_t serial;
static bool busy, completed, cancelled;
static SemaphoreHandle_t changed;
static uint32_t file_epoch, owner_link;
static bool file_allowed;
static uint32_t stream_session, stream_link;
#define BURST_CHUNKS ((BMC_FILES_BURST_SIZE + BMC_FILES_BURST_CHUNK - 1) / BMC_FILES_BURST_CHUNK)
static struct {
    const uint8_t *request;
    const uint32_t *prepared;
    uint32_t epoch;
    uint32_t crc[BURST_CHUNKS], reply_crc[BURST_CHUNKS];
    size_t length;
    uint8_t *reply;
    size_t capacity, received, total, acknowledged;
} burst;

#define BURST_REQUEST 0x33514642u
#define BURST_FETCH   0x33464642u
#define BURST_REPLY   0x33524642u
#define BURST_ACK     0x33414642u

void bmc_files_epoch(uint32_t epoch)
{
    portENTER_CRITICAL(&lock);
    file_epoch = epoch;
    file_allowed = false;
    stream_session = 0;
    portEXIT_CRITICAL(&lock);
    bmc_files_cancel();
}

void bmc_files_allow(bool allowed)
{
    portENTER_CRITICAL(&lock);
    bool stop = file_allowed && !allowed;
    file_allowed = allowed;
    if (!allowed) stream_session = 0;
    portEXIT_CRITICAL(&lock);
    if (stop) bmc_files_cancel();
}

bool bmc_files_set_stream_session(uint32_t session)
{
    portENTER_CRITICAL(&lock);
    /* Bind an open receiver to the network it actually opened on. Link
     * invalidation takes this lock only after publishing the new epoch. */
    uint32_t link = session && file_allowed ? bmc_link_ready_epoch() : 0;
    bool stop = stream_session && (stream_session != session || stream_link != link);
    stream_session = link ? session : 0;
    stream_link = link;
    portEXIT_CRITICAL(&lock);
    if (stop || !session) bmc_files_cancel();
    return !session || link != 0;
}

uint32_t bmc_files_stream_session(void)
{
    portENTER_CRITICAL(&lock);
    uint32_t session = file_allowed && stream_session && bmc_link_session_valid(stream_link) ?
                       stream_session : 0;
    portEXIT_CRITICAL(&lock);
    return session;
}

bool bmc_files_activity(bool *streaming)
{
    /* Poll-only SPI traffic does not advance the file transaction ID. */
    static uint32_t last_serial;
    portENTER_CRITICAL(&lock);
    bool active = file_allowed && (busy || serial != last_serial);
    *streaming = active && stream_session != 0;
    last_serial = serial;
    portEXIT_CRITICAL(&lock);
    return active;
}

esp_err_t bmc_files_init(void)
{
    if (!changed) changed = xSemaphoreCreateBinary();
    return changed ? ESP_OK : ESP_ERR_NO_MEM;
}

void bmc_files_cancel_link(uint32_t link)
{
    portENTER_CRITICAL(&lock);
    if (link && stream_link == link) stream_session = stream_link = 0;
    if (link && (!busy || owner_link != link)) {
        portEXIT_CRITICAL(&lock);
        return;
    }
    pending_length = 0;
    burst.acknowledged = 0;
    cancelled = true;
    portEXIT_CRITICAL(&lock);
    if (changed) xSemaphoreGive(changed);
}

void bmc_files_cancel(void)
{
    bmc_files_cancel_link(0);
}

size_t bmc_files_poll(uint8_t *data)
{
    portENTER_CRITICAL(&lock);
    size_t length = pending_length;
    if (length) memcpy(data, pending, length);
    portEXIT_CRITICAL(&lock);
    return length;
}

static uint32_t *IRAM_ATTR spare_frame(void)
{
    return file_dma_active == file_frames[0] ? file_frames[1] : file_frames[0];
}

static bool IRAM_ATTR accept_reply(const uint8_t *data, size_t length)
{
    if (length < 4 || length > BMC_FILES_WIRE_SIZE) return false;
    bool valid = busy && !burst.length && !cancelled && !memcmp(data, &serial, sizeof(serial));
    if (valid && !completed) {
        response_length = length - 4;
#if CONFIG_BMC_FAST_SPI_SLAVE
        /* Completion retires the request. A leased response keeps this slot private until release. */
        file_response = (uint8_t *)spare_frame() + BMC_FILES_HEADROOM;
#endif
        memcpy(file_response, data + 4, response_length);
        pending_length = 0;
        completed = true;
    }
    return valid;
}

bool bmc_files_reply(const uint8_t *data, size_t length)
{
    portENTER_CRITICAL(&lock);
    bool valid = accept_reply(data, length);
    portEXIT_CRITICAL(&lock);
    if (valid && changed) xSemaphoreGive(changed);
    return valid;
}

bool IRAM_ATTR bmc_files_spi_extended_tx(const uint8_t *frame)
{
    return FILE_DMA_SIZE == BMC_FILES_BURST_FRAME_SIZE &&
        (frame == (const uint8_t *)file_frames[0] || frame == (const uint8_t *)file_frames[1]);
}

static void IRAM_ATTR burst_header(uint32_t *header, uint32_t kind, uint32_t epoch, uint32_t id,
                                   size_t length, size_t offset)
{
    header[0] = kind;
    header[1] = epoch;
    header[2] = id;
    header[3] = length;
    header[4] = offset;
}

static uint32_t burst_piece_crc(uint32_t kind, uint32_t epoch, uint32_t id, const uint8_t *data,
                                size_t length, size_t offset)
{
    uint32_t header[5];
    burst_header(header, kind, epoch, id, length, offset);
    size_t count = length - offset;
    if (count > BMC_FILES_BURST_CHUNK) count = BMC_FILES_BURST_CHUNK;
    uint32_t crc = esp_rom_crc32_le(0, (const uint8_t *)header, sizeof(header));
    crc = esp_rom_crc32_le(crc, data + offset, count);
    size_t padding = (4 - (count & 3)) & 3;
    const uint32_t zero = 0;
    return padding ? esp_rom_crc32_le(crc, (const uint8_t *)&zero, padding) : crc;
}

static const uint32_t *IRAM_ATTR burst_chunk(size_t offset)
{
    if (!burst.request || completed || cancelled || offset >= burst.length ||
        offset % BMC_FILES_BURST_CHUNK) return NULL;
    /* Repeated header probes clock the first data frame without consuming it. */
    if (burst.prepared && burst.prepared[0] == BURST_REQUEST && burst.prepared[4] == offset)
        return burst.prepared;
    size_t count = burst.length - offset;
    if (count > BMC_FILES_BURST_CHUNK) count = BMC_FILES_BURST_CHUNK;
    uint32_t *frame = spare_frame();
    size_t crc_offset = 20 + ((count + 3) & ~(size_t)3);
    burst_header(frame, BURST_REQUEST, file_epoch, serial, burst.length, offset);
    memcpy(frame + 5, burst.request + offset, count);
    memset((uint8_t *)frame + 20 + count, 0, FILE_DMA_SIZE - 20 - count);
    frame[crc_offset / 4] = burst.crc[offset / BMC_FILES_BURST_CHUNK];
    burst.prepared = frame;
    return frame;
}

static const uint32_t *IRAM_ATTR burst_ack(size_t received)
{
    uint32_t *frame = spare_frame();
    if (frame[0] != BURST_ACK)
        memset(frame + 5, 0, FILE_DMA_SIZE - 20);
    frame[0] = BURST_ACK;
    frame[1] = file_epoch;
    frame[2] = serial;
    frame[3] = received;
    frame[4] = esp_rom_crc32_le(0, (const uint8_t *)frame, 16);
    return frame;
}

static bool IRAM_ATTR valid_burst_layout(const uint32_t *words, size_t size)
{
    if (size < 28 || !words[3] || words[3] > BMC_FILES_BURST_SIZE ||
        words[4] >= words[3] || words[4] % BMC_FILES_BURST_CHUNK)
        return false;
    size_t count = words[3] - words[4];
    if (count > BMC_FILES_BURST_CHUNK) count = BMC_FILES_BURST_CHUNK;
    if (size != 24 + ((count + 3) & ~(size_t)3)) return false;
    const uint8_t *data = (const uint8_t *)words;
    for (size_t i = 20 + count; i < size - 4; ++i)
        if (data[i]) return false;
    return true;
}

static const uint32_t *IRAM_ATTR accept_burst(const uint32_t *words, size_t size, bool *delivered)
{
    size_t total = words[3], offset = words[4];
    if (burst.acknowledged == total) return burst_ack(total);
    if (!burst.request || cancelled || completed || total > burst.capacity)
        return NULL;
    if (!offset) {
        burst.total = total;
        burst.received = 0;
    }
    if (burst.total != total || offset != burst.received) return NULL;
    size_t count = total - offset;
    if (count > BMC_FILES_BURST_CHUNK) count = BMC_FILES_BURST_CHUNK;
    memcpy(burst.reply + offset, words + 5, count);
    burst.reply_crc[offset / BMC_FILES_BURST_CHUNK] = words[size / 4 - 1];
    burst.received += count;
    if (burst.received == total) {
        burst.acknowledged = total;
        response_length = total;
        *delivered = completed = true;
    }
    return burst_ack(burst.received);
}

bool IRAM_ATTR bmc_files_spi_done(const uint8_t *data, size_t bits, const uint8_t **next)
{
    const uint32_t *words = (const uint32_t *)data;
    if (bits < 32 || (words[0] != BMC_FILES_PROBE_MAGIC && words[0] != BMC_FILES_REPLY_MAGIC &&
                      words[0] != BURST_FETCH && words[0] != BURST_REPLY))
        return false;
    *next = NULL;
    size_t size = bits / 8;
    bool valid = !(bits % 32) && size >= BMC_FILES_HEADER_SIZE &&
        size <= FILE_DMA_SIZE;
    bool probe = words[0] == BMC_FILES_PROBE_MAGIC;
    if (valid && words[0] == BURST_FETCH) {
        valid = size >= 20 && words[4] == esp_rom_crc32_le(0, data, 16);
        for (size_t i = 5; valid && i < size / 4; ++i) valid = words[i] == 0;
    } else if (valid && words[0] == BURST_REPLY) {
        valid = valid_burst_layout(words, size);
    } else if (valid && probe) {
        valid = size <= BMC_FILES_HEADER_SIZE + BMC_FILES_WIRE_SIZE + 4 &&
            !words[2] && words[3] == esp_rom_crc32_le(0, data, 12);
        for (size_t i = BMC_FILES_HEADER_SIZE / 4; valid && i < size / 4; ++i)
            valid = words[i] == 0;
    } else if (valid) {
        size_t length = words[3];
        valid = length >= 4 && length <= BMC_FILES_WIRE_SIZE &&
            size == BMC_FILES_HEADER_SIZE + ((length + 3) & ~(size_t)3) + 4 &&
            words[2] && words[4] == words[2] &&
            words[size / 4 - 1] == esp_rom_crc32_le(0, data, size - 4);
        for (size_t i = BMC_FILES_HEADER_SIZE + length; valid && i < size - 4; ++i)
            valid = data[i] == 0;
    }
    portENTER_CRITICAL_ISR(&lock);
    valid = valid && file_allowed && words[1] == file_epoch;
    bool delivered = false;
    const uint32_t *tx = NULL;
    if (valid && probe) {
        tx = burst.request ? burst_chunk(0) : pending_length ? pending_frame : NULL;
    } else if (valid && words[0] == BMC_FILES_REPLY_MAGIC) {
        delivered = accept_reply(data + BMC_FILES_HEADER_SIZE, words[3]);
    } else if (valid && words[2] == serial && serial) {
        tx = words[0] == BURST_FETCH ? burst_chunk(words[3]) : accept_burst(words, size, &delivered);
    }
    file_dma_active = tx;
    *next = (const uint8_t *)tx;
    portEXIT_CRITICAL_ISR(&lock);
    if (delivered && changed) {
        BaseType_t wake = pdFALSE;
        xSemaphoreGiveFromISR(changed, &wake);
        if (wake) portYIELD_FROM_ISR();
    }
    return true;
}

static bool begin_file(uint32_t link)
{
    if (busy || !file_allowed || !changed) return false;
    /* Link events drop state_lock before cancellation. Revalidate while
     * holding the file lock so invalidation cannot miss this publication. */
    if (link && !bmc_link_session_valid(link)) return false;
    owner_link = link;
    busy = true;
    completed = cancelled = false;
    if (!++serial) ++serial;
    memset(&burst, 0, sizeof(burst));
    return true;
}

static esp_err_t wait_file(uint8_t **leased_reply, size_t *size, int64_t deadline);

esp_err_t bmc_files_link_acquire(uint32_t link, const uint8_t *data, size_t length, uint8_t **reply, size_t *size)
{
    if (!data || !reply || !size || !length || length > BMC_FILES_SIZE)
        return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&lock);
    if (!begin_file(link)) { portEXIT_CRITICAL(&lock); return ESP_ERR_INVALID_STATE; }
    /* Cancellation can leave the previous frame on the DMA shifter until the next CS. */
    pending_frame = spare_frame();
    /* A control transaction may clock the entire DMA buffer after a short file request. */
    memset(pending_frame, 0, FILE_DMA_SIZE);
    pending_frame[0] = BMC_FILES_PROBE_MAGIC;
    pending_frame[1] = file_epoch;
    pending_frame[2] = serial;
    pending_frame[3] = length + 4;
    pending_frame[4] = serial;
    pending = (uint8_t *)pending_frame + BMC_FILES_HEADER_SIZE;
    memcpy(pending + 4, data, length);
    pending_length = length + 4;
    size_t crc_offset = BMC_FILES_HEADER_SIZE + ((pending_length + 3) & ~(size_t)3);
    pending_frame[crc_offset / 4] = esp_rom_crc32_le(0, (const uint8_t *)pending_frame, crc_offset);
    portEXIT_CRITICAL(&lock);
    return wait_file(reply, size, esp_timer_get_time() + 10000000);
}

static bool valid_cpu_buffer(const uint8_t *data, size_t length)
{
    uintptr_t start = (uintptr_t)data;
    if (!length || start > UINTPTR_MAX - (length - 1)) return false;
    const void *last = (const void *)(start + length - 1);
    /* The C3 RTC heap is CPU-accessible during flash operations. Only file_frames go to GDMA. */
    return esp_ptr_internal(data) && esp_ptr_byte_accessible(data) &&
        esp_ptr_internal(last) && esp_ptr_byte_accessible(last);
}

esp_err_t bmc_files_link_burst(uint32_t link, const uint8_t *request, size_t length, uint8_t *reply, size_t *capacity)
{
    if (!request || !reply || !capacity || !*capacity || !length || length > BMC_FILES_BURST_SIZE)
        return ESP_ERR_INVALID_ARG;
    size_t limit = *capacity < BMC_FILES_BURST_SIZE ? *capacity : BMC_FILES_BURST_SIZE;
#if !CONFIG_BMC_FAST_SPI_SLAVE
    if (length > FILE_DMA_SIZE - 24 || limit > FILE_DMA_SIZE - 24) return ESP_ERR_INVALID_SIZE;
#endif
    uintptr_t src = (uintptr_t)request, dst = (uintptr_t)reply;
    if (!valid_cpu_buffer(request, length) || !valid_cpu_buffer(reply, limit) ||
        (src <= dst ? dst - src < length : src - dst < limit)) return ESP_ERR_INVALID_ARG;
    int64_t deadline = esp_timer_get_time() + 10000000;
    portENTER_CRITICAL(&lock);
    if (!begin_file(link)) { portEXIT_CRITICAL(&lock); return ESP_ERR_INVALID_STATE; }
    burst.length = length;
    uint32_t epoch = file_epoch, id = serial;
    portEXIT_CRITICAL(&lock);

    /* No frame is visible to a probe until every retry can reuse its signed header and payload. */
    uint32_t checksums[BURST_CHUNKS];
    size_t pieces = 0;
    for (size_t offset = 0; offset < length; offset += BMC_FILES_BURST_CHUNK)
        checksums[pieces++] = burst_piece_crc(BURST_REQUEST, epoch, id, request, length, offset);

    portENTER_CRITICAL(&lock);
    if (cancelled || !file_allowed || file_epoch != epoch) {
        cancelled = true;
    } else {
        memcpy(burst.crc, checksums, pieces * sizeof(checksums[0]));
        burst.epoch = epoch;
        burst.request = request;
        burst.reply = reply;
        burst.capacity = limit;
        burst_chunk(0);
    }
    portEXIT_CRITICAL(&lock);
    return wait_file(NULL, capacity, deadline);
}

static bool check_burst_reply(uint32_t epoch, uint32_t id)
{
    for (size_t offset = 0; offset < burst.total; offset += BMC_FILES_BURST_CHUNK) {
        uint32_t crc = burst_piece_crc(BURST_REPLY, epoch, id, burst.reply, burst.total, offset);
        if (crc != burst.reply_crc[offset / BMC_FILES_BURST_CHUNK]) return false;
    }
    return true;
}

static esp_err_t wait_file(uint8_t **leased_reply, size_t *size, int64_t deadline)
{
    esp_err_t result;
    for (;;) {
        portENTER_CRITICAL(&lock);
        if (burst.request && completed && !cancelled) {
            /* completed freezes the reply until the caller verifies it, including across repeat CS. */
            uint32_t epoch = burst.epoch, id = serial;
            portEXIT_CRITICAL(&lock);
            bool valid = check_burst_reply(epoch, id);
            portENTER_CRITICAL(&lock);
            if (!file_allowed || file_epoch != epoch) cancelled = true;
            if (!cancelled && (!valid || esp_timer_get_time() >= deadline)) {
                completed = false;
                burst.received = burst.total = burst.acknowledged = 0;
                response_length = 0;
                if (esp_timer_get_time() < deadline) burst_chunk(0);
            }
        }
        if (cancelled || completed || esp_timer_get_time() >= deadline) {
            result = cancelled ? ESP_ERR_INVALID_STATE : !completed ? ESP_ERR_TIMEOUT : ESP_OK;
            if (result == ESP_OK) {
                if (leased_reply) *leased_reply = file_response;
                *size = response_length;
            }
            pending_length = 0;
            burst.request = NULL;
            burst.reply = NULL;
            if (!leased_reply || result != ESP_OK) busy = false;
            portEXIT_CRITICAL(&lock);
            return result;
        }
        portEXIT_CRITICAL(&lock);
        int64_t remaining = deadline - esp_timer_get_time();
        if (remaining > 0) xSemaphoreTake(changed, pdMS_TO_TICKS((remaining + 999) / 1000) + 1);
    }
}

void bmc_files_release(void)
{
    portENTER_CRITICAL(&lock);
    if (!burst.length) busy = false;
    portEXIT_CRITICAL(&lock);
}

esp_err_t bmc_files_link_call(uint32_t link, const uint8_t *data, size_t length, uint8_t *reply, size_t *capacity)
{
    if (!reply || !capacity) return ESP_ERR_INVALID_ARG;
    uint8_t *view;
    size_t size;
    esp_err_t err = bmc_files_link_acquire(link, data, length, &view, &size);
    if (err != ESP_OK) return err;
    if (size > *capacity) err = ESP_ERR_INVALID_SIZE;
    else { memcpy(reply, view, size); *capacity = size; }
    bmc_files_release();
    return err;
}

esp_err_t bmc_files_call(const uint8_t *data, size_t length, uint8_t *reply, size_t *capacity)
{
    return bmc_files_link_call(0, data, length, reply, capacity);
}

esp_err_t bmc_files_burst(const uint8_t *request, size_t length, uint8_t *reply, size_t *capacity)
{
    return bmc_files_link_burst(0, request, length, reply, capacity);
}

esp_err_t bmc_files_acquire(const uint8_t *data, size_t length, uint8_t **reply, size_t *size)
{
    return bmc_files_link_acquire(0, data, length, reply, size);
}
