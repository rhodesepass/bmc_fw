#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef struct {
    esp_err_t (*uart_write)(uint32_t connection_id, const uint8_t *data, size_t len);
    esp_err_t (*command)(uint32_t connection_id, const char *request, char *response, size_t capacity);
} ble_debug_callbacks_t;

/* Initialize NVS before this function. Callbacks run on a dedicated worker task. */
esp_err_t ble_debug_init(const ble_debug_callbacks_t *callbacks);
esp_err_t ble_debug_hci_request(void);
esp_err_t ble_debug_stop(void);
esp_err_t ble_debug_adv_command(const char *request, char *response, size_t capacity);
unsigned ble_debug_radio_flags(void);
void ble_debug_poll_advertising(bool ap_active);
void ble_debug_poll_pass(bool app_ready, bool high_throughput_busy);
void ble_debug_pocket_pulse(bool (*abort_requested)(void));
void ble_debug_poll_security(void);
void ble_debug_note_rescue_key(void);
void ble_debug_disconnect_current(void);
esp_err_t ble_debug_publish_uart(const uint8_t *data, size_t len);
esp_err_t ble_debug_publish_log(const uint8_t *data, size_t len);
bool ble_debug_connected(void);
uint32_t ble_debug_connection_id(void);
esp_err_t ble_display_input(const char *command, uint32_t owner, char *reply, size_t capacity);
bool ble_debug_uart_subscribed(void);
bool ble_debug_log_subscribed(void);
uint16_t ble_debug_mtu(void);
uint32_t ble_debug_dropped(void);
