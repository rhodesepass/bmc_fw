#include "bmc_runtime.h"
#include "bmc_lifecycle.h"
#include "bmc_recovery.h"
#ifdef EPASS_DISPLAY_RESCUE
#include "bmc_debug.h"
#endif
#include "bmc_sleep.h"
#include "bmc_power.h"
#include "bmc_pm.h"
#include "board_pins.h"
#include "spl_nand.h"
#include "app_ota.h"
#include "bmc_files.h"
#include "driver/spi_common.h"
#include "driver/uart.h"
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_rom_crc.h"
#include "esp_rom_gpio.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "soc/spi_periph.h"
#include <stdio.h>
#include <string.h>

#define FRAME_SIZE 2052
#define MAGIC 0x31434d42u

static const char *TAG = "bmc_runtime";
static struct bmc_lifecycle lifecycle;
static QueueHandle_t incoming;
static DMA_ATTR uint32_t replies[3][FRAME_SIZE / 4];
static DRAM_ATTR uint32_t request[FRAME_SIZE / 4];
static const uint32_t *published, *dma_active;
static bool boot_seen;
static portMUX_TYPE wire_lock = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE battery_lock = portMUX_INITIALIZER_UNLOCKED;
static bat_gauge_snapshot_t battery;
static int64_t battery_at;
static bool battery_sampled;
static bool key_raw, key_stable;
static unsigned key_edges;
static uint64_t key_changed;
static bool key_boot_active;
static int64_t key_boot_pressed_at;
static bmc_runtime_control_fn control_handler;
static uint32_t fel_sequence;
static bool fel_delivered;
static uint64_t fel_at, fel_expires;
static char control_reply[1024];

void bmc_runtime_set_control(bmc_runtime_control_fn handler)
{
    control_handler = handler;
}

void bmc_runtime_battery(const bat_gauge_snapshot_t *snapshot)
{
    portENTER_CRITICAL(&battery_lock);
    battery = *snapshot;
    battery_at = esp_timer_get_time();
    battery_sampled = true;
    portEXIT_CRITICAL(&battery_lock);
}

static bat_gauge_snapshot_t read_battery(int64_t *age_ms)
{
    portENTER_CRITICAL(&battery_lock);
    bat_gauge_snapshot_t snapshot = battery;
    int64_t sampled = battery_at;
    bool present = battery_sampled;
    portEXIT_CRITICAL(&battery_lock);
    *age_ms = present ? (esp_timer_get_time() - sampled) / 1000 : -1;
    return snapshot;
}

static bool battery_valid(const bat_gauge_snapshot_t *snapshot, int64_t age_ms)
{
    /* An open ADC input must not become a believable 0% battery reading. */
    return snapshot->valid && age_ms >= 0 && age_ms < 6000 &&
        snapshot->vbat_mv >= 1800 && snapshot->vbat_mv <= 4700 &&
        snapshot->vbat_filt_mv >= 1800 && snapshot->vbat_filt_mv <= 4700 &&
        snapshot->soc_pct >= 0 && snapshot->soc_pct <= 100;
}

void bmc_runtime_reset(void)
{
    bmc_files_cancel();
    bmc_pm_boot(true);
    if (!incoming) return;
    uint32_t epoch = esp_random();
    if (!epoch || epoch == lifecycle.epoch) epoch = lifecycle.epoch + 1;
    bmc_lifecycle_reset(&lifecycle, epoch);
    bmc_files_epoch(epoch);
    xQueueReset(incoming);
    portENTER_CRITICAL(&wire_lock);
    published = NULL;
    boot_seen = false;
    fel_sequence = 0;
    fel_delivered = false;
    fel_at = fel_expires = 0;
    portEXIT_CRITICAL(&wire_lock);
    ESP_LOGI(TAG, "boot epoch=%lu: power cuts locked until APP READY", (unsigned long)lifecycle.epoch);
}

