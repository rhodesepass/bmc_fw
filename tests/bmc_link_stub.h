#pragma once
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "../main/app_ota_wire.h"
typedef int esp_err_t;
#define ESP_OK 0
#define pdTRUE 1
#define ESP_FAIL -1
#define ESP_ERR_INVALID_ARG 1
#define ESP_ERR_INVALID_STATE 2
#define ESP_ERR_NO_MEM 3
#define ESP_ERR_INVALID_SIZE 4
#define ESP_ERR_INVALID_CRC 5
#define ESP_ERR_TIMEOUT 0x107
#define ESP_ERR_NVS_NOT_FOUND 0x1102
#define NVS_READWRITE 1
#define ESP_MAC_BT 2
typedef unsigned nvs_handle_t;
static char stored_ap_key[17], staged_ap_key[17];
static unsigned ap_key_commits;
static inline esp_err_t esp_read_mac(uint8_t *mac, int type) {
    assert(type == ESP_MAC_BT);
    memcpy(mac, "\x02\x23\x45\x67\x89\xab", 6);
    return ESP_OK;
}
static inline esp_err_t nvs_open(const char *name, int mode, nvs_handle_t *h) {
    assert(!strcmp(name, "bmc_wifi") && mode == NVS_READWRITE); *h=1; return ESP_OK;
}
static inline esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *dst, size_t *size) {
    assert(h==1 && !strcmp(key,"owned_ap_key") && *size>=sizeof(stored_ap_key));
    if (!*stored_ap_key) return ESP_ERR_NVS_NOT_FOUND;
    memcpy(dst,stored_ap_key,sizeof(stored_ap_key)); *size=sizeof(stored_ap_key); return ESP_OK;
}
static inline esp_err_t nvs_set_str(nvs_handle_t h, const char *key, const char *value) {
    assert(h==1 && !strcmp(key,"owned_ap_key") && strlen(value)==16);
    memcpy(staged_ap_key,value,17); return ESP_OK;
}
static inline esp_err_t nvs_commit(nvs_handle_t h) {
    assert(h==1); memcpy(stored_ap_key,staged_ap_key,17); ap_key_commits++; return ESP_OK;
}
static inline void nvs_close(nvs_handle_t h) { assert(h==1); }
#define ESP_EVENT_ANY_ID -1
#define WIFI_EVENT 1
#define IP_EVENT 2
#define WIFI_EVENT_STA_START 1
#define WIFI_EVENT_STA_DISCONNECTED 2
#define WIFI_EVENT_AP_START 3
#define WIFI_EVENT_SCAN_DONE 5
#define WIFI_EVENT_STA_CONNECTED 6
typedef struct { uint8_t reason; int8_t rssi; } wifi_event_sta_disconnected_t;
#define WIFI_SCAN_TYPE_ACTIVE 0
#define WIFI_ALL_CHANNEL_SCAN 1
#define WIFI_CONNECT_AP_BY_SIGNAL 0
#define WIFI_SECOND_CHAN_ABOVE 1
#define WIFI_SECOND_CHAN_BELOW 2
#define IP_EVENT_STA_GOT_IP 4
#define WIFI_STORAGE_RAM 0
#define WIFI_MODE_AP 1
#define WIFI_MODE_STA 2
#define WIFI_IF_AP 1
#define WIFI_IF_STA 2
#define WIFI_BW20 1
#define WIFI_PS_NONE 0
#define WIFI_AUTH_WPA2_PSK 3
#define WIFI_AUTH_OPEN 0
#define HTTP_GET 1
#define HTTP_POST 2
#define HTTP_OPTIONS 3
#define HTTP_PUT 4
#define HTTP_DELETE 5
#define HTTPD_SOCK_ERR_TIMEOUT -3
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(p) ((void)(p))
#define portEXIT_CRITICAL(p) ((void)(p))
#define portMAX_DELAY 1000
#define pdMS_TO_TICKS(n) (n)
#define IPSTR "%u.%u.%u.%u"
#define IP2STR(p) 192u, 168u, 4u, ((p)->addr ? 1u : 0u)
typedef int portMUX_TYPE;
typedef int *SemaphoreHandle_t;
typedef unsigned TickType_t;
typedef int esp_event_base_t;
typedef int esp_event_handler_instance_t;
typedef struct { uint32_t addr; } ip4_addr_t;
typedef struct { ip4_addr_t ip; } esp_netif_ip_info_t;
typedef struct { esp_netif_ip_info_t ip_info; } ip_event_got_ip_t;
typedef struct { int unused; } esp_netif_t;
typedef struct { unsigned status, number; } wifi_event_sta_scan_done_t;
typedef struct {
    unsigned channel, scan_type;
    bool show_hidden;
    struct { struct { unsigned min, max; } active; unsigned passive; } scan_time;
} wifi_scan_config_t;
typedef struct { uint8_t primary, second; int8_t rssi; } wifi_ap_record_t;
esp_err_t esp_wifi_scan_start(const wifi_scan_config_t *config, bool block);
esp_err_t esp_wifi_scan_get_ap_record(wifi_ap_record_t *ap);
esp_err_t esp_wifi_scan_stop(void);
esp_err_t esp_wifi_clear_ap_list(void);
typedef struct { int static_rx_buf_num, dynamic_rx_buf_num, dynamic_tx_buf_num, ampdu_rx_enable, ampdu_tx_enable; } wifi_init_config_t;
#define WIFI_INIT_CONFIG_DEFAULT() {0}
#define ESP_LOGW(tag, ...) ((void)0)
typedef union {
    struct { uint8_t ssid[32], password[64]; int scan_method, sort_method; uint8_t failure_retry_cnt; struct { int authmode; } threshold; } sta;
    struct { uint8_t ssid[32], password[64]; unsigned ssid_len, authmode, max_connection, channel; } ap;
} wifi_config_t;
typedef struct { const char *uri; size_t content_len; const uint8_t *body; size_t offset, cutoff, chunk_limit, expire_after; const char *auth, *origin, *request_method, *content_type; int expire_on_recv, method; char response[32768], status[64], wire[32768], cors[128], cors_methods[32], cors_headers[64]; size_t response_len, wire_len, send_limit, send_fail_after; } httpd_req_t;
typedef void *httpd_handle_t;
typedef struct { int stack_size, max_open_sockets, max_uri_handlers; bool lru_purge_enable; int recv_wait_timeout, send_wait_timeout; esp_err_t (*open_fn)(httpd_handle_t, int); } httpd_config_t;
#define HTTPD_DEFAULT_CONFIG() {0}
typedef struct { const char *uri; int method; esp_err_t (*handler)(httpd_req_t *); } httpd_uri_t;
static unsigned clock_ticks, init_calls, netif_init_calls, netif_created, netif_destroyed, connect_calls, control_calls, submit_calls;
static bool power_enabled = true, power_lock_held, expire_at_control;
static int init_error, http_error, submit_error, fake_error, socket_option_error;
static unsigned socket_option_calls;
static esp_err_t (*session_open)(httpd_handle_t, int);
static bool ack_enabled = true;
static uint32_t ack_stop_seq, reject_seq;
static size_t max_allocation, live_allocations;
static esp_netif_t fake_netif;
static uint32_t fake_ip;
static app_ota_status_t fake_status;
static uint8_t submitted[APP_OTA_SIZE];
void bmc_link_invalidate(void);
bool bmc_link_session_valid(uint32_t epoch);
static inline SemaphoreHandle_t xSemaphoreCreateMutex(void) { static int mutex; return &mutex; }
static inline int xSemaphoreTake(SemaphoreHandle_t p, int timeout) { (void)p; (void)timeout; return 1; }
static inline int xSemaphoreGive(SemaphoreHandle_t p) { (void)p; return 1; }
static inline TickType_t xTaskGetTickCount(void) { return clock_ticks; }
static inline void vTaskDelay(unsigned n) { clock_ticks += n; }
static inline esp_err_t esp_wifi_connect(void) { ++connect_calls; return ESP_OK; }
static inline esp_err_t esp_netif_init(void) { ++netif_init_calls; return ESP_OK; }
static inline esp_err_t esp_event_loop_create_default(void) { return ESP_OK; }
static inline esp_netif_t *esp_netif_create_default_wifi_sta(void) { ++netif_created; return &fake_netif; }
static inline esp_netif_t *esp_netif_create_default_wifi_ap(void) { ++netif_created; return &fake_netif; }
static inline void esp_netif_destroy_default_wifi(esp_netif_t *netif) { (void)netif; ++netif_destroyed; }
static inline esp_err_t esp_wifi_init(const wifi_init_config_t *config) { (void)config; ++init_calls; return init_error; }
static inline esp_err_t esp_wifi_deinit(void) { return ESP_OK; }
static inline esp_err_t esp_wifi_set_storage(int n) { (void)n; return ESP_OK; }
static inline esp_err_t esp_event_handler_instance_register(int base, int id, void (*handler)(void *,int,int,void *), void *arg, int *instance) { (void)base;(void)id;(void)handler;(void)arg;*instance=1;return ESP_OK; }
static inline esp_err_t esp_event_handler_instance_unregister(int base,int id,int instance) { (void)base;(void)id;(void)instance;return ESP_OK; }
static inline esp_err_t esp_wifi_set_mode(int mode) { (void)mode; return ESP_OK; }
static unsigned ap_bandwidth_calls;
static esp_err_t ap_bandwidth_error;
static unsigned ap_rate_calls;
static esp_err_t ap_rate_error;
static inline esp_err_t esp_wifi_config_11b_rate(int iface, bool disable)
{
    assert(iface == WIFI_IF_AP && disable);
    ++ap_rate_calls;
    return ap_rate_error;
}
static inline esp_err_t esp_wifi_set_bandwidth(int iface, int bandwidth)
{
    assert(iface == WIFI_IF_AP && bandwidth == WIFI_BW20);
    ++ap_bandwidth_calls;
    return ap_bandwidth_error;
}
static unsigned ap_channel, ap_limit;
static inline esp_err_t esp_wifi_set_config(int mode,const wifi_config_t *config) {
    if (mode == WIFI_IF_AP) {
        ap_channel = config->ap.channel;
        ap_limit = config->ap.max_connection;
    }
    else {
        assert(config->sta.scan_method == WIFI_ALL_CHANNEL_SCAN);
        assert(config->sta.sort_method == WIFI_CONNECT_AP_BY_SIGNAL && config->sta.failure_retry_cnt == 2);
    }
    return ESP_OK;
}
static inline esp_err_t esp_wifi_start(void) { assert(power_enabled && power_lock_held); return ESP_OK; }
static inline esp_err_t esp_wifi_stop(void) { assert(power_lock_held); return ESP_OK; }
static inline esp_err_t esp_wifi_set_ps(int mode) { (void)mode; return ESP_OK; }
static inline esp_err_t esp_netif_get_ip_info(esp_netif_t *netif,esp_netif_ip_info_t *info) { (void)netif;info->ip.addr=fake_ip;return ESP_OK; }
static inline void esp_fill_random(void *buffer,size_t length) { static unsigned seed; memset(buffer, ++seed, length); }
static inline esp_err_t httpd_start(httpd_handle_t *server,const httpd_config_t *config) { session_open=config->open_fn;*server=(void *)1;return http_error; }
static inline esp_err_t httpd_stop(httpd_handle_t server) { (void)server;return ESP_OK; }
static inline esp_err_t httpd_register_uri_handler(httpd_handle_t server,const httpd_uri_t *uri) { (void)server;(void)uri;return ESP_OK; }
static inline esp_err_t httpd_resp_set_status(httpd_req_t *r,const char *status) { snprintf(r->status,sizeof(r->status),"%s",status);return ESP_OK; }
static inline esp_err_t httpd_resp_set_type(httpd_req_t *r,const char *type) { (void)r;(void)type;return ESP_OK; }
static inline esp_err_t httpd_resp_set_hdr(httpd_req_t *r,const char *key,const char *value) {
    if(!strcmp(key,"Access-Control-Allow-Origin"))snprintf(r->cors,sizeof(r->cors),"%s",value);
    if(!strcmp(key,"Access-Control-Allow-Methods"))snprintf(r->cors_methods,sizeof(r->cors_methods),"%s",value);
    if(!strcmp(key,"Access-Control-Allow-Headers"))snprintf(r->cors_headers,sizeof(r->cors_headers),"%s",value);
    return ESP_OK;
}
static inline esp_err_t httpd_resp_send(httpd_req_t *r,const char *data,size_t length) {
    if(!strcmp(r->uri,"/v1/files/batch") && !r->status[0])assert(r->offset==r->content_len);
    assert(length < sizeof(r->response));memcpy(r->response,data,length);r->response[length]=0;r->response_len=length;return ESP_OK;
}
static inline esp_err_t httpd_resp_sendstr(httpd_req_t *r,const char *data) { return httpd_resp_send(r,data,strlen(data)); }
static inline esp_err_t httpd_resp_send_chunk(httpd_req_t *r,const char *data,size_t length) {
    if(!strcmp(r->uri,"/v1/files/batch") && !r->status[0])assert(r->offset==r->content_len);
    if(!strcmp(r->uri,"/v1/files/batch") && r->content_len>=36) {
        size_t header=2+2*(r->body[0]+((unsigned)r->body[1]<<8));
        if(header+8<=r->content_len && r->body[header+6]==3 && !r->body[header+7])
            assert(r->offset==r->content_len);
    }
    assert(r->response_len+length < sizeof(r->response));
    if(length)memcpy(r->response+r->response_len,data,length);
    r->response_len+=length;r->response[r->response_len]=0;return ESP_OK;
}
static int (*send_hook)(httpd_req_t *);
static inline int httpd_send(httpd_req_t *r,const char *data,size_t length) {
    assert(r->offset==r->content_len);
    if(send_hook) { int injected=send_hook(r); if(injected)return injected; }
    if(r->send_fail_after && r->wire_len>=r->send_fail_after){errno=ECONNRESET;return -1;}
    if(r->send_limit && length>r->send_limit)length=r->send_limit;
    if(r->send_fail_after && length>r->send_fail_after-r->wire_len)length=r->send_fail_after-r->wire_len;
    assert(r->wire_len+length<sizeof(r->wire));
    memcpy(r->wire+r->wire_len,data,length);r->wire_len+=length;r->wire[r->wire_len]=0;
    return (int)length;
}
static inline const char *request_header(httpd_req_t *r,const char *key) {
    if (!strcmp(key, "Content-Type")) return r->content_type;
    return !strcmp(key,"Origin") ? r->origin : !strcmp(key,"Access-Control-Request-Method") ? r->request_method : r->auth;
}
static inline size_t httpd_req_get_hdr_value_len(httpd_req_t *r,const char *key) { const char *value=request_header(r,key);return value ? strlen(value) : 0; }
static inline esp_err_t httpd_req_get_hdr_value_str(httpd_req_t *r,const char *key,char *out,size_t n) { const char *value=request_header(r,key);if(!value || strlen(value)>=n)return ESP_FAIL;snprintf(out,n,"%s",value);return ESP_OK; }
static int (*recv_hook)(httpd_req_t *);
static const uint8_t *fake_stream_in;
static size_t fake_stream_in_len, fake_stream_in_pos, fake_stream_chunk;
static uint8_t fake_stream_out[64];
static size_t fake_stream_out_len;
static inline int stream_sock_open(httpd_req_t *r) { (void)r; return 42; }
static inline int stream_sock_recv(httpd_req_t *r, int fd, uint8_t *out, size_t limit,
                                   uint32_t epoch, uint32_t d1s_session, bool *saw_eof)
{
    (void)r; (void)fd;
    uint32_t bmc_files_stream_session(void);
    if (!bmc_link_session_valid(epoch) || bmc_files_stream_session() != d1s_session) return -1;
    if (fake_stream_in_pos >= fake_stream_in_len) { *saw_eof = true; return 0; }
    size_t n = fake_stream_in_len - fake_stream_in_pos;
    if (n > limit) n = limit;
    if (fake_stream_chunk && n > fake_stream_chunk) n = fake_stream_chunk;
    memcpy(out, fake_stream_in + fake_stream_in_pos, n);
    fake_stream_in_pos += n;
    if (fake_stream_in_pos >= fake_stream_in_len && !fake_stream_chunk) *saw_eof = true;
    return (int)n;
}
static inline bool stream_sock_send(httpd_req_t *r, int fd, const uint8_t *data, size_t len)
{
    (void)r; (void)fd;
    assert(fake_stream_out_len + len <= sizeof(fake_stream_out));
    memcpy(fake_stream_out + fake_stream_out_len, data, len);
    fake_stream_out_len += len;
    return true;
}
static inline int httpd_req_recv(httpd_req_t *r,char *out,size_t n) {
    if(recv_hook) { int injected=recv_hook(r); if(injected)return injected; }
    if(r->cutoff && r->offset>=r->cutoff) {errno=EAGAIN;return -1;}
    if(n>r->content_len-r->offset)n=r->content_len-r->offset;
    if(r->cutoff && n>r->cutoff-r->offset)n=r->cutoff-r->offset;
    if(r->chunk_limit && n>r->chunk_limit)n=r->chunk_limit;
    memcpy(out,r->body+r->offset,n);r->offset+=n;
    if(r->expire_on_recv || (r->expire_after && r->offset>=r->expire_after))bmc_link_invalidate();
    return n;
}
esp_err_t bmc_debug_link_command(const char *command,char *response,size_t capacity,uint32_t epoch);

