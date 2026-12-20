#include "bmc_file_bench.h"
#include "bmc_files.h"
#include "esp_random.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FILE_SIZE (512u * 1024u)
#define BENCH_FRAME_SIZE (BMC_FILES_BURST_SIZE / BMC_FILES_BURST_CHUNK * BMC_FILES_BURST_CHUNK)
#define SECONDS 60u
#define SECOND_US 1000000
#define FILE_MAGIC 0x31534645u
enum { READ_FILE = 2, WRITE_FILE = 3, REMOVE_FILE = 6, CREATE_EXCL = 11 };

struct header {
    uint32_t magic;
    uint16_t version, op;
    uint32_t id, status, offset, offset_hi, count, path_length;
};
_Static_assert(sizeof(struct header) == 32, "EFS1 header");

struct run {
    uint8_t bulk[BENCH_FRAME_SIZE];
    uint8_t small[sizeof(struct header) + 40];
    char path[40];
    uint32_t seed, serial, file_errno;
};

struct timing {
    uint32_t bytes, crc, errors;
    int64_t max_gap;
    int64_t us;
};

static portMUX_TYPE bench_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t write_samples[SECONDS], read_samples[SECONDS];
static struct bench_status {
    const char *phase;
    struct timing write, read;
    char path[40];
    esp_err_t error, cleanup_error;
    uint32_t file_errno, cleanup_errno;
    bool active, cancel, cleanup_unknown;
} bench = {.phase = "idle"};

static bool cancel_requested(void)
{
    portENTER_CRITICAL(&bench_lock);
    bool cancel = bench.cancel;
    portEXIT_CRITICAL(&bench_lock);
    return cancel;
}

void bmc_file_bench_cancel(void)
{
    portENTER_CRITICAL(&bench_lock);
    if (bench.active) bench.cancel = true;
    portEXIT_CRITICAL(&bench_lock);
}

static uint32_t kbps(uint32_t bytes, int64_t us)
{
    return us > 0 ? (uint64_t)bytes * 8000 / us : 0;
}

void bmc_file_bench_status(char *output, size_t capacity)
{
    portENTER_CRITICAL(&bench_lock);
    struct bench_status state = bench;
    uint32_t min_write = write_samples[0], min_read = read_samples[0];
    for (size_t i = 1; i < SECONDS; ++i) {
        if (write_samples[i] < min_write) min_write = write_samples[i];
        if (read_samples[i] < min_read) min_read = read_samples[i];
    }
    portEXIT_CRITICAL(&bench_lock);
    snprintf(output, capacity,
             "state=%s write_bytes=%lu write_us=%lld write_kbps=%lu write_min_1s_Bps=%lu "
             "write_max_gap_us=%lld write_crc32=%08lx write_errors=%lu "
             "read_bytes=%lu read_us=%lld read_kbps=%lu read_min_1s_Bps=%lu "
             "read_max_gap_us=%lld read_crc32=%08lx read_errors=%lu "
             "error=%d errno=%lu cleanup_error=%d cleanup_errno=%lu cleanup_unknown=%u path=%s",
             state.phase, (unsigned long)state.write.bytes, (long long)state.write.us,
             (unsigned long)kbps(state.write.bytes, state.write.us), (unsigned long)min_write,
             (long long)state.write.max_gap, (unsigned long)state.write.crc, (unsigned long)state.write.errors,
             (unsigned long)state.read.bytes, (long long)state.read.us,
             (unsigned long)kbps(state.read.bytes, state.read.us), (unsigned long)min_read,
             (long long)state.read.max_gap, (unsigned long)state.read.crc, (unsigned long)state.read.errors,
             state.error, (unsigned long)state.file_errno, state.cleanup_error,
             (unsigned long)state.cleanup_errno, (unsigned)state.cleanup_unknown, state.path);
}