void IRAM_ATTR bmc_runtime_boot_seen(void)
{
    bmc_pm_boot(true);
    portENTER_CRITICAL_ISR(&wire_lock);
    boot_seen = true;
    portEXIT_CRITICAL_ISR(&wire_lock);
}

const uint8_t *IRAM_ATTR bmc_runtime_spi_done(const uint8_t *rx, size_t bits)
{
    if (!incoming || bits != FRAME_SIZE * 8) return NULL;
    const uint32_t *words = (const uint32_t *)rx;
    if (words[0] != MAGIC && words[0] != 0) return NULL;
    if (!words[0])
        for (unsigned i = 1; i < FRAME_SIZE / 4; ++i) if (words[i]) return NULL;
    if (words[0] == MAGIC) {
        BaseType_t wake = pdFALSE;
        xQueueSendFromISR(incoming, rx, &wake);
        if (wake) portYIELD_FROM_ISR();
    }
    portENTER_CRITICAL_ISR(&wire_lock);
    if (!words[0] && dma_active && fel_sequence &&
        dma_active[2] == fel_sequence && dma_active[3] == 0x80000005u && !dma_active[5])
        fel_delivered = true;
    dma_active = published;
    const uint8_t *result = (const uint8_t *)dma_active;
    portEXIT_CRITICAL_ISR(&wire_lock);
    return result;
}

