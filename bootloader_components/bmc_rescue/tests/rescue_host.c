#include "rescue_stub.h"
#include "../recovery_state.h"
#include "../sleep_state.h"
#include "../../../main/bmc_recovery.h"
#include <assert.h>
#include <stdio.h>

rtc_retain_mem_t retained;
unsigned registers[3], reset_reason, button_level = 1, delays, crc_updates;
unsigned button_release_us = UINT32_MAX, bounce_start_us = UINT32_MAX, bounce_end_us;
unsigned watchdog_feeds;
bool watchdog_disabled;
uint32_t fake_rtc_ticks;
unsigned levels[22], outputs[22];
int GPIO;
jmp_buf rom_jump;
void bootloader_after_init(void);

static void expect_normal_boot(void)
{
    watchdog_disabled = false;
    if (setjmp(rom_jump)) assert(!"must not enter ROM download");
    bootloader_after_init();
    assert(!watchdog_disabled);
}

static void expect_rom(void)
{
    watchdog_disabled = false;
    if (!setjmp(rom_jump)) {
        bootloader_after_init();
        assert(!"must enter ROM download");
    }
    assert(registers[2] & RTC_CNTL_FORCE_DOWNLOAD_BOOT);
    assert(watchdog_disabled);
    assert(outputs[3] && !levels[3]);
    assert(outputs[18] && !levels[18]);
    assert(outputs[19] && !levels[19]);
    for (unsigned pin = 4; pin <= 7; ++pin) assert(!outputs[pin]);
}

int main(void)
{
    bootloader_common_reset_rtc_retain_mem();
    retained.custom[0] = bmc_recovery_encode(1);
    bootloader_common_update_rtc_retain_mem(NULL, false);
    assert(retained.crc == UINT32_MAX);
    bootloader_common_update_rtc_retain_mem(NULL, true);
    assert(retained.crc == 0x4743989au);
    assert(bmc_recovery_boot_attempts() == 0);
    crc_updates = 0;

    retained.custom[0] = bmc_recovery_encode(3);
    reset_reason = RESET_REASON_CHIP_POWER_ON;
    expect_normal_boot();
    assert(bmc_recovery_boot_attempts() == 1);
    assert(crc_updates == 2 && delays == 0);
    assert(retained.crc == 0x4743989au);
    bootloader_common_update_rtc_retain_mem(NULL, true);
    assert(bmc_recovery_boot_attempts() == 1);
    reset_reason = 12;
    expect_normal_boot();
    bootloader_common_update_rtc_retain_mem(NULL, true);
    assert(bmc_recovery_boot_attempts() == 2);
    expect_normal_boot();
    bootloader_common_update_rtc_retain_mem(NULL, true);
    assert(bmc_recovery_boot_attempts() == 3);
    expect_rom();
    assert(delays == 30000);

    bmc_recovery_mark_app_ready();
    assert(bmc_recovery_boot_attempts() == 0);
    reset_reason = RESET_REASON_CORE_DEEP_SLEEP;
    bmc_sleep_retain(retained.custom, true);
    for (unsigned i = 0; i < 20; ++i) expect_normal_boot();
    assert(bmc_recovery_boot_attempts() == 0);
    assert(bmc_sleep_retained(retained.custom));
    reset_reason = RESET_REASON_SYS_BROWN_OUT;
    expect_normal_boot();
    assert(bmc_recovery_boot_attempts() == 0 && bmc_sleep_retained(retained.custom));
    retained.custom[2] ^= 1;
    expect_normal_boot();
    assert(bmc_recovery_boot_attempts() == 1);
    assert(!bmc_sleep_retained(retained.custom));
    bmc_recovery_mark_app_ready();
    reset_reason = RESET_REASON_CORE_DEEP_SLEEP;
    bmc_sleep_retain(retained.custom, true);
    button_level = 0;
    delays = watchdog_feeds = 0;
    fake_rtc_ticks = UINT32_MAX - 10;
    expect_normal_boot();
    assert(!delays && !watchdog_feeds && bmc_sleep_key_pending(retained.custom));
    assert(retained.custom[3] == fake_rtc_ticks && !bmc_recovery_boot_attempts());
    uint32_t start = fake_rtc_ticks;
    fake_rtc_ticks = 42000;
    reset_reason = RESET_REASON_SYS_BROWN_OUT;
    expect_normal_boot();
    assert(retained.custom[3] == start && !delays && !bmc_recovery_boot_attempts());
    retained.custom[1] = BMC_SLEEP_WAIT_RELEASE_MAGIC;
    retained.custom[2] = ~BMC_SLEEP_WAIT_RELEASE_MAGIC;
    expect_normal_boot();
    assert(bmc_sleep_wait_release(retained.custom) && !delays);

    reset_reason = RESET_REASON_CHIP_POWER_ON;
    delays = 0;
    button_release_us = 5500000;
    expect_normal_boot();
    assert(!delays && bmc_recovery_boot_attempts() == 1);

    reset_reason = 12;
    expect_rom();
    assert(delays == 5030000);

    retained.custom[0] = bmc_recovery_encode(3);
    delays = 0;
    button_release_us = UINT32_MAX;
    bounce_start_us = UINT32_MAX;
    expect_rom();
    assert(delays == 30000);

    bmc_recovery_mark_app_ready();
    registers[2] = 0;
    button_level = 1;
    if (!setjmp(rom_jump)) {
        bmc_recovery_request_rescue();
        assert(!"physical recovery request must reset");
    }
    assert(bmc_recovery_boot_attempts() == BMC_RECOVERY_FAILED_BOOTS);
    expect_rom();

    registers[0] = EFUSE_DIS_FORCE_DOWNLOAD;
    retained.custom[0] = bmc_recovery_encode(3);
    expect_normal_boot();
    assert(bmc_recovery_boot_attempts() == 3);
    retained.custom[0] ^= 1;
    assert(bmc_recovery_boot_attempts() == 0);
    puts("rescue host: CRC sentinel, boot bookkeeping, READY, released-key timing/bounce/deadline, automatic rescue bypass, GPIO, eFuse PASS");
}