void bmc_file_bench_samples(bool write, char *output, size_t capacity)
{
    uint32_t copy[SECONDS];
    portENTER_CRITICAL(&bench_lock);
    memcpy(copy, write ? write_samples : read_samples, sizeof(copy));
    portEXIT_CRITICAL(&bench_lock);
    size_t used = 0;
    for (unsigned i = 0; i < SECONDS && used < capacity; ++i) {
        int n = snprintf(output + used, capacity - used, "%s%lu", i ? "," : "", (unsigned long)copy[i]);
        if (n < 0 || (size_t)n >= capacity - used) break;
        used += n;
    }
}

/* Position and overwrite generation make stale blocks detectable even across a partial final lap. */
static uint32_t sample_word(uint32_t key, uint32_t index)
{
    uint32_t value = key + index * 0x9e3779b9u;
    value = (value ^ (value >> 16)) * 0x7feb352du;
    return value ^ (value >> 15);
}

static esp_err_t request(struct run *run, unsigned op, uint32_t offset, uint32_t count,
                         uint32_t generation, struct timing *timing)
{
    const size_t path_length = strlen(run->path);
    struct header header = {
        .magic = FILE_MAGIC, .version = 1, .op = op, .id = ++run->serial,
        .offset = offset, .count = count, .path_length = path_length,
    };
    uint8_t *packet = op == WRITE_FILE ? run->bulk : run->small;
    uint8_t *reply = op == WRITE_FILE ? run->small : run->bulk;
    size_t received = op == READ_FILE ? sizeof(run->bulk) : sizeof(header);
    memcpy(packet, &header, sizeof(header));
    memcpy(packet + sizeof(header), run->path, path_length);
    size_t size = sizeof(header) + path_length;
    uint32_t key = run->seed ^ (generation * 0x85ebca6bu);
    uint32_t crc = timing ? timing->crc : 0;
    if (op == WRITE_FILE) {
        uint8_t *payload = packet + size;
        for (size_t i = 0; i < count; i += 4) {
            uint32_t word = sample_word(key, (offset + i) / 4);
            memcpy(payload + i, &word, 4);
        }
        if (timing) crc = esp_rom_crc32_le(crc, payload, count);
        size += count;
    }
    run->file_errno = 0;
    esp_err_t err = op == WRITE_FILE || op == READ_FILE ?
        bmc_files_burst(packet, size, reply, &received) :
        bmc_files_call(packet, size, reply, &received);
    if (err != ESP_OK) return err;
    if (received < sizeof(header)) return ESP_ERR_INVALID_RESPONSE;
    memcpy(&header, reply, sizeof(header));
    if (header.magic != FILE_MAGIC || header.version != 1 || header.op != op ||
        header.id != run->serial || header.path_length || header.offset_hi) return ESP_ERR_INVALID_RESPONSE;
    if ((run->file_errno = header.status)) return ESP_FAIL;
    if (header.offset != offset + count || header.count != count ||
        received != sizeof(header) + (op == READ_FILE ? count : 0))
        return ESP_ERR_INVALID_RESPONSE;
    if (op == READ_FILE) {
        const uint8_t *payload = reply + sizeof(header);
        crc = esp_rom_crc32_le(crc, payload, count);
        for (size_t i = 0; i < count; i += 4) {
            uint32_t word = sample_word(key, (offset + i) / 4);
            if (memcmp(payload + i, &word, 4)) return ESP_ERR_INVALID_CRC;
        }
    }
    if (timing) timing->crc = crc;
    return ESP_OK;
}