static void receive(uint64_t now)
{
    if (xQueueReceive(incoming, request, 0) != pdTRUE) return;
    if (request[0] != MAGIC || request[1] != 1 || !request[2] ||
        request[3] < 1 || request[3] > 7 ||
        esp_rom_crc32_le(0, (const uint8_t *)request, FRAME_SIZE - 4) != request[512]) return;
    if (request[3] == 4) {
        if (!request[5] || request[5] > 200 ||
            memchr((char *)&request[24], 0, request[5])) return;
        const uint8_t *bytes = (const uint8_t *)request;
        for (unsigned i = 24; i < 96; ++i) if (bytes[i]) return;
        for (unsigned i = 96 + request[5]; i < 2048; ++i) if (bytes[i]) return;
    } else if (request[3] == 7) {
        if (request[5] < 4 || request[5] > BMC_FILES_WIRE_SIZE) return;
        const uint8_t *bytes = (const uint8_t *)request;
        for (unsigned i = 24; i < 96; ++i) if (bytes[i]) return;
        for (unsigned i = 96 + request[5]; i < 2048; ++i) if (bytes[i]) return;
    } else {
        for (unsigned i = 5; i < 512; ++i) if (request[i]) return;
    }

    uint32_t *reply = NULL;
    portENTER_CRITICAL(&wire_lock);
    for (unsigned i = 0; i < 3; ++i)
        if (replies[i] != published && replies[i] != dma_active) { reply = replies[i]; break; }
    portEXIT_CRITICAL(&wire_lock);
    if (!reply) return;
    bool was_armed = lifecycle.armed;
    unsigned result;
    size_t file_length = 0;
    memset(control_reply, 0, sizeof(control_reply));
    if (request[3] <= 3) {
        result = bmc_lifecycle_request(&lifecycle, request[3], request[4], now);
    } else if (request[4] != lifecycle.epoch) {
        result = 1;
    } else if (!control_handler || app_ota_pending() || lifecycle.state == BMC_APP_STOPPING) {
        result = 2;
    } else if (request[3] >= 6) {
        if (!lifecycle.armed || fel_sequence) result = 2;
        else if (request[3] == 6) {
            file_length = bmc_files_poll((uint8_t *)&reply[24]);
            result = 0;
        } else result = bmc_files_reply((const uint8_t *)&request[24], request[5]) ? 0 : 3;
    } else if (request[3] == 4) {
        char command[201];
        memcpy(command, &request[24], request[5]);
        command[request[5]] = 0;
        if (strcmp(command, "otg-on") && strcmp(command, "otg-off") &&
            strcmp(command, "wifi-ap") && strcmp(command, "wifi-stop") &&
            strcmp(command, "wifi-status") && strncmp(command, "wifi-sta ", 9)) {
            result = 2;
        } else {
            result = control_handler(command, control_reply, sizeof(control_reply)) == ESP_OK ? 0 : 3;
        }
    } else if (fel_sequence) {
        result = 2;
    } else {
        result = 0;
        portENTER_CRITICAL(&wire_lock);
        fel_sequence = request[2];
        fel_delivered = false;
        fel_expires = now + 3000;
        portEXIT_CRITICAL(&wire_lock);
    }
    if (!result && request[3] == 2) {
        /* A reset IRQ can invalidate this READY before its handler finishes. */
        portENTER_CRITICAL(&wire_lock);
        if (!boot_seen) {
            bmc_recovery_mark_app_ready();
            bmc_pm_boot(false);
        }
        portEXIT_CRITICAL(&wire_lock);
    }
    if (!was_armed && lifecycle.armed && key_stable) lifecycle.released = false;
    int64_t age_ms;
    bat_gauge_snapshot_t snapshot = read_battery(&age_ms);
    bool fresh = snapshot.valid && age_ms >= 0 && age_ms < 6000;
    bool valid = battery_valid(&snapshot, age_ms);
    /* Poll data was copied into the payload before filling the status header. */
    if (request[3] == 6 && !result) {
        memset(reply, 0, 96);
        memset((uint8_t *)reply + 96 + file_length, 0, FRAME_SIZE - 96 - file_length);
    } else memset(reply, 0, FRAME_SIZE);
    reply[0] = MAGIC;
    reply[1] = 1;
    reply[2] = request[2];
    reply[3] = request[3] | 0x80000000u;
    reply[4] = lifecycle.epoch;
    reply[5] = result;
    reply[6] = lifecycle.state;
    reply[7] = lifecycle.armed | (valid << 1) |
        ((valid && snapshot.power == BAT_POWER_CHARGING) << 2) |
        ((valid && snapshot.power == BAT_POWER_FULL) << 3) |
        ((fresh && snapshot.chg.power_good) << 4);
    reply[8] = valid ? snapshot.vbat_filt_mv : 0;
    reply[9] = valid ? (uint32_t)snapshot.soc_pct : 0;
    reply[10] = now / 1000;
    if (request[3] == 6) reply[11] = file_length;
    snprintf((char *)&reply[16], 32, "%.31s", esp_app_get_description()->version);
    if (request[3] == 4)
        snprintf((char *)&reply[24], sizeof(control_reply), "%s", control_reply);
    reply[512] = esp_rom_crc32_le(0, (const uint8_t *)reply, FRAME_SIZE - 4);
    portENTER_CRITICAL(&wire_lock);
    published = reply;
    portEXIT_CRITICAL(&wire_lock);
}

esp_err_t bmc_runtime_power_on(void)
{
    bmc_runtime_reset();
    esp_err_t err = bmc_mainsys_set(true);
    if (err == ESP_OK) err = gpio_set_level(BMC_PIN_APP_CORE_DIS, 0);
    if (err == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(20) + 1);
        err = gpio_set_direction(BMC_PIN_SPI_MISO, GPIO_MODE_INPUT_OUTPUT);
    }
    if (err == ESP_OK) {
        /* gpio_output_enable() clears GPIO-matrix routing in ESP-IDF. */
        esp_rom_gpio_connect_out_signal(BMC_PIN_SPI_MISO,
            spi_periph_signal[SPI2_HOST].spiq_out, false, false);
        err = uart_set_pin(UART_NUM_0, BMC_PIN_UART_TX, BMC_PIN_UART_RX,
                           UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    }
    return err;
}

