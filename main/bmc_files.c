#include <stdbool.h>
#include <string.h>
#include "bmc_files.h"
#include "esp_attr.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static DMA_ATTR uint32_t file_frames[2][BMC_FILES_FRAME_SIZE / 4];
static uint32_t *pending_frame = file_frames[0];
static const uint32_t *file_dma_active;
static uint8_t *pending = (uint8_t *)file_frames[0] + 96;
static uint8_t response_storage[BMC_FILES_HEADROOM + BMC_FILES_SIZE + BMC_FILES_TAILROOM];
static uint8_t *const file_response = response_storage + BMC_FILES_HEADROOM;
static size_t pending_length, response_length;
static uint32_t serial;
static bool busy, completed, cancelled;
static SemaphoreHandle_t changed;
static uint32_t file_epoch;
static bool file_allowed;

void bmc_files_epoch(uint32_t epoch)
{
    portENTER_CRITICAL(&lock);
    file_epoch = epoch;
    file_allowed = false;
    portEXIT_CRITICAL(&lock);
    bmc_files_cancel();
}

void bmc_files_allow(bool allowed)
{
    portENTER_CRITICAL(&lock);
    bool stop = file_allowed && !allowed;
    file_allowed = allowed;
    portEXIT_CRITICAL(&lock);
    if (stop) bmc_files_cancel();
}

esp_err_t bmc_files_init(void)
{
    if (!changed) changed = xSemaphoreCreateBinary();
    return changed ? ESP_OK : ESP_ERR_NO_MEM;
}

void bmc_files_cancel(void)
{
    portENTER_CRITICAL(&lock);
    pending_length = 0;
    cancelled = true;
    portEXIT_CRITICAL(&lock);
    if (changed) xSemaphoreGive(changed);
}

size_t bmc_files_poll(uint8_t *data)
{
    portENTER_CRITICAL(&lock);
    size_t length = pending_length;
    if (length) memcpy(data, pending, length);
    portEXIT_CRITICAL(&lock);
    return length;
}

static bool IRAM_ATTR accept_reply(const uint8_t *data, size_t length)
{
    if (length < 4 || length > BMC_FILES_WIRE_SIZE) return false;
    bool valid = busy && !cancelled && !memcmp(data, pending, 4);
    if (valid && !completed) {
        response_length = length - 4;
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

bool IRAM_ATTR bmc_files_spi_done(const uint8_t *data, size_t bits, const uint8_t **next)
{
    const uint32_t *words = (const uint32_t *)data;
    if (bits != BMC_FILES_FRAME_SIZE * 8 || words[0] != BMC_FILES_MAGIC) return false;
    *next = NULL;
    bool valid = words[1] == 1 && words[3] >= 1 && words[3] <= 2 &&
        words[5] <= BMC_FILES_WIRE_SIZE &&
        esp_rom_crc32_le(0, data, 2048) == words[512];
    if (valid) {
        for (unsigned i = 24; i < 96; ++i) if (data[i]) valid = false;
        for (unsigned i = 96 + words[5]; i < 2048; ++i) if (data[i]) valid = false;
        if (words[3] == 1 && (words[2] || words[5])) valid = false;
        if (words[3] == 2 && (words[5] < 4 || !words[2] ||
            memcmp(data + 96, data + 8, 4))) valid = false;
    }
    portENTER_CRITICAL_ISR(&lock);
    bool delivered = valid && file_allowed && words[4] == file_epoch && words[3] == 2 &&
        accept_reply(data + 96, words[5]);
    if (valid && file_allowed && words[4] == file_epoch && pending_length)
        *next = (const uint8_t *)pending_frame;
    file_dma_active = (const uint32_t *)*next;
    portEXIT_CRITICAL_ISR(&lock);
    if (delivered && changed) {
        BaseType_t wake = pdFALSE;
        xSemaphoreGiveFromISR(changed, &wake);
        if (wake) portYIELD_FROM_ISR();
    }
    return true;
}

esp_err_t bmc_files_acquire(const uint8_t *data, size_t length, uint8_t **reply, size_t *size)
{
    if (!data || !reply || !size || !length || length > BMC_FILES_SIZE)
        return ESP_ERR_INVALID_ARG;
    if (!changed) return ESP_ERR_INVALID_STATE;
    portENTER_CRITICAL(&lock);
    if (busy || !file_allowed) { portEXIT_CRITICAL(&lock); return ESP_ERR_INVALID_STATE; }
    busy = true;
    completed = cancelled = false;
    if (!++serial) ++serial;
    /* Cancellation can leave the previous frame on the DMA shifter until the next CS. */
    pending_frame = file_dma_active == file_frames[0] ? file_frames[1] : file_frames[0];
    memset(pending_frame, 0, BMC_FILES_FRAME_SIZE);
    pending_frame[0] = BMC_FILES_MAGIC;
    pending_frame[1] = 1;
    pending_frame[2] = serial;
    pending_frame[3] = 1;
    pending_frame[4] = file_epoch;
    pending_frame[5] = length + 4;
    pending = (uint8_t *)pending_frame + 96;
    for (unsigned i = 0; i < 4; ++i) pending[i] = serial >> (i * 8);
    memcpy(pending + 4, data, length);
    pending_length = length + 4;
    pending_frame[512] = esp_rom_crc32_le(0, (const uint8_t *)pending_frame, 2048);
    portEXIT_CRITICAL(&lock);

    int64_t deadline = esp_timer_get_time() + 10000000;
    esp_err_t result;
    for (;;) {
        portENTER_CRITICAL(&lock);
        if (cancelled || completed || esp_timer_get_time() >= deadline) {
            result = cancelled ? ESP_ERR_INVALID_STATE : !completed ? ESP_ERR_TIMEOUT : ESP_OK;
            if (result == ESP_OK) {
                *reply = file_response;
                *size = response_length;
            }
            pending_length = 0;
            if (result != ESP_OK) busy = false;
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
    busy = false;
    portEXIT_CRITICAL(&lock);
}

esp_err_t bmc_files_call(const uint8_t *data, size_t length, uint8_t *reply, size_t *capacity)
{
    if (!reply || !capacity) return ESP_ERR_INVALID_ARG;
    uint8_t *view;
    size_t size;
    esp_err_t err = bmc_files_acquire(data, length, &view, &size);
    if (err != ESP_OK) return err;
    if (size > *capacity) err = ESP_ERR_INVALID_SIZE;
    else { memcpy(reply, view, size); *capacity = size; }
    bmc_files_release();
    return err;
}
