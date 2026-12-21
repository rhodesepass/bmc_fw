#pragma once
#include "esp_idf_stub.h"
#include <string.h>
#define ESP_FAIL (-1)
#define pdFALSE 0
#define pdPASS 1
#define DRAM_ATTR
#define portMUX_INITIALIZER_UNLOCKED 0
#define portYIELD_FROM_ISR() ((void)0)
#define NVS_READONLY 0
#define NVS_READWRITE 1
#define ESP_ERR_NVS_NOT_FOUND 11
#define ESP_ERR_NVS_REMOVE_FAILED 12
typedef int portMUX_TYPE;
typedef int BaseType_t;
typedef int nvs_handle_t;
typedef struct httpd_req httpd_req_t;
typedef void *QueueHandle_t;
static uint8_t mock_pending;
static uint8_t staged_pending;
static bool mock_present = true, staged_present;
static bool nvs_immediate, nvs_fail_commit;
static int fail_write, fail_read, fail_open;
static bool fail_remove;
static unsigned mock_slot;
static int mock_hold;
static int nvs_open(const char *s, int mode, nvs_handle_t *h)
{
    assert(!strcmp(s, "app_ota"));
    if (mode == NVS_READONLY && fail_open && !--fail_open) return ESP_ERR_TIMEOUT;
    *h = 1;
    return ESP_OK;
}
static int nvs_get_u8(nvs_handle_t h, const char *s, uint8_t *v)
{
    assert(h == 1 && !strcmp(s, "pending"));
    if (fail_read && !--fail_read) return ESP_ERR_TIMEOUT;
    if (!mock_present) return ESP_ERR_NVS_NOT_FOUND;
    *v = mock_pending;
    return ESP_OK;
}
static int mock_write(bool present, uint8_t value)
{
    if (fail_write && !--fail_write) return ESP_ERR_NO_MEM;
    staged_pending = value;
    staged_present = present;
    if (nvs_immediate) {
        mock_pending = value;
        mock_present = present;
    }
    if (fail_remove) {
        fail_remove = false;
        return ESP_ERR_NVS_REMOVE_FAILED;
    }
    return ESP_OK;
}
static int nvs_set_u8(nvs_handle_t h, const char *s, uint8_t v)
{
    assert(h == 1 && !strcmp(s, "pending"));
    return mock_write(true, v);
}
static int nvs_erase_key(nvs_handle_t h, const char *s)
{
    assert(h == 1 && !strcmp(s, "pending"));
    return mock_write(false, 0);
}
static int nvs_commit(nvs_handle_t h)
{
    assert(h == 1);
    if (nvs_fail_commit) {
        nvs_fail_commit = false;
        return ESP_ERR_INVALID_STATE;
    }
    mock_pending = staged_pending;
    mock_present = staged_present;
    return ESP_OK;
}
static void nvs_close(nvs_handle_t h) { (void)h; }
static size_t queue_size;
static uint8_t queued_slots[4][64];
static unsigned queue_head, queue_count;
static int queue_wait;
static QueueHandle_t xQueueCreate(int n, int s)
{
    assert(n == 4 && s > 0 && (size_t)s <= sizeof(queued_slots[0]));
    queue_size = s;
    queue_head = queue_count = 0;
    return (void *)1;
}
static int xQueueReceive(QueueHandle_t q, void *v, int t)
{
    (void)q;
    queue_wait = t;
    if (!queue_count) return 0;
    memcpy(v, queued_slots[queue_head], queue_size);
    queue_head = (queue_head + 1) % 4;
    --queue_count;
    return 1;
}
static int xQueueSend(QueueHandle_t q, const void *v, unsigned ticks)
{
    (void)q; (void)ticks;
    if (queue_count == 4) return 0;
    memcpy(queued_slots[(queue_head + queue_count) % 4], v, queue_size);
    ++queue_count;
    return 1;
}
static int xQueueSendFromISR(QueueHandle_t q, const void *v, BaseType_t *w)
{
    int sent = xQueueSend(q, v, 0);
    *w = sent;
    return sent;
}
int xTaskCreate(void (*fn)(void *), const char *s, unsigned n, void *arg, unsigned p, TaskHandle_t *h) { (void)fn; (void)s; (void)n; (void)arg; (void)p; (void)h; return pdPASS; }
static const char *esp_err_to_name(int e) { return e ? "ERROR" : "OK"; }

static void xQueueReset(QueueHandle_t q) { (void)q; queue_count = queue_head = 0; }
void vTaskDelay(int ticks) { (void)ticks; }

static void vQueueDelete(QueueHandle_t q) { (void)q; }

static unsigned signal_count;
static void (*wait_hook)(void);
static int64_t mock_ota_time;
#define esp_timer_get_time() (mock_ota_time)
SemaphoreHandle_t xSemaphoreCreateBinary(void) { return (void *)2; }
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return (void *)3; }
int xSemaphoreTake(SemaphoreHandle_t s, unsigned t) {
    if (s == (void *)2) {
        mock_ota_time += (int64_t)t * 1000;
        if (wait_hook) wait_hook();
    }
    return 1;
}
int xSemaphoreGive(SemaphoreHandle_t s) { (void)s;signal_count++;return 1; }
static int xSemaphoreGiveFromISR(SemaphoreHandle_t s, BaseType_t *w) { *w = 1; return xSemaphoreGive(s); }