static void cut_power(bool forced)
{
    /* Stop Wi-Fi before removing its rail; a stop failure leaves rescue powered. */
    esp_err_t err = bmc_wifi_stop();
    if (forced) err = ESP_OK;
    if (err != ESP_OK) {
        lifecycle.shutdown_at = 0;
        ESP_LOGE(TAG, "Wi-Fi stop failed: %s; soft poweroff cancelled", esp_err_to_name(err));
        return;
    }
    bmc_sleep_mark_off(key_raw);
    err = spl_nand_hold();
    /* Avoid back-powering the unpowered APP through idle-high signal pins. */
    if (err == ESP_OK) err = gpio_set_direction(BMC_PIN_UART_TX, GPIO_MODE_INPUT);
    if (err == ESP_OK) err = gpio_set_direction(BMC_PIN_SPI_MISO, GPIO_MODE_INPUT);
    if (err == ESP_OK) err = gpio_set_level(BMC_PIN_APP_CORE_DIS, 1);
    if (err == ESP_OK) err = forced ? bmc_mainsys_force_off() : bmc_mainsys_set(false);
    if (err == ESP_OK) {
        lifecycle.state = BMC_APP_OFF;
        key_boot_active = false;
        lifecycle.armed = false;
        lifecycle.released = false;
        lifecycle.shutdown_at = 0;
        ESP_LOGI(TAG, "APP powered off; waiting for key release before deep sleep");
    } else {
        bmc_sleep_mark_awake();
        bmc_runtime_power_on();
        ESP_LOGE(TAG, "power cut failed: %s; power restored for recovery", esp_err_to_name(err));
    }
}

void bmc_runtime_resume_key_boot(void)
{
    key_changed = esp_timer_get_time() / 1000;
    key_raw = key_stable = gpio_get_level(BMC_PIN_ESP_WAKE) == 0;
    key_boot_pressed_at = (int64_t)key_changed - (int64_t)bmc_sleep_key_elapsed_ms();
    key_boot_active = true;
}

static enum bmc_button_action poll_key_boot(uint64_t now)
{
    if (!key_stable) {
        bool confirmed = (int64_t)key_changed - key_boot_pressed_at >= BMC_KEY_BOOT_MS;
        key_boot_active = false;
        lifecycle.released = true;
        if (!confirmed) return BMC_BUTTON_CUT;
        bmc_sleep_confirm_key_boot(lifecycle.armed);
    } else if (key_raw && (int64_t)now - key_boot_pressed_at >= BMC_KEY_RESCUE_MS) {
        key_boot_active = false;
        bmc_sleep_mark_awake();
        return BMC_BUTTON_RESCUE;
    }
    return BMC_BUTTON_NONE;
}

void bmc_runtime_poll(void)
{
    if (!incoming) return;
    portENTER_CRITICAL(&wire_lock);
    bool rebooted = boot_seen;
    portEXIT_CRITICAL(&wire_lock);
    if (rebooted) bmc_runtime_reset();
    uint64_t now = esp_timer_get_time() / 1000;
    receive(now);
    bmc_files_allow(lifecycle.armed && lifecycle.state != BMC_APP_STOPPING &&
                    !app_ota_pending() && !fel_sequence);
    portENTER_CRITICAL(&wire_lock);
    bool delivered = fel_delivered;
    portEXIT_CRITICAL(&wire_lock);
    if (delivered && !fel_at) fel_at = now + 1000;
    if (fel_at && now >= fel_at) {
        char response[512];
        fel_at = fel_expires = 0;
        portENTER_CRITICAL(&wire_lock);
        fel_sequence = 0;
        fel_delivered = false;
        portEXIT_CRITICAL(&wire_lock);
        esp_err_t err = control_handler("fel", response, sizeof(response));
        ESP_LOGI(TAG, "APP requested FEL: %s", esp_err_to_name(err));
        return;
    } else if (!delivered && fel_expires && now >= fel_expires) {
        portENTER_CRITICAL(&wire_lock);
        fel_sequence = 0;
        fel_expires = 0;
        portEXIT_CRITICAL(&wire_lock);
    }
    bool pressed = gpio_get_level(BMC_PIN_ESP_WAKE) == 0;
    if (pressed != key_raw) {
        key_raw = pressed;
        key_changed = now;
        ++key_edges;
        ESP_LOGI(TAG, "power key GPIO%d level=%d state=%u", BMC_PIN_ESP_WAKE,
                 !pressed, (unsigned)lifecycle.state);
    }
    if (now - key_changed >= BMC_KEY_DEBOUNCE_MS) key_stable = key_raw;
    enum bmc_button_action action = key_boot_active ? poll_key_boot(now) :
        bmc_lifecycle_button(&lifecycle, key_stable, now);
    if (action == BMC_BUTTON_RESCUE) {
#ifdef EPASS_DISPLAY_RESCUE
        esp_err_t err = bmc_debug_key_rescue();
        ESP_LOGW(TAG, "display rescue failed: %s; entering FEL", esp_err_to_name(err));
#endif
        bmc_recovery_request_rescue();
    } else if (action == BMC_BUTTON_BOOT && !app_ota_pending()) {
        bmc_sleep_start_key_boot();
        key_boot_pressed_at = key_changed;
        key_boot_active = true;
        esp_err_t err = bmc_runtime_power_on();
        if (err == ESP_OK) {
            app_ota_normal_boot();
            err = spl_nand_boot_slot(CONFIG_BMC_SPL_SLOT);
        }
        ESP_LOGI(TAG, "power button boot: %s", esp_err_to_name(err));
    } else if (action == BMC_BUTTON_CUT ||
               (lifecycle.shutdown_at && now >= lifecycle.shutdown_at)) {
        cut_power(action == BMC_BUTTON_CUT);
    }
}

