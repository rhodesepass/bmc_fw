#define main epnfiles_main
#include "epnfiles.c"
#undef main
#include <assert.h>
#include <zlib.h>

typedef int esp_err_t;
typedef int portMUX_TYPE;
#define ESP_OK 0
#define ESP_FAIL (-1)
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_INVALID_RESPONSE 0x108
#define ESP_ERR_INVALID_CRC 0x109
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(p) ((void)(p))
#define portEXIT_CRITICAL(p) ((void)(p))
#define pdPASS 1

static uint32_t nonce;
static int64_t fake_us;
static void (*scheduled)(void *);
static void *argument;
static uint32_t esp_random(void) { return (uint32_t)getpid() + ++nonce; }
static int64_t esp_timer_get_time(void) { return fake_us; }
static uint32_t esp_rom_crc32_le(uint32_t crc, const uint8_t *data, size_t len)
{
    return crc32(crc, data, len);
}
static int xTaskCreate(void (*worker)(void *), const char *name, int size, void *args,
                       int priority, void *handle)
{
    (void)name; (void)size; (void)priority; (void)handle;
    assert(!scheduled);
    scheduled = worker;
    argument = args;
    return pdPASS;
}
static void vTaskDelete(void *task) { assert(!task); scheduled = NULL; }

#include "../main/bmc_file_bench.c"

enum { NORMAL, CANCEL_DURING_WRITE, DAMAGE, WRONG_ACK, COLLISION, LOST_CREATE, BAD_CREATE, CANCEL_BEFORE_CREATE };
static int test_mode;
static bool created;
static char path[40];
static uint32_t crc_written, crc_read;
static bool stall;
static size_t max_request, max_reply;
static esp_err_t file_exchange(const uint8_t *data, size_t length, uint8_t *reply, size_t *capacity)
{
    uint8_t result[FRAME];
    unsigned op = data[6];
    assert(length <= FRAME && *capacity <= FRAME);
    assert((uintptr_t)data + length <= (uintptr_t)reply || (uintptr_t)reply + *capacity <= (uintptr_t)data);
    if (op == FS_CREATE_EXCL) {
        size_t len = get32(data + 28);
        assert(len < sizeof(path));
        memcpy(path, data + HEADER, len);
        path[len] = 0;
        if (test_mode == COLLISION) {
            int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
            assert(fd >= 0 && write(fd, "keep", 4) == 4 && !close(fd));
        }
    }
    if (op == FS_WRITE) assert(get64(data + 16) + get32(data + 24) <= 512u * 1024u);
    if (op == FS_REMOVE && test_mode == NORMAL) {
        struct stat st;
        assert(!stat(path, &st) && st.st_size == 512u * 1024u);
    }
    size_t actual = execute(data, length, result);
    if (length > max_request) max_request = length;
    if (actual > max_reply) max_reply = actual;
    if (op == FS_WRITE && !strcmp(bench.phase, "writing")) {
        size_t payload = HEADER + get32(data + 28);
        crc_written = crc32(crc_written, data + payload, length - payload);
        if (stall) { fake_us += 2100000; stall = false; }
    }
    if (op == FS_READ) crc_read = crc32(crc_read, result + HEADER, actual - HEADER);
    if (op == FS_CREATE_EXCL && !get32(result + 12)) {
        struct stat st;
        assert(!stat(path, &st) && (st.st_mode & 0777) == 0600);
        created = true;
        if (test_mode == LOST_CREATE) return ESP_FAIL;
        if (test_mode == BAD_CREATE) result[8] ^= 1;
    } else if (op == FS_WRITE && test_mode == CANCEL_DURING_WRITE) {
        bmc_file_bench_cancel();
    } else if (op == FS_READ && test_mode == DAMAGE) {
        result[HEADER + 10] ^= 1;
    } else if (op == FS_WRITE && test_mode == WRONG_ACK) {
        result[8] ^= 1;
    } else if (op == FS_REMOVE) {
        assert(created && !get32(result + 12));
        created = false;
    }
    fake_us += 9980;
    assert(actual <= *capacity);
    memcpy(reply, result, actual);
    *capacity = actual;
    return ESP_OK;
}

esp_err_t bmc_files_call(const uint8_t *data, size_t length, uint8_t *reply, size_t *capacity)
{
    assert((data[6] == FS_CREATE_EXCL || data[6] == FS_REMOVE) &&
           length <= BMC_FILES_SIZE && *capacity == HEADER);
    return file_exchange(data, length, reply, capacity);
}

