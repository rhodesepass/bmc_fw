#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "ble_sec.h"

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
static int held;
#define portENTER_CRITICAL(m) do { assert(!held); held = 1; } while (0)
#define portEXIT_CRITICAL(m) do { assert(held); held = 0; } while (0)
static uint16_t mtu = 247;
static uint16_t ble_debug_mtu(void) { return mtu; }

static int64_t clock_us;
static size_t heap_free;
#define MALLOC_CAP_INTERNAL 1
#define MALLOC_CAP_8BIT 2
static int64_t esp_timer_get_time(void) { return clock_us; }
static size_t heap_caps_get_free_size(int caps) { (void)caps; return heap_free; }
#define CONFIG_BT_NIMBLE_MSYS_1_BLOCK_COUNT 16
static int available = 24;
static int os_msys_count(void) { return 24; }
static int os_msys_num_free(void) { return available; }
static uint8_t uart_history[4096];
#include "history_under_test.h"

static uint8_t ring[4096], input[128 * 1024], output[2 * sizeof(input)];
static struct history history = {.data = ring, .capacity = sizeof(ring)};
static size_t written, attempts, fail_on;

/* Emulate the notification size limit and a full controller queue. */
static esp_err_t publish(const uint8_t *data, size_t len)
{
    assert(!held && len && mtu > 3 + BLE_SEC_AEAD_OVERHEAD);
    if (!stream_has_room()) return ESP_FAIL;
    size_t maximum = mtu - 3 - BLE_SEC_AEAD_OVERHEAD;
    if (maximum > BLE_SEC_MAX_PLAINTEXT) maximum = BLE_SEC_MAX_PLAINTEXT;
    while (len) {
        if (++attempts == fail_on) return ESP_FAIL;
        size_t n = len > maximum ? maximum : len;
        assert(written + n <= sizeof(output));
        memcpy(output + written, data, n);
        written += n;
        data += n;
        len -= n;
    }
    return ESP_OK;
}

static void drain(void)
{
    for (int i = 0; i < 64 && history.cursor != history.head; ++i)
        send_history(&history, publish);
    assert(!held && history.cursor == history.head);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    for (size_t i = 0; i < sizeof(input); ++i) input[i] = (uint8_t)(i ^ (i >> 8));
    if (!strcmp(argv[1], "shrink-replay") || !strcmp(argv[1], "shrink-retry")) {
        assert(expand_uart_history());
        append(&uart_log, input, 8192);
        fail_on = 1;
        send_history(&uart_log, publish);
        assert(attempts == 1 && !written && !uart_log.cursor && !uart_log.lost);
        tune_uart_history(false, false, false);
        assert(uart_log.first == 4096 && uart_log.cursor == 0);
        if (!strcmp(argv[1], "shrink-replay")) {
            replay(&uart_log);
            assert(uart_log.lost == 4096 && uart_log.cursor == uart_log.first);
            replay(&uart_log);
        }
        for (int i = 0; i < 8; ++i) send_history(&uart_log, publish);
        assert(uart_log.lost == 4096 && written == 4096 && uart_log.cursor == uart_log.head);
        assert(!memcmp(output, input + 4096, written));
        replay(&uart_log);
        for (int i = 0; i < 8; ++i) send_history(&uart_log, publish);
        assert(uart_log.lost == 4096 && written == 8192 && uart_log.cursor == uart_log.head);
        assert(!memcmp(output + 4096, input + 4096, 4096));
    } else if (!strcmp(argv[1], "pressure")) {
        append(&history, input, 256);
        available = 16;
        send_history(&history, publish);
        assert(!history.cursor && !written);
        available = 17;
        drain();
        assert(written == 256 && !memcmp(input, output, written));
    } else if (!strcmp(argv[1], "coalesce")) {
        for (size_t i = 0; i < sizeof(input); i += 256) {
            append(&history, input + i, 256);
            send_history(&history, publish);
        }
        drain();
        assert(attempts == (sizeof(input) + 223) / 224);
        assert(written == sizeof(input) && !memcmp(input, output, written));
    } else if (!strcmp(argv[1], "grow")) {
        /* Wrap the original ring, stall for another 24 KiB and drain. */
        heap_free = 90000;
        append(&uart_log, input, 4000);
        uart_log.cursor = written = 4000;
        append(&uart_log, input + 4000, 1500);
        tune_uart_history(true, false, true);
        assert(uart_log.capacity == 32768);
        append(&uart_log, input + 5500, 24576);
        tune_uart_history(true, true, false);
        assert(uart_log.capacity == 32768);
        for (unsigned i = 0; i < 64 && uart_log.cursor < uart_log.head; ++i)
            send_history(&uart_log, publish);
        assert(!uart_log.lost && written == 30076 && !memcmp(input + 4000, output + 4000, 26076));
        clock_us += 1000000;
        tune_uart_history(true, false, false);
        assert(uart_log.data == uart_history && uart_log.capacity == 4096);
        replay(&uart_log);
        written = 0;
        for (int i = 0; i < 8; ++i) send_history(&uart_log, publish);
        assert(written == 4096 && !memcmp(input + 30076 - 4096, output, written));
    } else if (!strcmp(argv[1], "memory")) {
        append(&uart_log, input, 2000);
        tune_uart_history(true, false, true);
        assert(uart_log.data == uart_history);
        heap_free = 90000;
        tune_uart_history(true, false, true);
        assert(uart_log.data == uart_history);
        clock_us += 1000000;
        tune_uart_history(true, true, true);
        assert(uart_log.data == uart_history);
        tune_uart_history(true, false, true);
        assert(uart_log.data != uart_history);
        tune_uart_history(true, true, false);
        assert(uart_log.data == uart_history);
        tune_uart_history(true, false, true);
        assert(uart_log.data != uart_history);
        tune_uart_history(false, false, false);
        assert(uart_log.data == uart_history);
    } else if (!strcmp(argv[1], "retry")) {
        fail_on = 2;
        append(&history, input, 256);
        drain();
        assert(written == 256 && !memcmp(input, output, written));
    } else if (!strcmp(argv[1], "stalled")) {
        append(&history, input, 256);
        mtu = 23;
        send_history(&history, publish);
        assert(!attempts && !history.cursor);
        mtu = 517;
        fail_on = 1;
        send_history(&history, publish);
        assert(attempts == 1 && !history.cursor);
        drain();
        assert(written == 256 && !memcmp(input, output, written));
    } else if (!strcmp(argv[1], "budget")) {
        append(&history, input, sizeof(ring));
        send_history(&history, publish);
        assert(attempts <= 4 && written >= 256 && written == history.cursor);
        drain();
        assert(written == sizeof(ring) && !memcmp(input, output, written));
    } else if (!strcmp(argv[1], "replay")) {
        append(&history, input, sizeof(ring));
        append(&history, input + sizeof(ring), 301);
        drain();
        assert(history.lost == 301 && written == sizeof(ring));
        assert(!memcmp(output, input + 301, written));
        replay(&history);
        drain();
        assert(history.lost == 301 && written == 2 * sizeof(ring));
        assert(!memcmp(output, output + sizeof(ring), sizeof(ring)));
    } else {
        if (!strcmp(argv[1], "small_mtu")) mtu = 128;
        /* One call to send_history per full UART read, as in debug_task. */
        for (size_t i = 0; i < sizeof(input); i += 256) {
            append(&history, input + i, 256);
            send_history(&history, publish);
        }
        drain();
        assert(!history.lost && written == sizeof(input));
        assert(!memcmp(input, output, written));
    }
    return 0;
}
