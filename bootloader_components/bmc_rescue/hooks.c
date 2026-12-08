#include "sdkconfig.h"
#include "bootloader_common.h"
#include "esp_rom_gpio.h"
#include "esp_rom_sys.h"
#include "hal/gpio_ll.h"
#include "hal/rtc_timer_ll.h"
#include "hal/wdt_hal.h"
#include "soc/efuse_reg.h"
#include "soc/gpio_sig_map.h"
#include "soc/reset_reasons.h"
#include "soc/rtc_cntl_reg.h"
#include "soc/soc.h"
#include "power_key.h"
#include "recovery_state.h"
#include "sleep_state.h"

#if !CONFIG_IDF_TARGET_ESP32C3
#error "BMC ROM rescue is specific to ESP32-C3"
#endif
#if !CONFIG_BOOTLOADER_CUSTOM_RESERVE_RTC || CONFIG_BOOTLOADER_CUSTOM_RESERVE_RTC_SIZE < 16
#error "BMC rescue needs shared bootloader custom RTC memory"
#endif
#if CONFIG_BOOTLOADER_CUSTOM_RESERVE_RTC_IN_CRC
#error "BMC custom RTC state must be excluded from IDF's retained-memory CRC"
#endif

void bootloader_hooks_include(void) {}

static void output_level(unsigned pin, unsigned level, bool open_drain)
{
    gpio_ll_set_level(&GPIO, pin, level);
    esp_rom_gpio_pad_select_gpio(pin);
    esp_rom_gpio_connect_out_signal(pin, SIG_GPIO_OUT_IDX, false, false);
    if (open_drain) gpio_ll_od_enable(&GPIO, pin);
    else gpio_ll_od_disable(&GPIO, pin);
    gpio_ll_output_enable(&GPIO, pin);
    gpio_ll_hold_dis(&GPIO, pin);
}

static bool key_pressed(void)
{
    unsigned pin = CONFIG_BMC_GPIO_ESP_WAKE;
    esp_rom_gpio_pad_select_gpio(pin);
    gpio_ll_output_disable(&GPIO, pin);
    gpio_ll_input_enable(&GPIO, pin);
    esp_rom_gpio_pad_pullup_only(pin);
    return !gpio_ll_get_level(&GPIO, pin);
}

static bool key_held_for_rescue(void)
{
    if (!key_pressed()) return false;
    unsigned released_at = UINT32_MAX;
    for (unsigned ms = 0;; ++ms) {
#if CONFIG_BOOTLOADER_WDT_ENABLE
        if (ms % 1000 == 0) {
            wdt_hal_context_t watchdog = RWDT_HAL_CONTEXT_DEFAULT();
            wdt_hal_write_protect_disable(&watchdog);
            wdt_hal_feed(&watchdog);
            wdt_hal_write_protect_enable(&watchdog);
        }
#endif
        if (gpio_ll_get_level(&GPIO, CONFIG_BMC_GPIO_ESP_WAKE)) {
            if (released_at == UINT32_MAX) released_at = ms;
            if (ms - released_at >= BMC_KEY_DEBOUNCE_MS) return false;
        } else {
            released_at = UINT32_MAX;
            if (ms >= BMC_KEY_RESCUE_MS) return true;
        }
        esp_rom_delay_us(1000);
    }
}

