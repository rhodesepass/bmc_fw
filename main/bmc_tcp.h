#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

bool bmc_tcp_poll_fast(void);

void bmc_tcp_command(const char *cmd, char *reply, size_t cap, uint32_t epoch,
                     const char *lease, const char *local_ip);
