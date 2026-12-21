#include "app_ota.h"
#include "spl_nand.h"
#include "bmc_power.h"
#include "bmc_runtime.h"
#include "bmc_ota.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_attr.h"
#include "esp_timer.h"
#ifdef ESP_PLATFORM
#include "esp_rom_crc.h"
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static DMA_ATTR app_ota_frame_t idle, idle_request, outgoing[2];
static app_ota_frame_t *assembly;
static bool reserving_assembly;
static const app_ota_frame_t *volatile published;
static const app_ota_frame_t *volatile dma_active;
typedef struct {
    uint32_t generation;
    bool local, invalid;
    uint8_t header[offsetof(app_ota_frame_t, payload)];
    uint32_t crc;
} rx_item_t;
_Static_assert(APP_OTA_PAYLOAD % sizeof(uint32_t) == 0, "word-aligned control padding");
static QueueHandle_t incoming;
static SemaphoreHandle_t status_changed;
static SemaphoreHandle_t local_operation;
static app_ota_status_t status = {.magic = APP_OTA_MAGIC};
static uint32_t assembled, total, target;
static bool pending, requested, completed_image;
/* One U8 remains readable as a Boolean by previous firmware. A legacy nonzero
 * marker has no target information, so only a full NAND repair can clear it. */
enum { PENDING_TAG = 0x80, NAND_ALL = 7 };
static uint8_t repair_mask;
static uint8_t bmc_digest[32], combined_mask, remaining_mask;

static uint8_t nand_bit(uint32_t dest)
{
    return dest >= 1 && dest <= 3 ? 1u << (dest - 1) : 0;
}
static bool transaction_finished;
static bool finishing;
static volatile bool local_mode;
static volatile bool protocol_mode;
static bool queued, ingress_busy;
static bool http_leased;
static uint32_t http_epoch;
static enum { UPLOAD_NONE, UPLOAD_BLE, UPLOAD_HTTP } upload_owner;
static const app_ota_frame_t *last_http;
static const app_ota_frame_t *last_local;
static uint32_t epoch;
static bool fast_capable;
static struct {
    const app_ota_frame_t *frames;
    app_ota_status_t before;
    uint32_t first, last, end;
    uint32_t original_crc[APP_OTA_FAST_MAX], wire_crc[APP_OTA_FAST_MAX];
    bool pending;
} fast;

static esp_err_t reserve_assembly(void)
{
    portENTER_CRITICAL(&lock);
    /* A concurrent normal boot must not free the staging area before the OTA command commits. */
    reserving_assembly = true;
    bool available = assembly != NULL;
    portEXIT_CRITICAL(&lock);
    if (available) return ESP_OK;
    app_ota_frame_t *frame = malloc(sizeof(*frame));
    portENTER_CRITICAL(&lock);
    assembly = frame;
    portEXIT_CRITICAL(&lock);
    return frame ? ESP_OK : ESP_ERR_NO_MEM;
}

static void release_unused_assembly(void)
{
    app_ota_frame_t *unused = NULL;
    portENTER_CRITICAL(&lock);
    if (!requested && !reserving_assembly && !ingress_busy && !http_leased) {
        unused = assembly;
        assembly = NULL;
    }
    portEXIT_CRITICAL(&lock);
    free(unused);
}

typedef struct {
    bool present;
    uint8_t value;
} pending_record_t;

/* local_operation protects the entire transaction, including a retry after
 * a failed restore. END can have cleared more bits in RAM than in NVS. */
static pending_record_t guard_before;
static esp_err_t guard_error;
static bool guard_clearing;

static esp_err_t read_pending(pending_record_t *record)
{
    *record = (pending_record_t){0};
    nvs_handle_t h;
    esp_err_t err = nvs_open("app_ota", NVS_READONLY, &h);
    if (err == ESP_OK) {
        err = nvs_get_u8(h, "pending", &record->value);
        nvs_close(h);
        record->present = err == ESP_OK;
    }
    return err == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : err;
}

