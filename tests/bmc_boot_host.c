#include <assert.h>
#include <stdio.h>
#include "bmc_sleep.h"
#include "bmc_lifecycle.h"
#include "../bootloader_components/bmc_rescue/recovery_state.h"
#include "../bootloader_components/bmc_rescue/sleep_state.h"

typedef int esp_err_t, nvs_handle_t;
typedef struct { int baud_rate, data_bits, parity, stop_bits, flow_ctrl, source_clk; } uart_config_t;
typedef struct { int uart_write, command; } ble_debug_callbacks_t;
typedef struct { uint32_t custom[4]; } rtc_retain_mem_t;
static rtc_retain_mem_t rtc;
static int restarts, rom_requests, pm_error, task_error, ble_error_injected;
#define ESP_ERR_TIMEOUT 0x107
static int prepare_error, start_error, tasks, fel_calls;
static int control_lock, uart_default_divider, spi_error;
static int64_t normal_boot_started_ms;
static bool boot_decided, held, fel_default;
static int64_t clock_ms = 5000, key_boot_pressed_at;
static bool key_boot_active, key_stable, key_raw, self_ota_active, rescue_mode;
static bool sleep_preparing, download_at, in_fel, app_pending;
static uint64_t key_changed;
static enum { KEY_BOOT_WAIT_SCREEN, KEY_BOOT_SCREEN_LIT, KEY_BOOT_NO_SPLASH } key_boot_screen;
static struct bmc_lifecycle lifecycle;
static int boots, rescues;

#define bootloader_common_get_rtc_retain_mem() (&rtc)
#define bootloader_common_reset_rtc_retain_mem() ((void)0)
#define bootloader_common_update_rtc_retain_mem(...) ((void)0)
#define esp_rom_get_reset_reason(core) 4
#define RESET_REASON_CHIP_POWER_ON 1
#define RESET_REASON_SYS_BROWN_OUT 2
#define RESET_REASON_CORE_DEEP_SLEEP 3
#define rtc_timer_ll_get_cycle_count(...) 0
#define key_pressed() false
#define key_held_for_rescue() false
#define enter_rom_rescue() (++rom_requests)
#define ESP_OK 0
#define ESP_ERR_NO_MEM 257
#define ESP_RETURN_ON_ERROR(call, ...) do { int rc_ = (call); if (rc_) return rc_; } while (0)
#define ESP_ERROR_CHECK(call) assert((call) == ESP_OK)
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
#define EPASS_DISPLAY_RESCUE 1
#define bmc_debug_enter_rescue(...) (++rescues, ESP_OK)
#define ESP_LOGW(...) ((void)0)
#define bmc_sleep_mark_awake() bmc_sleep_retain(rtc.custom, false)
#define BmcRuntimeChargePending() false
#define bmc_runtime_can_sleep() false
#define spl_nand_is_fel() in_fel
#define esp_task_wdt_reset() ESP_OK
#define xSemaphoreTake(...) ((void)0)
#define xSemaphoreGive(...) ((void)0)
#define xSemaphoreCreateMutex() 1
#define bmc_runtime_set_control(...) ((void)0)
#define esp_log_level_set(...) ((void)0)
#define esp_log_set_vprintf(...) ((void)0)
#define nvs_flash_init() ESP_OK
#define bmc_time_init() ((void)0)
#define bmc_pass_init(...) ((void)0)
#define nvs_open(key, mode, ptr) (*(ptr) = 1, 1)
#define nvs_get_u8(...) 1
#define nvs_close(...) ((void)0)
#define uart_driver_install(...) ESP_OK
#define uart_param_config(num, config) ((void)(config), ESP_OK)
#define UART_DATA_8_BITS 0
#define UART_PARITY_DISABLE 0
#define UART_STOP_BITS_1 0
#define UART_HW_FLOWCTRL_DISABLE 0
#define UART_SCLK_XTAL 0
#define REG_READ(...) 1
#define uart_set_pin(...) ESP_OK
#define app_ota_init() ESP_OK
#define bmc_runtime_init() ESP_OK
#define log_heap(...) ((void)0)
#define spl_nand_prepare() prepare_error
#define uart_input 0
#define control_command 0
#define ble_debug_init(callbacks) ((void)(callbacks), ble_error_injected)
#define bmc_pm_radio_ready() pm_error
#define bmc_runtime_resume_key_boot() ((void)0)
#define xTaskCreate(...) (tasks++, !task_error)
#define pdPASS 1
#define app_ota_pending() app_pending
#define spl_nand_enter_fel() (fel_calls++, ESP_OK)
#define BmcRuntimeBootCharge() start_error
#define spl_nand_boot(...) (++boots, start_error)
#define vTaskDelay(...) ((void)0)
#define gpio_set_level(...) ((void)0)
#define esp_restart() do { ++restarts; return debug_err; } while (0)
#define esp_timer_get_time() (clock_ms * 1000)

esp_err_t bmc_debug_boot_default(bmc_boot_t boot);
#include "boot_under_test.h"

static int attempt(bmc_boot_t boot)
{
    boot_decided = false;
    held = true;
    normal_boot_started_ms = 0;
    return start_app(boot);
}

