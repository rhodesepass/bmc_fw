#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

typedef int esp_err_t;
#define portENTER_CRITICAL(...) ((void)0)
#define portEXIT_CRITICAL(...) ((void)0)
#define BMC_FILES_SIZE 1948
#define PAYLOAD_MAX 244
#define ESP_ERR_INVALID_STATE 259
#define ESP_ERR_INVALID_RESPONSE 264
#define ESP_FAIL -1
#define ESP_OK 0
#define BLE_HS_CONN_HANDLE_NONE -1
#define HIDDEN 0
#define ble_sec_on_disconnect() ((void)0)
#define cast_disconnected_locked(...) ((void)0)
#define app_ota_pending() false
#define xSemaphoreTake(...) ((void)0)
#define xSemaphoreGive(...) ((void)0)
#define uart_write_bytes(u,b,n) ((void)b, uart_bytes += n, (int)n)
#define ble_debug_connection_id() (connection < 0 ? 0 : connection_serial)
#define callbacks ((struct ops){uart_input})
struct ops { esp_err_t (*uart_write)(uint32_t, const uint8_t *, size_t); };
static bool adv_synced, command_busy, auth_notify, log_notify, uart_notify, hid_suspended;
static bool hid_notify[2], sleep_preparing;
static uint32_t connection_serial = 1;
static int connection = 1, control_sealed_len, mtu, uart_bytes, file_calls, releases, dropped;
static struct { int phase; } cast;

static esp_err_t bmc_files_acquire(uint8_t *req, size_t len, uint8_t **out, size_t *size)
{
    static uint8_t data[32];
    assert(len == 35);
    ++file_calls;
    memcpy(data, req, 12);
    *out = data;
    *size = 32;
    return ESP_OK;
}
static void bmc_files_release(void) { ++releases; }

static int frees;
#define free(ptr) (frees += ((ptr) != NULL), free(ptr))
#include "jobs.h"

int main(void)
{
    for (unsigned disconnect = 0; disconnect <= 1; ++disconnect) {
        file_session = calloc(1, sizeof(*file_session));
        file_session->state = FILE_WORKING;
        file_session->total = 35;
        file_worker_busy = true;
        debug_job_t file = {.file = file_session, .connection_id = connection_serial};
        debug_job_t uart = {.len = 3, .connection_id = connection_serial};
        if (disconnect) {
            reset_state();
            ++connection_serial;
            connection = 1; /* reused handle */
        }
        consume(file);
        consume(uart);
        assert(!file_worker_busy && releases == 1 && file_calls == 1);
        assert(uart_bytes == 3 && dropped == (int)disconnect);
        if (!disconnect) {
            assert(file_session->state == FILE_READY);
            reset_state();
            connection = 1;
            ++connection_serial;
        }
    }
    assert(frees == 2);
    puts("same-handle reconnect: stale file request and UART bytes discarded, queue free");
}