#define MALLOC_CAP_INTERNAL 1
#define MALLOC_CAP_8BIT 2
#define MALLOC_CAP_RTCRAM 4
static bool fail_reserve, fail_large_reserve, fail_transient;
static void *reserved_window, *second_reserved;
static unsigned window_allocations, window_frees, pipe_allocations, pipe_frees;
static inline void *heap_caps_malloc(size_t size, unsigned caps)
{
    if (caps == (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)) {
        assert(!second_reserved && size > 0 && size <= 384 + 7168 + 8);
        if (fail_transient) return NULL;
        ++pipe_allocations;
        return second_reserved = malloc(size);
    }
    assert(!reserved_window && size == 7560 && caps == (MALLOC_CAP_RTCRAM | MALLOC_CAP_8BIT));
    if (fail_large_reserve || fail_reserve) return NULL;
    ++window_allocations;
    return reserved_window = malloc(size);
}
static inline void *heap_caps_malloc_prefer(size_t size, size_t count, ...)
{
    va_list caps;
    va_start(caps, count);
    assert(count == 2 && va_arg(caps, int) == (MALLOC_CAP_RTCRAM | MALLOC_CAP_8BIT));
    assert(va_arg(caps, int) == (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    va_end(caps);
    assert(!reserved_window && size == 4424);
    if (fail_reserve) return NULL;
    ++window_allocations;
    return reserved_window = malloc(size);
}
static inline void heap_caps_free(void *data)
{
    if (!data) return;
    if (data == second_reserved) {
        free(data);
        second_reserved = NULL;
        ++pipe_frees;
        return;
    }
    assert(data == reserved_window);
    free(data);
    reserved_window = NULL;
    ++window_frees;
}
static inline size_t heap_caps_get_free_size(unsigned caps) { assert(caps == 3); return 65536; }
static inline size_t heap_caps_get_largest_free_block(unsigned caps) { assert(caps == 3); return 32768; }

#define IPPROTO_TCP 6
#define TCP_NODELAY 1
static inline int setsockopt(int socket_fd, int level, int option, const void *value, size_t length)
{
    assert(socket_fd == 42 && level == IPPROTO_TCP && option == TCP_NODELAY);
    assert(length == sizeof(int) && *(const int *)value == 0);
    ++socket_option_calls;
    return socket_option_error;
}

static inline void *tracked_malloc(size_t length)
{
    if(length>max_allocation)max_allocation=length;
    if(fail_transient)return NULL;
    void *result=malloc(length);if(result)++live_allocations;return result;
}
static inline void tracked_free(void *memory) { if(memory)--live_allocations;free(memory); }
static inline uint32_t esp_rom_crc32_le(uint32_t crc,const uint8_t *data,uint32_t length)
{
    crc=~crc;
    for(uint32_t i=0;i<length;++i) {
        crc^=data[i];
        for(unsigned bit=0;bit<8;++bit)crc=(crc>>1)^((crc&1)?0xedb88320u:0);
    }
    return ~crc;
}
