#include "bmc_tcp.h"
#ifdef ESP_PLATFORM
#include "bmc_link.h"
#include "esp_random.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#else
#include "../tests/tcp_host.h"
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { LISTENERS = 2, STREAMS = 3, LIMIT = LISTENERS + STREAMS,
       READABLE = 1, WRITABLE = 2, HANGUP = 4, FAILED = 8, STALE = 16 };

struct stream {
    uint32_t epoch, id, request, parent;
    unsigned port;
    int fd, error;
    int64_t touched;
    bool pending, closing, listener;
    char address[145];
};

static SemaphoreHandle_t mutex;
static struct stream slots[LIMIT];
static bool collecting;

/* Both calls run in the control task. Don't let an idle UART delay every SPI read. */
static int64_t fast_until;

bool bmc_tcp_poll_fast(void)
{
    return esp_timer_get_time() < fast_until;
}

static int dial(struct stream *s)
{
    struct addrinfo hint = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM}, *addr;
    if (getaddrinfo(s->address, NULL, &hint, &addr)) return -1;
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) { freeaddrinfo(addr); return -1; }
    ((struct sockaddr_in *)addr->ai_addr)->sin_port = htons(s->port);
    int rc = -1;
    if (bmc_link_session_valid(s->epoch) && fcntl(fd, F_SETFL, O_NONBLOCK) == 0) {
        rc = connect(fd, addr->ai_addr, addr->ai_addrlen);
        if (rc < 0 && errno == EINPROGRESS) {
            fd_set set;
            FD_ZERO(&set);
            FD_SET(fd, &set);
            struct timeval timeout = {.tv_sec = 8};
            int error = 0;
            socklen_t size = sizeof(error);
            if (select(fd + 1, NULL, &set, NULL, &timeout) > 0 &&
                !getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) && !error) rc = 0;
        }
    }
    freeaddrinfo(addr);
    if (rc < 0) { close(fd); return -1; }
    return fd;
}

static struct stream *find_stream(uint32_t epoch, unsigned id)
{
    for (int i = 0; i < LIMIT; i++)
        if (slots[i].epoch == epoch && slots[i].id == id && id && !slots[i].closing)
            return &slots[i];
    return NULL;
}

static struct stream *available(bool listener)
{
    for (int i = listener ? 0 : LISTENERS; i < (listener ? LISTENERS : LIMIT); i++)
        if (!slots[i].id) return &slots[i];
    return NULL;
}

static void init_slot(struct stream *s, uint32_t epoch, uint32_t request, bool listener)
{
    static uint32_t serial;
    if (!serial) serial = esp_random();
    if (!++serial) ++serial;
    *s = (struct stream){.epoch = epoch, .id = serial, .request = request,
                         .fd = -1, .listener = listener, .touched = esp_timer_get_time()};
}

static int bind_listener(struct stream *s)
{
    struct sockaddr_in local = {.sin_family = AF_INET, .sin_port = htons(s->port)};
    if (inet_pton(AF_INET, s->address, &local.sin_addr) != 1 || !local.sin_addr.s_addr)
        return -EADDRNOTAVAIL;
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) return -errno;
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    if (fcntl(fd, F_SETFL, O_NONBLOCK) || bind(fd, (struct sockaddr *)&local, sizeof(local)) ||
        listen(fd, 1)) {
        int err = errno;
        close(fd);
        return -err;
    }
    return fd;
}

/* 占用槽位直到慢操作结束，防止旧任务覆盖同一位置的新连接。 */
static void setup(void *arg)
{
    struct stream *s = arg;
    /* 保留 Nagle。SPI 每次只写 84 字节，逐片立即发包会耗尽 Wi-Fi 发送缓冲。 */
    int fd = s->listener ? bind_listener(s) : dial(s);
    xSemaphoreTake(mutex, portMAX_DELAY);
    s->fd = fd;
    s->error = fd < 0 ? (s->listener ? -fd : ECONNREFUSED) : 0;
    s->pending = false;
    xSemaphoreGive(mutex);
    vTaskDelete(NULL);
}

