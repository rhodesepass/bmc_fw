#pragma once

#include <stdint.h>

enum {
    BMC_KEY_BOOT_MS = 1000,
    BMC_KEY_RESCUE_MS = 5000,
    BMC_KEY_DEBOUNCE_MS = 40,
};

enum bmc_button_action {
    BMC_BUTTON_NONE, BMC_BUTTON_BOOT, BMC_BUTTON_CUT, BMC_BUTTON_RESCUE,
};