static void enter_rom_rescue(void)
{
    if ((REG_READ(EFUSE_RD_REPEAT_DATA0_REG) & EFUSE_DIS_FORCE_DOWNLOAD) ||
        (REG_READ(EFUSE_RD_REPEAT_DATA3_REG) & EFUSE_DIS_DOWNLOAD_MODE))
        return;

    output_level(CONFIG_BMC_GPIO_APP_RESET, 0, true);
    output_level(CONFIG_BMC_GPIO_MAINSYS_DIS, 0, false);
    output_level(CONFIG_BMC_GPIO_APP_CORE_DIS, 0, false);
    const unsigned spi_pins[] = {CONFIG_BMC_GPIO_SPI_SCLK, CONFIG_BMC_GPIO_SPI_CS,
                                CONFIG_BMC_GPIO_SPI_MOSI, CONFIG_BMC_GPIO_SPI_MISO};
    for (unsigned i = 0; i < sizeof(spi_pins) / sizeof(spi_pins[0]); ++i) {
        esp_rom_gpio_pad_select_gpio(spi_pins[i]);
        gpio_ll_output_disable(&GPIO, spi_pins[i]);
        gpio_ll_hold_dis(&GPIO, spi_pins[i]);
    }
    const unsigned quiet_pins[] = {CONFIG_BMC_GPIO_UART_RX, CONFIG_BMC_GPIO_UART_TX,
                                  CONFIG_BMC_GPIO_TO_APP_IRQ};
    for (unsigned i = 0; i < sizeof(quiet_pins) / sizeof(quiet_pins[0]); ++i) {
        gpio_ll_output_disable(&GPIO, quiet_pins[i]);
        gpio_ll_hold_dis(&GPIO, quiet_pins[i]);
    }
    esp_rom_delay_us(30000);
#if CONFIG_BOOTLOADER_WDT_ENABLE
    /* ROM download can wait indefinitely for the host after this reset. */
    wdt_hal_context_t watchdog = RWDT_HAL_CONTEXT_DEFAULT();
    wdt_hal_write_protect_disable(&watchdog);
    wdt_hal_disable(&watchdog);
    wdt_hal_write_protect_enable(&watchdog);
#endif
    /* C3 reset releases APP_RESET while the silent SPI bus lets D1s fall into FEL. */
    REG_SET_BIT(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
    esp_rom_software_reset_system();
}

void bootloader_after_init(void)
{
    rtc_retain_mem_t *retained = bootloader_common_get_rtc_retain_mem();
    unsigned reason = esp_rom_get_reset_reason(0);
    bool cold = reason == RESET_REASON_CHIP_POWER_ON;
    if (cold) {
        bootloader_common_reset_rtc_retain_mem();
        /* A zero IDF header hashes to its invalid 0xffffffff CRC sentinel. */
        bootloader_common_update_rtc_retain_mem(NULL, true);
    }
    volatile uint32_t *state = (volatile uint32_t *)retained->custom;
    if (!cold && bmc_sleep_key_pending(state)) {
        if (reason != RESET_REASON_SYS_BROWN_OUT && reason != RESET_REASON_CORE_DEEP_SLEEP) {
            unsigned attempts = bmc_recovery_decode(*state);
            if (attempts >= BMC_RECOVERY_FAILED_BOOTS) enter_rom_rescue();
            else *state = bmc_recovery_encode(attempts + 1);
            bootloader_common_update_rtc_retain_mem(NULL, false);
        }
        return;
    }
    state[3] = BMC_SLEEP_BOOTLOADER_MAGIC;
    if ((reason == RESET_REASON_CORE_DEEP_SLEEP || reason == RESET_REASON_SYS_BROWN_OUT) &&
        (bmc_sleep_retained(state) || bmc_sleep_wait_release(state))) {
        if (!bmc_sleep_wait_release(state) && key_pressed())
            bmc_sleep_retain_key(state, rtc_timer_ll_get_cycle_count(0));
        return;
    }
    bmc_sleep_retain(state, false);
    unsigned attempts = bmc_recovery_decode(*state);
    /* A QON power cycle can bring the C3 back while the same key is still held. */
    if (attempts >= BMC_RECOVERY_FAILED_BOOTS ||
        (!cold && key_held_for_rescue()))
        enter_rom_rescue();
    if (attempts < BMC_RECOVERY_FAILED_BOOTS) ++attempts;
    *state = bmc_recovery_encode(attempts);
    /* Establish IDF's CRC before its later boot bookkeeping can clear custom[]. */
    bootloader_common_update_rtc_retain_mem(NULL, false);
}