/* close 可能等待 lwIP。由所有连接共用一个回收任务，不持锁等待。 */
static void collect(void *arg)
{
    (void)arg;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(40));
        xSemaphoreTake(mutex, portMAX_DELAY);
        bool used = false;
        for (int i = 0; i < LIMIT; ++i) {
            struct stream *s = &slots[i];
            if (!s->id) continue;
            used = true;
            if (s->pending) continue;
            int fd = -1;
            bool retire = s->closing || !bmc_link_session_valid(s->epoch) ||
                          esp_timer_get_time() - s->touched >= 30000000;
            if (retire) {
                s->closing = true;
                fd = s->fd;
            } else if (s->listener && s->fd >= 0 && !available(false)) {
                /* backlog 不能限制活动连接数。满载时避免让新客户端一直等待。 */
                fd = accept(s->fd, NULL, NULL);
            }
            if (fd >= 0) {
                xSemaphoreGive(mutex);
                close(fd);
                xSemaphoreTake(mutex, portMAX_DELAY);
            }
            if (retire) s->id = 0;
        }
        if (!used) collecting = false;
        xSemaphoreGive(mutex);
        if (!used) break;
    }
    vTaskDelete(NULL);
}

static int start(const char *args, char *reply, size_t cap, uint32_t epoch, const char *lease,
                 const char *ip, bool listener, bool legacy)
{
    if (strncmp(args, lease, 32) || args[32] != ' ') return EACCES;
    args += 33;
    char tail, host[145];
    unsigned port, request = 0;
    if (listener) {
        if (sscanf(args, "%8x %u%c", &request, &port, &tail) != 2 || !request) return EINVAL;
        if (port == 80) return EADDRINUSE;
        snprintf(host, sizeof(host), "%s", ip);
    } else if (sscanf(args, "%u %144s%c", &port, host, &tail) != 2 ||
               strspn(host, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") != strlen(host))
        return EINVAL;
    if (!port || port > 65535) return EINVAL;
    for (int i = 0; i < LIMIT; ++i) {
        struct stream *other = &slots[i];
        if (!other->id || other->epoch != epoch || other->closing) continue;
        if (legacy) return EBUSY;
        if (listener && other->listener && other->port == port) {
            if (other->request != request) return EADDRINUSE;
            snprintf(reply, cap, "tcp %08x", (unsigned)other->id);
            return 0;
        }
    }
    struct stream *s = available(listener);
    if (!s) return EMFILE;
    if (!collecting) {
        if (xTaskCreate(collect, "tcp_gc", 3072, NULL, 3, NULL) != pdPASS) return ENOMEM;
        collecting = true;
    }
    init_slot(s, epoch, request, listener);
    s->port = port;
    strcpy(s->address, host);
    s->pending = true;
    if (xTaskCreate(setup, "tcp_setup", 4096, s, 4, NULL) != pdPASS) {
        s->id = 0;
        return ENOMEM;
    }
    snprintf(reply, cap, "tcp %08x", (unsigned)s->id);
    return 0;
}

static int take_client(struct stream *parent, unsigned request, char *reply, size_t cap)
{
    if (!parent->listener || !request) return EINVAL;
    struct stream *s = NULL;
    for (int i = LISTENERS; i < LIMIT; ++i) {
        struct stream *item = &slots[i];
        if (item->id && !item->closing && item->parent == parent->id &&
            item->epoch == parent->epoch && item->request == request) s = item;
    }
    if (!s) {
        s = available(false);
        if (!s) return EMFILE;
        struct sockaddr_in addr;
        socklen_t len = sizeof(addr);
        int fd = accept(parent->fd, (struct sockaddr *)&addr, &len);
        if (fd < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK) return errno;
            snprintf(reply, cap, "wait");
            return 0;
        }
        init_slot(s, parent->epoch, request, false);
        s->fd = fd;
        if (fcntl(fd, F_SETFL, O_NONBLOCK) ||
            !inet_ntop(AF_INET, &addr.sin_addr, s->address, sizeof(s->address))) {
            s->closing = true;
            return EIO;
        }
        s->port = ntohs(addr.sin_port);
        s->parent = parent->id;
    }
    snprintf(reply, cap, "peer %08x %s %u", (unsigned)s->id, s->address, s->port);
    return 0;
}

static int poll_streams(const char *args, char *reply, size_t cap, uint32_t epoch)
{
    struct stream *items[LIMIT];
    unsigned events[LIMIT];
    fd_set rd, wr, ex;
    FD_ZERO(&rd);
    FD_ZERO(&wr);
    FD_ZERO(&ex);
    int count = 0, max_fd = -1;
    while (*args) {
        int skip = 0;
        unsigned id, mask;
        if (count == LIMIT || sscanf(args, "%8x/%1x%n", &id, &mask, &skip) != 2 ||
            skip != 10 || mask > 3 || (args[skip] && args[skip] != ' ')) return EINVAL;
        args += skip;
        if (*args) ++args;
        struct stream *s = items[count] = find_stream(epoch, id);
        events[count++] = mask;
        if (!s) continue;
        s->touched = esp_timer_get_time();
        if (s->fd < 0) continue;
        if (mask & READABLE) FD_SET(s->fd, &rd);
        if ((mask & WRITABLE) && !s->listener) FD_SET(s->fd, &wr);
        FD_SET(s->fd, &ex);
        if (s->fd > max_fd) max_fd = s->fd;
    }
    if (!count || cap < 6 + 3u * count) return EINVAL;
    struct timeval tv = {0};
    if (max_fd >= 0 && select(max_fd + 1, &rd, &wr, &ex, &tv) < 0) return EIO;
    int at = snprintf(reply, cap, "poll");
    for (int i = 0; i < count; ++i) {
        struct stream *s = items[i];
        unsigned result = !s ? STALE : s->error ? FAILED : 0;
        if (s && s->fd >= 0) {
            if (FD_ISSET(s->fd, &ex)) result |= FAILED;
            if (FD_ISSET(s->fd, &wr)) result |= events[i] & WRITABLE;
            if (FD_ISSET(s->fd, &rd) && (events[i] & READABLE)) {
                if (s->listener) {
                    if (available(false)) result |= READABLE;
                } else {
                    char byte;
                    int n = recv(s->fd, &byte, 1, MSG_PEEK);
                    if (n > 0) result |= READABLE;
                    else if (!n) result |= HANGUP;
                    else if (errno != EAGAIN && errno != EWOULDBLOCK) result |= FAILED;
                }
            }
        }
        at += snprintf(reply + at, cap - at, " %02x", result);
    }
    return 0;
}

static int transfer(const char *cmd, char *reply, size_t cap, uint32_t epoch)
{
    unsigned id;
    int skip = 0;
    if (sscanf(cmd, "%8x %n", &id, &skip) != 1 || skip != 9) return EINVAL;
    struct stream *s = find_stream(epoch, id);
    if (!s) return ENOENT;
    cmd += skip;
    s->touched = esp_timer_get_time();
    if (!strcmp(cmd, "close")) {
        s->closing = true;
        snprintf(reply, cap, "ok");
        return 0;
    }
    if (s->error) return s->error;
    if (s->pending) { snprintf(reply, cap, "wait"); return 0; }
    if (!strcmp(cmd, "status")) { snprintf(reply, cap, "ok"); return 0; }
    unsigned request;
    char tail;
    if (sscanf(cmd, "accept %8x%c", &request, &tail) == 1)
        return take_client(s, request, reply, cap);
    if (s->listener) return EINVAL;
    if (!strcmp(cmd, "names")) {
        struct sockaddr_in local, peer;
        char a[16], b[16];
        socklen_t len = sizeof(local);
        if (getsockname(s->fd, (struct sockaddr *)&local, &len) ||
            getpeername(s->fd, (struct sockaddr *)&peer, &len) ||
            !inet_ntop(AF_INET, &local.sin_addr, a, sizeof(a)) ||
            !inet_ntop(AF_INET, &peer.sin_addr, b, sizeof(b))) return EIO;
        snprintf(reply, cap, "names %s %u %s %u", a, (unsigned)ntohs(local.sin_port),
                 b, (unsigned)ntohs(peer.sin_port));
        return 0;
    }
    static const char digits[] = "0123456789abcdef";
    int n;
    if (!strncmp(cmd, "send ", 5)) {
        uint8_t buf[84];
        const char *hex = cmd + 5;
        size_t len = strlen(hex);
        if (!len || len > 2 * sizeof(buf) || len % 2) return EINVAL;
        for (size_t i = 0; i < len; i += 2) {
            const char *a = strchr(digits, hex[i]), *b = strchr(digits, hex[i+1]);
            if (!a || !b) return EINVAL;
            buf[i/2] = ((a - digits) << 4) | (b - digits);
        }
#ifdef ESP_PLATFORM
        /* 需保留连续内存接收 ACK 和发送已排队的数据，否则所有流都可能停住。 */
        if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < 8192 ||
            heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < 2048) {
            snprintf(reply, cap, "wait");
            return 0;
        }
#endif
        n = send(s->fd, buf, len / 2, 0);
        if (n >= 0) snprintf(reply, cap, "sent %d", n);
    } else if (!strncmp(cmd, "pull ", 5)) {
        unsigned count;
        if (sscanf(cmd + 5, "%u", &count) != 1 || !count || count > 1920 || cap < count + 3)
            return EINVAL;
        n = recv(s->fd, reply + 3, count, 0);
        if (n > 0) {
            reply[0] = '@';
            reply[1] = n & 255;
            reply[2] = n >> 8;
        } else if (!n) snprintf(reply, cap, "eof");
    } else if (!strncmp(cmd, "recv ", 5)) {
        unsigned count;
        if (sscanf(cmd + 5, "%u", &count) != 1 || !count || count > 500 || cap < 2 * count + 6)
            return EINVAL;
        /* 从后向前编码，复用 SPI 回复缓冲，避免在 BMC 栈上再分配一帧。 */
        n = recv(s->fd, reply + 5, count, 0);
        if (n > 0) {
            memcpy(reply, "data ", 5);
            for (int i = n - 1; i >= 0; --i) {
                unsigned char v = reply[5 + i];
                reply[5 + 2*i] = digits[v >> 4];
                reply[6 + 2*i] = digits[v & 15];
            }
            reply[5 + 2*n] = 0;
        } else if (!n) snprintf(reply, cap, "eof");
    } else return EINVAL;
    if (n < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK) return EIO;
        snprintf(reply, cap, "wait");
    }
    return 0;
}