esp_err_t bmc_files_burst(const uint8_t *data, size_t length, uint8_t *reply, size_t *capacity)
{
    assert((data[6] == FS_WRITE && *capacity == HEADER) ||
           (data[6] == FS_READ && *capacity == BENCH_FRAME_SIZE));
    return file_exchange(data, length, reply, capacity);
}

int main(void)
{
    for (test_mode = NORMAL; test_mode <= CANCEL_BEFORE_CREATE; test_mode++) {
        stall = true;
        crc_written = crc_read = 0;
        assert(bmc_file_bench_start() == ESP_OK && scheduled);
        assert(bmc_file_bench_start() == ESP_ERR_INVALID_STATE);
        assert(!strcmp(bench.phase, "starting"));
        if (test_mode == CANCEL_BEFORE_CREATE) bmc_file_bench_cancel();
        scheduled(argument);
        assert(!scheduled && !bench.active);
        if (test_mode == LOST_CREATE || test_mode == BAD_CREATE) {
            assert(created && !strcmp(bench.phase, "failed"));
            assert(bench.error == (test_mode == LOST_CREATE ? ESP_FAIL : ESP_ERR_INVALID_RESPONSE));
            assert(bench.cleanup_unknown && bench.cleanup_error == ESP_ERR_INVALID_RESPONSE);
            char status[1024];
            bmc_file_bench_status(status, sizeof(status));
            assert(strstr(status, "cleanup_unknown=1") && strstr(status, path));
            assert(!unlink(path));
            created = false;
            puts("create acknowledgement unavailable: cleanup unconfirmed, sample identified");
            continue;
        }
        assert(!created && !bench.cleanup_error && !bench.cleanup_unknown);
        if (test_mode == CANCEL_BEFORE_CREATE) {
            assert(!strcmp(bench.phase, "cancelled"));
            continue;
        }
        if (test_mode == COLLISION) {
            assert(bench.file_errno == EEXIST && !strcmp(bench.phase, "failed"));
            char saved[4];
            int fd = open(path, O_RDONLY);
            assert(fd >= 0 && read(fd, saved, 4) == 4 && !memcmp(saved, "keep", 4));
            assert(!close(fd) && !unlink(path));
        } else {
            assert(access(path, F_OK) && errno == ENOENT);
        }
        if (test_mode == NORMAL) {
            assert(!strcmp(bench.phase, "done"));
            assert(BENCH_FRAME_SIZE == 12096 && BMC_FILES_BURST_SIZE == 12288);
            assert(max_request == BENCH_FRAME_SIZE && max_reply == BENCH_FRAME_SIZE);
            assert(bench.read.bytes > FILE_SIZE * 2 && bench.write.bytes > FILE_SIZE * 2);
            assert(bench.write.bytes % FILE_SIZE && bench.write.bytes % FILE_SIZE % (BENCH_FRAME_SIZE - HEADER));
            assert(bench.read.us >= 60000000 && bench.write.us >= 60000000);
            assert(bench.write.max_gap == 2109980 && bench.read.max_gap == 9980);
            assert(bench.write.crc == crc_written && bench.read.crc == crc_read);
            assert(!bench.write.errors && !bench.read.errors);
            assert(!write_samples[0] && !write_samples[1] && write_samples[2]);
            char status[1024];
            bmc_file_bench_status(status, sizeof(status));
            assert(strstr(status, "state=done") && strstr(status, "write_min_1s_Bps=0 "));
            for (unsigned dir = 0; dir < 2; ++dir) {
                bmc_file_bench_samples(dir, status, sizeof(status));
                char *next = status;
                uint32_t sum = 0;
                for (unsigned i = 0; i < SECONDS; ++i) {
                    sum += strtoul(next, &next, 10);
                    if (i + 1 < SECONDS) assert(*next++ == ',');
                }
                assert(!*next && sum < (dir ? bench.write.bytes : bench.read.bytes) &&
                       sum + FRAME >= (dir ? bench.write.bytes : bench.read.bytes));
            }
        } else if (test_mode == CANCEL_DURING_WRITE) {
            assert(!strcmp(bench.phase, "cancelled") && bench.write.bytes < FILE_SIZE);
        } else if (test_mode == DAMAGE) {
            assert(!strcmp(bench.phase, "failed") && bench.error == ESP_ERR_INVALID_CRC);
            assert(bench.read.errors == 1 && !bench.read.bytes);
        } else if (test_mode == WRONG_ACK) {
            assert(!strcmp(bench.phase, "failed") && bench.error == ESP_ERR_INVALID_RESPONSE);
        }
    }
}