static esp_err_t transfer(struct run *run, bool write, bool prepare)
{
    struct timing timing = {0};
    uint32_t block = (sizeof(run->bulk) - sizeof(struct header) - (write ? strlen(run->path) : 0)) & ~3u;
    portENTER_CRITICAL(&bench_lock);
    bench.phase = prepare ? "preparing" : write ? "writing" : "reading";
    uint32_t written = bench.write.bytes;
    portEXIT_CRITICAL(&bench_lock);
    int64_t start = esp_timer_get_time(), last = start;
    while (prepare ? timing.bytes < FILE_SIZE : timing.us < (int64_t)SECONDS * SECOND_US) {
        if (cancel_requested()) return ESP_ERR_INVALID_STATE;
        uint32_t offset = timing.bytes % FILE_SIZE;
        uint32_t limit = FILE_SIZE - offset;
        uint32_t generation = prepare ? 0 : 1 + timing.bytes / FILE_SIZE;
        if (!write) {
            uint32_t split = written % FILE_SIZE;
            generation = written / FILE_SIZE;
            if (offset < split) { ++generation; limit = split - offset; }
        }
        uint32_t count = block < limit ? block : limit;
        esp_err_t err = request(run, write ? WRITE_FILE : READ_FILE, offset, count, generation,
                                prepare ? NULL : &timing);
        if (err == ESP_OK) timing.bytes += count;
        else ++timing.errors;
        if (prepare) {
            if (err != ESP_OK) return err;
            continue;
        }
        int64_t now = esp_timer_get_time();
        timing.us = now - start;
        int64_t gap = now - last;
        if (gap > timing.max_gap) timing.max_gap = gap;
        last = now;
        unsigned second = timing.us / SECOND_US;
        portENTER_CRITICAL(&bench_lock);
        if (err == ESP_OK && second < SECONDS) (write ? write_samples : read_samples)[second] += count;
        if (write) bench.write = timing;
        else bench.read = timing;
        portEXIT_CRITICAL(&bench_lock);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}

static void bench_task(void *argument)
{
    struct run *run = argument;
    bool attempted = !cancel_requested();
    esp_err_t err = attempted ? request(run, CREATE_EXCL, 0, 0, 0, NULL) : ESP_ERR_INVALID_STATE;
    bool owned = err == ESP_OK;
    // A missing create acknowledgement cannot distinguish a new sample from an existing file.
    bool uncertain = attempted && !owned && !run->file_errno;
    if (owned) err = transfer(run, true, true);
    if (err == ESP_OK) err = transfer(run, true, false);
    if (err == ESP_OK) err = transfer(run, false, false);
    uint32_t file_errno = run->file_errno;
    esp_err_t cleanup = uncertain ? ESP_ERR_INVALID_RESPONSE : ESP_OK;
    if (owned) cleanup = request(run, REMOVE_FILE, 0, 0, 0, NULL);
    portENTER_CRITICAL(&bench_lock);
    bench.error = err;
    bench.file_errno = file_errno;
    bench.cleanup_error = cleanup;
    bench.cleanup_unknown = uncertain;
    bench.cleanup_errno = owned ? run->file_errno : 0;
    bench.phase = bench.cancel ? "cancelled" : err == ESP_OK && cleanup == ESP_OK ? "done" : "failed";
    bench.active = false;
    portEXIT_CRITICAL(&bench_lock);
    free(run);
    vTaskDelete(NULL);
}

esp_err_t bmc_file_bench_start(void)
{
    portENTER_CRITICAL(&bench_lock);
    if (bench.active) {
        portEXIT_CRITICAL(&bench_lock);
        return ESP_ERR_INVALID_STATE;
    }
    bench = (struct bench_status){.phase = "starting", .active = true};
    memset(write_samples, 0, sizeof(write_samples));
    memset(read_samples, 0, sizeof(read_samples));
    portEXIT_CRITICAL(&bench_lock);
    struct run *run = calloc(1, sizeof(*run));
    if (run) {
        uint32_t nonce = esp_random();
        run->seed = nonce | 1;
        snprintf(run->path, sizeof(run->path), "/tmp/.ep-bench-%08lx-%08lx",
                 (unsigned long)nonce, (unsigned long)esp_random());
        portENTER_CRITICAL(&bench_lock);
        memcpy(bench.path, run->path, sizeof(run->path));
        portEXIT_CRITICAL(&bench_lock);
        if (xTaskCreate(bench_task, "file_bench", 3072, run, 5, NULL) == pdPASS) return ESP_OK;
        free(run);
    }
    portENTER_CRITICAL(&bench_lock);
    bench.phase = "failed";
    bench.error = ESP_ERR_NO_MEM;
    bench.active = false;
    portEXIT_CRITICAL(&bench_lock);
    return ESP_ERR_NO_MEM;
}