/* 协议沿用 Linux errno 数值，不能直接返回 Newlib 的网络错误码。 */
static int wire_error(int error)
{
    switch (error) {
    case EADDRINUSE: return 98;
    case EADDRNOTAVAIL: return 99;
    case ENETDOWN: return 100;
    case ECONNRESET: return 104;
    case ENOTCONN: return 107;
    case ETIMEDOUT: return 110;
    case ECONNREFUSED: return 111;
    case ENOBUFS: return 105;
    default: return error > 0 && error < 35 ? error : EIO;
    }
}

void bmc_tcp_command(const char *cmd, char *reply, size_t cap, uint32_t epoch,
                     const char *lease, const char *local_ip)
{
    if (!strcmp(cmd, "caps")) {
        snprintf(reply, cap, "caps 3 %d %d", LISTENERS, STREAMS);
        return;
    }
    if (strncmp(cmd, "poll ", 5)) fast_until = esp_timer_get_time() + 250000;
    if (!mutex) mutex = xSemaphoreCreateMutex();
    int error = ENOMEM;
    if (mutex) {
        xSemaphoreTake(mutex, portMAX_DELAY);
        if (strlen(lease) != 32) error = EACCES;
        else if (!strncmp(cmd, "open ", 5) || !strncmp(cmd, "dial ", 5))
            error = start(cmd + 5, reply, cap, epoch, lease, local_ip, false, *cmd == 'o');
        else if (!strncmp(cmd, "listen ", 7))
            error = start(cmd + 7, reply, cap, epoch, lease, local_ip, true, false);
        else if (!strncmp(cmd, "poll ", 5))
            error = poll_streams(cmd + 5, reply, cap, epoch);
        else error = transfer(cmd, reply, cap, epoch);
        xSemaphoreGive(mutex);
    }
    if (error) snprintf(reply, cap, "error %d", wire_error(error));
    else if (!strncmp(cmd, "poll ", 5) && strspn(reply + 4, " 0") != strlen(reply + 4))
        fast_until = esp_timer_get_time() + 250000;
}