static esp_err_t write_pending(uint8_t value, bool present)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open("app_ota", NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    if (present) {
        err = nvs_set_u8(h, "pending", value);
    } else {
        err = nvs_erase_key(h, "pending");
    }
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

static bool same_pending(pending_record_t a, pending_record_t b)
{
    return a.present == b.present && (!a.present || a.value == b.value);
}

static esp_err_t write_checked(pending_record_t record)
{
    esp_err_t err = write_pending(record.value, record.present);
    if (err != ESP_OK) return err;
    pending_record_t actual;
    err = read_pending(&actual);
    if (err != ESP_OK) return err;
    return same_pending(record, actual) ? ESP_OK : ESP_ERR_INVALID_STATE;
}

static esp_err_t restore_pending(void)
{
    pending_record_t actual;
    esp_err_t err = read_pending(&actual);
    if (err == ESP_OK && !same_pending(guard_before, actual)) err = write_checked(guard_before);
    portENTER_CRITICAL(&lock);
    guard_error = err;
    portEXIT_CRITICAL(&lock);
    return err;
}

static esp_err_t replace_pending(uint8_t value)
{
    esp_err_t err = read_pending(&guard_before);
    if (err != ESP_OK) return err;
    guard_clearing = value == 0;
    /* ESP-IDF can publish the new value in set_u8 even if set or commit
     * reports an error. Always preserve the first error for the caller. */
    err = write_checked((pending_record_t){.present = true, .value = value});
    if (err != ESP_OK) restore_pending();
    return err;
}

static esp_err_t persist_guard(uint8_t new_bit)
{
    portENTER_CRITICAL(&lock);
    uint8_t value = PENDING_TAG | repair_mask | new_bit;
    portEXIT_CRITICAL(&lock);
    esp_err_t err = replace_pending(value);
    if (err == ESP_OK) {
        portENTER_CRITICAL(&lock);
        pending = true;
        repair_mask |= new_bit;
        portEXIT_CRITICAL(&lock);
    }
    return err;
}

void app_ota_spi_reset(void)
{
    portENTER_CRITICAL(&lock);
    ++epoch;
    if (incoming) xQueueReset(incoming);
    protocol_mode = false;
    upload_owner = UPLOAD_NONE;
    last_http = NULL;
    last_local = NULL;
    fast_capable = false;
    memset(&fast, 0, sizeof(fast));
    dma_active = NULL;
    published = requested ? &idle_request : &idle;
    portEXIT_CRITICAL(&lock);
}

void app_ota_normal_boot(void)
{
    portENTER_CRITICAL(&lock);
    requested = false;
    local_mode = false;
    finishing = false;
    queued = false;
    assembled = 0;
    status = (app_ota_status_t){.magic = APP_OTA_MAGIC};
    portEXIT_CRITICAL(&lock);
    app_ota_spi_reset();
    release_unused_assembly();
}

static const app_ota_frame_t *IRAM_ATTR fast_frame(uint32_t seq)
{
    if (!fast.frames || seq < fast.first || seq > fast.last) return &idle_request;
    const app_ota_frame_t *src = &fast.frames[seq - fast.first];
    uint32_t crc = fast.wire_crc[seq - fast.first];
    if (dma_active && dma_active->op == APP_OTA_FAST_DATA && dma_active->seq == seq &&
        dma_active->session == src->session && dma_active->crc == crc) return dma_active;
    app_ota_frame_t *dst = dma_active == &outgoing[0] ? &outgoing[1] : &outgoing[0];
    memcpy(dst, src, sizeof(*dst));
    dst->op = APP_OTA_FAST_DATA;
    dst->arg = fast.first;
    dst->status = fast.last;
    dst->crc = crc;
    return dst;
}

static const uint8_t *IRAM_ATTR fast_control(const app_ota_fast_control_t *cmd, size_t bits)
{
    bool short_frame = bits == sizeof(*cmd) * 8;
    bool valid = short_frame || (cmd->magic == APP_OTA_FAST_FETCH && bits == APP_OTA_SIZE * 8) ||
                 (cmd->magic == APP_OTA_FAST_POLL && bits == APP_OTA_SIZE * 8);
    if (valid) {
#ifdef ESP_PLATFORM
        valid = esp_rom_crc32_le(0, (const uint8_t *)cmd, offsetof(app_ota_fast_control_t, crc)) == cmd->crc;
#else
        valid = app_ota_crc(cmd, offsetof(app_ota_fast_control_t, crc)) == cmd->crc;
#endif
    }
    BaseType_t wake = pdFALSE;
    bool notify = false;
    portENTER_CRITICAL_ISR(&lock);
    const app_ota_frame_t *next = &idle_request;
    if (valid && protocol_mode && requested && fast_capable && cmd->session == status.session) {
        if (cmd->magic == APP_OTA_FAST_POLL && !cmd->seq && !cmd->offset && !cmd->durable) {
            next = fast.pending ? fast_frame(fast.first) : published;
        } else if (fast.pending && cmd->magic == APP_OTA_FAST_FETCH && !cmd->durable &&
                   fast.frames && cmd->seq >= fast.first && cmd->seq <= fast.last &&
                   fast.frames[cmd->seq - fast.first].offset == cmd->offset) {
            next = fast_frame(cmd->seq);
        } else if (fast.pending && cmd->magic == APP_OTA_FAST_ACK && cmd->seq == fast.last &&
                   cmd->offset == fast.end && cmd->durable >= status.durable &&
                   cmd->durable <= cmd->offset && (target != 5 || !cmd->durable)) {
            status.acknowledged_seq = cmd->seq;
            status.consumed = cmd->offset;
            status.durable = cmd->durable;
            status.state = 3;
            notify = true;
        } else if (fast.pending && cmd->magic == APP_OTA_FAST_NACK &&
                   cmd->seq >= fast.first && cmd->seq <= fast.last && cmd->durable) {
            status.error = cmd->durable;
            status.state = 5;
            notify = true;
        }
        if (notify) {
            fast.pending = false;
            fast.frames = NULL;
        }
    }
    dma_active = next;
    portEXIT_CRITICAL_ISR(&lock);
    if (notify) {
        xSemaphoreGiveFromISR(status_changed, &wake);
        if (wake) portYIELD_FROM_ISR();
    }
    return (const uint8_t *)next;
}

const uint8_t *IRAM_ATTR app_ota_spi_done(const uint8_t *rx, size_t bits)
{
    if (!incoming) return NULL;
    if (local_mode) return NULL;
    /* BootROM reset must get back to NAND emulation after an APP-side reboot. */
    if (bits == 8) {
        protocol_mode = false;
        return NULL;
    }
    if (bits >= sizeof(app_ota_fast_control_t) * 8) {
        const app_ota_fast_control_t *cmd = (const app_ota_fast_control_t *)rx;
        if (cmd->magic == APP_OTA_FAST_POLL || cmd->magic == APP_OTA_FAST_FETCH ||
            cmd->magic == APP_OTA_FAST_ACK || cmd->magic == APP_OTA_FAST_NACK)
            return fast_control(cmd, bits);
    }
    if (bits == APP_OTA_SIZE * 8 && *(const uint32_t *)rx == APP_OTA_MAGIC) {
        BaseType_t wake = pdFALSE;
        const app_ota_frame_t *frame = (const app_ota_frame_t *)rx;
        rx_item_t item = {.generation = epoch, .crc = frame->crc,
                          .invalid = frame->length || frame->op < 1 || frame->op > 4};
        memcpy(item.header, rx, sizeof(item.header));
        /* The DMA buffer is rearmed after this ISR; only verified zero padding can be omitted. */
        for (size_t i = 0; !item.invalid && i < APP_OTA_PAYLOAD; i += sizeof(uint32_t)) {
            uint32_t word;
            memcpy(&word, frame->payload + i, sizeof(word));
            item.invalid = word != 0;
        }
        xQueueSendFromISR(incoming, &item, &wake);
        if (wake) portYIELD_FROM_ISR();
    }
    /* Only the task's fully validated HELLO changes the protocol mode. */
    if (!protocol_mode) return NULL;
    dma_active = fast.pending ? fast_frame(fast.first) : published;
    return (const uint8_t *)dma_active;
}

static void receive(const app_ota_frame_t *f, uint32_t generation)
{
    if (!app_ota_valid(f) || f->length || f->op < 1 || f->op > 4) return;
    portENTER_CRITICAL(&lock);
    if (generation != epoch || local_mode || finishing) { portEXIT_CRITICAL(&lock); return; }
    if (f->op == 1 && !f->session && !f->seq && !f->status &&
        (!f->offset || (f->arg == 2 && f->offset == APP_OTA_FAST_CAP)) &&
        (f->arg == 1 || f->arg == 2) &&
        (!requested || f->arg == 2 || status.stage == 0)) {
        protocol_mode = true;
        status.stage = f->arg == 2 ? 2 : 0;
        if (f->offset == APP_OTA_FAST_CAP) fast_capable = true;
    } else if (requested && protocol_mode && !queued && f->op == 4 && f->status &&
               f->session == status.session && f->seq == status.acknowledged_seq) {
        status.error = f->status;
        status.state = 5;
        assembled = 0;
        published = &idle_request;
    } else if (requested && protocol_mode && queued && f->session == published->session &&
               f->seq == published->seq && (f->op == 3 || f->op == 4)) {
        const app_ota_frame_t *q = published;
        uint32_t consumed = q->offset + (q->op == 11 ? q->length : 0);
        if (f->op == 4 || f->status) {
            status.error = f->status ? f->status : 1;
            status.state = 5;
            queued = false;
            published = requested ? &idle_request : &idle;
        } else if (f->offset == consumed && f->arg >= status.durable && f->arg <= consumed &&
                   (q->op != 12 || target == 5 || f->arg == total)) {
            status.session = f->session;
            status.acknowledged_seq = f->seq;
            status.consumed = consumed;
            status.durable = f->arg;
            status.state = q->op == 12 ? 4 : 3;
            if (q->op == 12 && nand_bit(target)) {
                /* Keep the conservative on-flash mask until the next BEGIN or finish. */
                repair_mask &= ~nand_bit(target);
                remaining_mask &= ~nand_bit(target);
                completed_image = true;
            }
            queued = false;
            published = requested ? &idle_request : &idle;
        }
    }
    portEXIT_CRITICAL(&lock);
}
static void receive_local(const rx_item_t *item, app_ota_frame_t *f)
{
    xSemaphoreTake(local_operation, portMAX_DELAY);
    portENTER_CRITICAL(&lock);
    bool current = item->generation == epoch && local_mode && requested && queued &&
                   last_local && last_local->crc == item->crc &&
                   !memcmp(last_local, item->header, sizeof(item->header));
    /* A failed preparation can race a queued local frame. Do not touch
     * flash or discard the staged descriptor until the guard is known. */
    if (current && guard_error != ESP_OK) {
        queued = false;
        status.state = 5;
        status.error = (uint32_t)guard_error;
        current = false;
    }
    /* Reset can release the outgoing slot while flash operations are still running. */
    if (current) *f = *last_local;
    portEXIT_CRITICAL(&lock);
    if (current) {
        esp_err_t err;
        if (f->op == 10) {
            uint32_t size;
            memcpy(&size, f->payload, sizeof(size));
            err = bmc_ota_stage_begin(size, f->payload + 8);
        } else if (f->op == 11) err = bmc_ota_stage_write(f->payload, f->length);
        else err = bmc_ota_stage_end();
        if (err != ESP_OK) bmc_ota_stage_abort();
        portENTER_CRITICAL(&lock);
        if (item->generation == epoch) {
            queued = false;
            if (err == ESP_OK) {
                status.acknowledged_seq = f->seq;
                status.consumed = f->offset + (f->op == 11 ? f->length : 0);
                status.state = f->op == 12 ? 4 : 3;
                status.durable = f->op == 12 ? total : 0;
                if (f->op == 12) completed_image = true;
            } else {
                status.state = 5;
                status.error = (uint32_t)err;
            }
        }
        portEXIT_CRITICAL(&lock);
    }
    xSemaphoreGive(local_operation);
}

static void receive_one(void)
{
    rx_item_t item;
    if (xQueueReceive(incoming, &item, portMAX_DELAY) == pdTRUE) {
        app_ota_frame_t frame;
        if (item.local) receive_local(&item, &frame);
        else if (!item.invalid) {
            memcpy(&frame, item.header, sizeof(item.header));
            memset(frame.payload, 0, sizeof(frame.payload));
            frame.crc = item.crc;
            receive(&frame, item.generation);
        }
        xSemaphoreGive(status_changed);
    }
}

static void worker(void *arg)
{
    (void)arg;
    for (;;) receive_one();
}

void app_ota_wait_status(uint32_t timeout_ms)
{
    if (status_changed) xSemaphoreTake(status_changed, pdMS_TO_TICKS(timeout_ms) + 1);
}

esp_err_t app_ota_init(void)
{
    if (incoming) return ESP_ERR_INVALID_STATE;
    esp_err_t core_err = bmc_ota_init();
    if (core_err != ESP_OK) return core_err;
    if (!local_operation) local_operation = xSemaphoreCreateMutex();
    if (!local_operation) return ESP_ERR_NO_MEM;
    pending_record_t marker;
    esp_err_t err = read_pending(&marker);
    if (err != ESP_OK) return err;
    pending = marker.present && marker.value != 0;
    repair_mask = !pending ? 0 : (marker.value & ~NAND_ALL) == PENDING_TAG ? marker.value & NAND_ALL : NAND_ALL;
    app_ota_seal(&idle);
    idle_request.arg = 1;
    app_ota_seal(&idle_request);
    published = requested ? &idle_request : &idle;
    if (!status_changed) status_changed = xSemaphoreCreateBinary();
    if (!status_changed) return ESP_ERR_NO_MEM;
    incoming = xQueueCreate(4, sizeof(rx_item_t));
    if (!incoming) return ESP_ERR_NO_MEM;
    if (xTaskCreate(worker, "app_ota", 6144, NULL, 6, NULL) != pdPASS) {
        vQueueDelete(incoming);
        incoming = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
bool app_ota_pending(void)
{
    portENTER_CRITICAL(&lock);
    bool blocked = pending || guard_error != ESP_OK;
    portEXIT_CRITICAL(&lock);
    return blocked;
}
bool app_ota_guard_uncertain(void)
{
    portENTER_CRITICAL(&lock);
    bool uncertain = guard_error != ESP_OK;
    portEXIT_CRITICAL(&lock);
    return uncertain;
}
void app_ota_get_status(app_ota_status_t *out)
{
    portENTER_CRITICAL(&lock);
    *out = status;
    if (assembled && !queued) out->state = 1;
    portEXIT_CRITICAL(&lock);
}
static esp_err_t publish_assembly(const app_ota_status_t *snapshot, uint32_t generation,
                                  uint32_t image_total, uint32_t image_target, bool http)
{
    bool valid = app_ota_upload_valid(assembly, snapshot, image_total, image_target);
    uint32_t dest = 0;
    if (valid && assembly->op == 10) memcpy(&dest, assembly->payload + 4, sizeof(dest));
    uint8_t bit = nand_bit(dest);
    /* Serialize the NVS update with mode changes. Never publish a NAND BEGIN
     * until recovery for this specific partition survives a power loss. */
    if (bit) xSemaphoreTake(local_operation, portMAX_DELAY);
    portENTER_CRITICAL(&lock);
    esp_err_t err = ESP_OK;
    if (guard_error != ESP_OK) {
        err = ESP_ERR_INVALID_STATE;
    } else if (dest && combined_mask && !(bit & remaining_mask)) {
        err = ESP_ERR_INVALID_ARG;
    } else if (bit && generation == epoch && requested && !finishing && !queued) {
        portEXIT_CRITICAL(&lock);
        err = persist_guard(bit);
        portENTER_CRITICAL(&lock);
    }
    if (!requested || finishing || queued || generation != epoch || status.stage != snapshot->stage)
        err = ESP_ERR_INVALID_STATE;
    else if (local_mode && last_local && assembly->session == last_local->session && assembly->seq == last_local->seq) {
        err = memcmp(assembly, last_local, sizeof(*assembly)) ? ESP_ERR_INVALID_ARG : ESP_OK;
        assembled = 0;
        ingress_busy = false;
        portEXIT_CRITICAL(&lock);
        return err;
    } else if (!valid)
        err = ESP_ERR_INVALID_ARG;
    if (err == ESP_OK) {
        app_ota_frame_t *dst = dma_active == &outgoing[0] ? &outgoing[1] : &outgoing[0];
        memcpy(dst, assembly, sizeof(*dst));
        if (dst->op == 10) {
            memset(&fast, 0, sizeof(fast));
            memcpy(&total, dst->payload, 4); memcpy(&target, dst->payload + 4, 4);
            if (target == APP_OTA_TARGET_BMC) memcpy(bmc_digest, dst->payload + 8, sizeof(bmc_digest));
            status.session = dst->session;
            status.acknowledged_seq = status.consumed = status.durable = status.error = 0;
        }
        status.state = 2;
        queued = true;
        if (local_mode) {
            rx_item_t local_item = {.generation = generation, .local = true, .crc = dst->crc};
            memcpy(local_item.header, dst, sizeof(local_item.header));
            if (xQueueSend(incoming, &local_item, 0) != pdTRUE) {
                queued = false;
                status.state = 5;
                status.error = ESP_ERR_NO_MEM;
                err = ESP_ERR_NO_MEM;
            } else last_local = dst;
        } else published = dst;
        if (http) { upload_owner = UPLOAD_HTTP; last_http = dst; }
    }
    assembled = 0;
    ingress_busy = false;
    portEXIT_CRITICAL(&lock);
    if (bit) xSemaphoreGive(local_operation);
    release_unused_assembly();
    return err;
}

esp_err_t app_ota_upload(const uint8_t *data, size_t len)
{
    uint32_t offset;
    if (!data || len <= 4 || len > 244) return ESP_ERR_INVALID_SIZE;
    memcpy(&offset, data, 4);
    portENTER_CRITICAL(&lock);
    if (!requested || finishing || guard_error != ESP_OK || !status.stage || queued || status.state == 5 ||
        http_leased || ingress_busy || upload_owner == UPLOAD_HTTP) {
        portEXIT_CRITICAL(&lock); return ESP_ERR_INVALID_STATE;
    }
    if (offset == 0) assembled = 0;
    if (offset != assembled || len - 4 > APP_OTA_SIZE - assembled) {
        portEXIT_CRITICAL(&lock); return ESP_ERR_INVALID_ARG;
    }
    upload_owner = UPLOAD_BLE;
    memcpy((uint8_t *)assembly + assembled, data + 4, len - 4);
    assembled += len - 4;
    if (assembled != APP_OTA_SIZE) { portEXIT_CRITICAL(&lock); return ESP_OK; }
    ingress_busy = true;
    app_ota_status_t snapshot = status;
    uint32_t generation = epoch, image_total = total, image_target = target;
    portEXIT_CRITICAL(&lock);
    return publish_assembly(&snapshot, generation, image_total, image_target, false);
}

esp_err_t app_ota_http_acquire(app_ota_frame_t **frame)
{
    if (!frame) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&lock);
    if (http_leased || ingress_busy || assembled || upload_owner == UPLOAD_BLE ||
        !requested || finishing || guard_error != ESP_OK || !status.stage || status.state == 5) {
        portEXIT_CRITICAL(&lock);
        return ESP_ERR_INVALID_STATE;
    }
    /* A reset invalidates this lease's epoch; the reader still owns its bytes
     * until the HTTP handler exits, including an aborted or truncated recv. */
    http_leased = true;
    http_epoch = epoch;
    *frame = assembly;
    portEXIT_CRITICAL(&lock);
    return ESP_OK;
}

void app_ota_http_release(void)
{
    portENTER_CRITICAL(&lock);
    http_leased = false;
    portEXIT_CRITICAL(&lock);
    release_unused_assembly();
}

static bool fast_ready(void)
{
    return fast_capable && requested && !local_mode && !finishing && guard_error == ESP_OK && status.stage == 2 &&
           (target == 1 || target == 2 || target == 3 || target == 5);
}

bool app_ota_fast_available(void)
{
    portENTER_CRITICAL(&lock);
    bool available = fast_ready();
    portEXIT_CRITICAL(&lock);
    return available;
}

esp_err_t app_ota_fast_submit(const app_ota_frame_t *frames, size_t count, app_ota_status_t *result)
{
    if (!frames || !count || count > APP_OTA_FAST_MAX || !result) return ESP_ERR_INVALID_ARG;
    uint32_t first = frames->seq, last = first + count - 1;
    if (!first || last < first) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&lock);
    if (!http_leased || http_epoch != epoch || !fast_ready() || queued || fast.frames ||
        ingress_busy || assembled || upload_owner == UPLOAD_BLE || status.state == 5) {
        portEXIT_CRITICAL(&lock);
        return ESP_ERR_INVALID_STATE;
    }
    bool replay = fast.first == first && fast.before.session == frames->session;
    app_ota_status_t before = replay ? fast.before : status;
    uint32_t generation = epoch, image_total = total, image_target = target;
    portEXIT_CRITICAL(&lock);

    app_ota_status_t cursor = before;
    uint32_t wire_crc[APP_OTA_FAST_MAX];
    for (size_t i = 0; i < count; ++i) {
        const app_ota_frame_t *f = &frames[i];
        if (f->op != 11 || !app_ota_upload_valid(f, &cursor, image_total, image_target))
            return ESP_ERR_INVALID_ARG;
        wire_crc[i] = app_ota_fast_frame_crc(f, first, last);
        cursor.acknowledged_seq = f->seq;
        cursor.consumed += f->length;
    }
    portENTER_CRITICAL(&lock);
    if (generation != epoch || !fast_ready() || status.error || queued ||
        (fast.pending && !replay) || status.session != before.session) {
        portEXIT_CRITICAL(&lock);
        return ESP_ERR_INVALID_STATE;
    }
    if (replay) {
        if (last != fast.last || cursor.consumed != fast.end) {
            portEXIT_CRITICAL(&lock);
            return ESP_ERR_INVALID_ARG;
        }
        for (size_t i = 0; i < count; ++i) {
            if (frames[i].crc != fast.original_crc[i]) {
                portEXIT_CRITICAL(&lock);
                return ESP_ERR_INVALID_ARG;
            }
        }
        if (!fast.pending) {
            *result = status;
            bool current = status.state == 3 && status.acknowledged_seq == last;
            portEXIT_CRITICAL(&lock);
            return current ? ESP_OK : ESP_ERR_INVALID_STATE;
        }
    } else if (status.state != 3 || status.acknowledged_seq != before.acknowledged_seq ||
               status.consumed != before.consumed) {
        portEXIT_CRITICAL(&lock);
        return ESP_ERR_INVALID_STATE;
    }
    fast.before = before;
    fast.first = first;
    fast.last = last;
    fast.end = cursor.consumed;
    for (size_t i = 0; i < count; ++i) {
        fast.original_crc[i] = frames[i].crc;
        fast.wire_crc[i] = wire_crc[i];
    }
    fast.frames = frames;
    fast.pending = true;
    upload_owner = UPLOAD_HTTP;
    last_http = NULL;
    status.state = 2;
    portEXIT_CRITICAL(&lock);

    int64_t deadline = esp_timer_get_time() + 30000000;
    esp_err_t err;
    for (;;) {
        portENTER_CRITICAL(&lock);
        *result = status;
        if (epoch != generation) err = ESP_ERR_INVALID_STATE;
        else if (status.error) err = ESP_FAIL;
        else if (!fast.pending) err = ESP_OK;
        else if (esp_timer_get_time() >= deadline) err = ESP_ERR_TIMEOUT;
        else {
            portEXIT_CRITICAL(&lock);
            app_ota_wait_status(100);
            continue;
        }
        /* A timed-out ACK can arrive after HTTP has released its input. Keep
         * the sequence and checksums for reconciliation, never the caller's pointer. */
        if (epoch == generation) fast.frames = NULL;
        portEXIT_CRITICAL(&lock);
        return err;
    }
}

esp_err_t app_ota_submit_frame(const uint8_t *data, size_t len)
{
    uint32_t session_id, sequence;
    if (!data || len != APP_OTA_SIZE) return ESP_ERR_INVALID_SIZE;
    memcpy(&session_id, data + 8, 4); memcpy(&sequence, data + 12, 4);
    portENTER_CRITICAL(&lock);
    bool borrowed = data == (const uint8_t *)assembly;
    if (!requested || finishing || guard_error != ESP_OK || !status.stage || status.state == 5 || ingress_busy || fast.pending ||
        upload_owner == UPLOAD_BLE || assembled || borrowed != http_leased ||
        (borrowed && http_epoch != epoch)) {
        portEXIT_CRITICAL(&lock); return ESP_ERR_INVALID_STATE;
    }
    /* Keep the last published DMA frame for retries after a lost HTTP response. */
    if (last_http && session_id == last_http->session && sequence == last_http->seq) {
        bool same = memcmp(last_http, data, len) == 0;
        portEXIT_CRITICAL(&lock);
        return same ? ESP_OK : ESP_ERR_INVALID_ARG;
    }
    if (queued) { portEXIT_CRITICAL(&lock); return ESP_ERR_INVALID_STATE; }
    ingress_busy = true;
    if (!borrowed) memcpy(assembly, data, len);
    app_ota_status_t snapshot = status;
    uint32_t generation = epoch, image_total = total, image_target = target;
    portEXIT_CRITICAL(&lock);
    return publish_assembly(&snapshot, generation, image_total, image_target, true);
}

/* The staged descriptor belongs to the last successfully verified BMC END.
 * Require that exact session, digest and an explicit set of NAND targets. */
static uint8_t combined_targets(const char *args)
{
    static const char hex[] = "0123456789abcdef";
    if (strlen(args) != 75 || args[8] != ' ' || args[9] < '1' || args[9] > '7' || args[10] != ' ')
        return 0;
    portENTER_CRITICAL(&lock);
    bool valid = local_mode && requested && !queued && !assembled && !ingress_busy &&
                 status.state == 4 && status.stage == APP_OTA_STAGE_BMC;
    uint32_t session = status.session;
    uint8_t digest[32];
    memcpy(digest, bmc_digest, sizeof(digest));
    portEXIT_CRITICAL(&lock);
    if (!valid || !bmc_ota_staged()) return 0;
    char expected[9];
    snprintf(expected, sizeof(expected), "%08lx", (unsigned long)session);
    if (memcmp(args, expected, 8)) return 0;
    for (size_t i = 0; i < sizeof(digest); ++i) {
        if (args[11 + i * 2] != hex[digest[i] >> 4] || args[12 + i * 2] != hex[digest[i] & 15])
            return 0;
    }
    return args[9] - '0';
}

static esp_err_t command_locked(const char *cmd, char *response, size_t capacity)
{
    esp_err_t err = ESP_OK;
    if (!strcmp(cmd, "ota-status")) {
        app_ota_status_t s; app_ota_get_status(&s);
        portENTER_CRITICAL(&lock);
        uint8_t repair = repair_mask;
        portEXIT_CRITICAL(&lock);
        snprintf(response, capacity, "pending=%u requested=%u stage=%lu state=%lu session=%lu ack=%lu consumed=%lu durable=%lu error=%lu bmc_staged=%u bmc_committed=%u repair=%u finished=%u guard_error=%ld",
                 app_ota_pending(), requested, (unsigned long)s.stage, (unsigned long)s.state, (unsigned long)s.session,
                 (unsigned long)s.acknowledged_seq, (unsigned long)s.consumed, (unsigned long)s.durable, (unsigned long)s.error,
                 bmc_ota_staged(), bmc_ota_committed(), repair, transaction_finished, (long)guard_error);
        return ESP_OK;
    }
    bool preparing = !strcmp(cmd, "ota-bmc") || !strcmp(cmd, "ota") || !strcmp(cmd, "ota-rescue") ||
                     !strcmp(cmd, "ota-abort") || !strncmp(cmd, "ota-combine ", 12);
    if (guard_error != ESP_OK && (guard_clearing ? strcmp(cmd, "ota-finish") != 0 : !preparing)) {
        snprintf(response, capacity, "OTA guard recovery required: retry %s",
                 guard_clearing ? "ota-finish" : "preparation");
        return ESP_ERR_INVALID_STATE;
    }
    if (!strcmp(cmd, "ota-finish")) {
        portENTER_CRITICAL(&lock);
        bool finished = transaction_finished;
        bool expects_bmc = local_mode || combined_mask;
        if (!finished && (repair_mask || remaining_mask || !completed_image || queued ||
                          assembled || ingress_busy || status.state != 4 || !requested)) err = ESP_ERR_INVALID_STATE;
        if (err == ESP_OK) finishing = true;
        portEXIT_CRITICAL(&lock);
        if (!finished && expects_bmc != bmc_ota_staged()) err = ESP_ERR_INVALID_STATE;
        /* END has verified every NAND image. Clear the durable guard before switching
         * slots, but continue blocking normal boot in RAM until the switch succeeds. */
        if (err == ESP_OK && !finished && guard_error != ESP_OK) err = restore_pending();
        if (err == ESP_OK && !finished) err = replace_pending(0);
        if (err == ESP_OK && !finished && expects_bmc) {
            err = bmc_ota_commit();
            if (err != ESP_OK) restore_pending();
        }
        if (err == ESP_OK) {
            portENTER_CRITICAL(&lock);
            pending = requested = false;
            published = &idle;
            transaction_finished = true;
            portEXIT_CRITICAL(&lock);
        } else if (guard_error == ESP_OK && !bmc_ota_committed()) {
            portENTER_CRITICAL(&lock);
            finishing = false;
            portEXIT_CRITICAL(&lock);
        }
    } else if (!strcmp(cmd, "ota-reboot")) {
        err = transaction_finished && !pending ? bmc_ota_reboot() : ESP_ERR_INVALID_STATE;
    } else if (preparing) {
        if (bmc_ota_committed()) return ESP_ERR_INVALID_STATE;
        bool local = !strcmp(cmd, "ota-bmc"), aborting = !strcmp(cmd, "ota-abort");
        uint8_t targets = 0;
        if (!strncmp(cmd, "ota-combine ", 12)) {
            targets = combined_targets(cmd + 12);
            if (!targets) {
                snprintf(response, capacity, "BMC session, digest or target list mismatch");
                return ESP_ERR_INVALID_STATE;
            }
        } else if (!local && !aborting && bmc_ota_staged()) {
            snprintf(response, capacity, "BMC staged: use ota-combine or ota-abort first");
            return ESP_ERR_INVALID_STATE;
        }
        portENTER_CRITICAL(&lock);
        bool committed = transaction_finished;
        bool unfinished_local = local_mode && requested && status.state != 4;
        portEXIT_CRITICAL(&lock);
        if (aborting && committed) return ESP_ERR_INVALID_STATE;
        if (unfinished_local && !local && !aborting) return ESP_ERR_INVALID_STATE;
        if (!aborting) err = reserve_assembly();
        /* Never stop the running D1s or discard a staged image until recovery is durable. */
        if (err == ESP_OK && guard_error != ESP_OK) err = restore_pending();
        if (err == ESP_OK) err = persist_guard(0);
        if (err == ESP_OK && (local || aborting)) err = bmc_ota_stage_abort();
        if (err == ESP_OK) err = spl_nand_hold();
        if (err == ESP_OK) {
            portENTER_CRITICAL(&lock);
            requested = !aborting;
            local_mode = local;
            combined_mask = remaining_mask = targets;
            transaction_finished = false;
            finishing = false;
            status = (app_ota_status_t){.magic = APP_OTA_MAGIC, .stage = local ? APP_OTA_STAGE_BMC : 0};
            queued = false; assembled = total = target = 0; completed_image = false;
            portEXIT_CRITICAL(&lock);
            app_ota_spi_reset();
            if (requested && !local) {
                err = bmc_runtime_power_on();
                if (err == ESP_OK) err = spl_nand_boot(false);
            }
        }
    } else err = ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&lock);
    reserving_assembly = false;
    portEXIT_CRITICAL(&lock);
    release_unused_assembly();
    if (err == ESP_OK && !strcmp(cmd, "ota-bmc"))
        snprintf(response, capacity, "ota-bmc: ESP_OK combine=1");
    else
        snprintf(response, capacity, "%s: %s", !strncmp(cmd, "ota-combine ", 12) ? "ota-combine" : cmd,
                 esp_err_to_name(err));
    return err;
}

esp_err_t app_ota_command(const char *cmd, char *response, size_t capacity)
{
    if (!local_operation) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(local_operation, portMAX_DELAY);
    esp_err_t err = command_locked(cmd, response, capacity);
    xSemaphoreGive(local_operation);
    return err;
}