int main(void)
{
    ble_error_injected = ESP_ERR_TIMEOUT;
    assert(attempt(BMC_BOOT_DEFAULT) == ESP_ERR_TIMEOUT && restarts == 1 && !tasks && !fel_calls);
    ble_error_injected = restarts = 0;
    for (bmc_boot_t boot = BMC_BOOT_KEY; boot <= BMC_BOOT_CHARGE; ++boot) {
        rtc.custom[0] = bmc_recovery_encode_pair(2, 1);
        bmc_sleep_retain_key(rtc.custom, 42);
        if (boot == BMC_BOOT_CHARGE) bmc_sleep_retain(rtc.custom, false);
        assert(attempt(boot) == ESP_OK && !held);
        assert(!bmc_recovery_boot_attempts() && bmc_recovery_d1s_attempts() == 1);
        assert(normal_boot_started_ms == (boot == BMC_BOOT_KEY ? 5000 : 0));
        rtc.custom[0] = bmc_recovery_encode_pair(2, 1);
        for (int start = 0; start <= 1; ++start) {
            prepare_error = start ? ESP_OK : 88;
            start_error = start ? 89 : ESP_OK;
            restarts = tasks = 0;
            assert(attempt(boot) == 88 + start && restarts == 1 && !tasks);
            assert(held && !normal_boot_started_ms && !fel_calls);
            assert(bmc_recovery_boot_attempts() == 2 && bmc_recovery_d1s_attempts() == 1);
            printf("boot=%d SPI=%d restart=%d tasks=%d held=%d\n", boot, spi_error, restarts, tasks, held);
            prepare_error = start_error = 0;
        }
        assert(attempt(boot) == ESP_OK && !bmc_recovery_boot_attempts());
        for (int task = 0; task <= 1; ++task) {
            pm_error = task ? ESP_OK : 115;
            task_error = task;
            restarts = rom_requests = 0;
            for (unsigned n = 1; n <= BMC_RECOVERY_FAILED_BOOTS; ++n) {
                bootloader_after_init();
                assert(!rom_requests);
                assert(attempt(boot) == (task ? ESP_ERR_NO_MEM : pm_error));
                assert(bmc_recovery_boot_attempts() == n);
                assert(bmc_recovery_d1s_attempts() == 1);
            }
            bootloader_after_init();
            assert(rom_requests == 1 && restarts == 3);
            printf("boot=%d fault=%s restarts=%d ROM=%d D1s=%u\n", boot,
                   task ? "task" : "pm", restarts, rom_requests, bmc_recovery_d1s_attempts());
            pm_error = task_error = 0;
            assert(attempt(boot) == ESP_OK && !bmc_recovery_boot_attempts());
        }
    }
    for (int ready = 0; ready <= 1; ++ready) {
        bmc_sleep_retain_key(rtc.custom, 42);
        rtc.custom[0] = bmc_recovery_encode_pair(0, 0);
        assert(attempt(BMC_BOOT_KEY) == ESP_OK);
        boots = rescues = 0;
        key_boot_active = true;
        key_boot_screen = KEY_BOOT_SCREEN_LIT;
        lifecycle.armed = ready;
        assert(poll_key_boot(clock_ms) == BMC_BUTTON_NONE);
        assert(!key_boot_active && !bmc_sleep_key_pending(rtc.custom));
        assert(!bmc_recovery_d1s_attempts());
        for (int n = 1; n <= 3; ++n) {
            clock_ms += 29999;
            poll_ready(ready);
            assert(bmc_recovery_d1s_attempts() == (unsigned)(ready ? 0 : n - 1));
            ++clock_ms;
            poll_ready(ready);
            assert(bmc_recovery_d1s_attempts() == (unsigned)(ready ? 0 : n));
            assert(boots == (ready ? 0 : n < 3 ? n : 2));
            assert(rescues == (!ready && n == 3));
        }
        printf("key-up ready=%d timeouts=%u retries=%d rescue=%d\n", ready,
               bmc_recovery_d1s_attempts(), boots, rescues);
    }
    assert(!normal_boot_started_ms && boot_decided);
    bool *inhibited[] = { &held, &sleep_preparing, &rescue_mode, &download_at,
                          &in_fel, &app_pending, &self_ota_active };
    for (unsigned n = 0; n < sizeof(inhibited) / sizeof(*inhibited); ++n) {
        *inhibited[n] = true;
        bmc_debug_watch_boot();
        assert(!normal_boot_started_ms);
        *inhibited[n] = false;
    }
    bmc_debug_watch_boot();
    assert(normal_boot_started_ms == clock_ms);
    clock_ms += 29999;
    bmc_debug_watch_boot();
    poll_ready(false);
    assert(!boots && !bmc_recovery_d1s_attempts());
    ++clock_ms;
    poll_ready(false);
    assert(boots == 1 && bmc_recovery_d1s_attempts() == 1);
    printf("D1s reset after READY: timeout=30000ms retry=%d\n", boots);
    /* The independent reset watcher must neither cut short nor renew the
     * migration allowance. DONE starts a fresh normal READY deadline. */
    assert(BmcDebugDataGrowth(true));
    clock_ms += 299999;
    bmc_debug_watch_boot();
    poll_ready(false);
    assert(boots == 1 && bmc_recovery_d1s_attempts() == 1);
    ++clock_ms;
    poll_ready(false);
    assert(boots == 2 && bmc_recovery_d1s_attempts() == 2);
    assert(BmcDebugDataGrowth(true));
    clock_ms += 45000;
    assert(BmcDebugDataGrowth(false));
    clock_ms += 29999;
    poll_ready(false);
    assert(!rescues);
    ++clock_ms;
    poll_ready(false);
    assert(rescues == 1 && bmc_recovery_d1s_attempts() == 3);
    poll_ready(true);
    assert(!BmcDebugDataGrowth(true));
    printf("Data growth: 300 s deadline, 30 s after DONE, rejected after READY\n");
    prepare_error = 88;
    restarts = 0;
    assert(attempt(BMC_BOOT_DEFAULT) == 88 && !restarts && fel_calls == 1);
}