bool bmc_runtime_can_sleep(void)
{
    return lifecycle.state == BMC_APP_OFF && lifecycle.released &&
        !key_raw && !key_stable && !bmc_mainsys_enabled();
}

void bmc_runtime_status(char *out, size_t size)
{
    int64_t age_ms;
    bat_gauge_snapshot_t snapshot = read_battery(&age_ms);
    bool valid = battery_valid(&snapshot, age_ms);
    snprintf(out, size, "epoch=%lu state=%u armed=%u mainsys=%u boot_attempts=%u key_gpio=%d key_level=%d key_stable=%u key_released=%u key_edges=%u bat_valid=%u bat_mv=%lu bat_filt_mv=%lu bat_soc=%d bat_age_ms=%lld",
             (unsigned long)lifecycle.epoch, (unsigned)lifecycle.state,
             lifecycle.armed, bmc_mainsys_enabled(), bmc_recovery_boot_attempts(),
             BMC_PIN_ESP_WAKE, gpio_get_level(BMC_PIN_ESP_WAKE), key_stable,
             lifecycle.released, key_edges, valid,
             (unsigned long)(valid ? snapshot.vbat_mv : 0),
             (unsigned long)(valid ? snapshot.vbat_filt_mv : 0),
             valid ? snapshot.soc_pct : 0, (long long)age_ms);
}

esp_err_t bmc_runtime_init(void)
{
    esp_err_t file_err = bmc_files_init();
    if (file_err != ESP_OK) return file_err;
    gpio_config_t key = {.pin_bit_mask = 1ULL << BMC_PIN_ESP_WAKE,
        .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE};
    esp_err_t err = gpio_config(&key);
    if (err != ESP_OK) return err;
    err = gpio_set_level(BMC_PIN_APP_CORE_DIS, 0);
    if (err != ESP_OK) return err;
    gpio_config_t core = {.pin_bit_mask = 1ULL << BMC_PIN_APP_CORE_DIS,
        .mode = GPIO_MODE_INPUT_OUTPUT};
    err = gpio_config(&core);
    if (err != ESP_OK) return err;
    incoming = xQueueCreate(2, FRAME_SIZE);
    if (!incoming) return ESP_ERR_NO_MEM;
    key_raw = key_stable = gpio_get_level(BMC_PIN_ESP_WAKE) == 0;
    key_boot_active = false;
    key_changed = esp_timer_get_time() / 1000;
    published = replies[0];
    bmc_runtime_reset();
    return ESP_OK;
}
