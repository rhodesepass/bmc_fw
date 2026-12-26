#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { BMC_OP_HCI = 10, BMC_HCI_HEADER = 12, BMC_HCI_MAX = BMC_HCI_HEADER + 1029 };

/* SPI operations run under the debug control lock. The exchange is in-place. */
size_t bmc_hci_exchange(uint8_t *payload, size_t length, uint64_t now_ms);
void bmc_hci_cancel(void);
bool bmc_hci_active(void);

/* Runs on the NimBLE event task after local GAP procedures have stopped. */
void bmc_hci_run(bool ready);
