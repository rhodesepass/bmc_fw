#pragma once
#include <stdbool.h>
#include <stdlib.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <time.h>
#include <unistd.h>

typedef pthread_mutex_t *SemaphoreHandle_t;
static pthread_mutex_t host_lock = PTHREAD_MUTEX_INITIALIZER;
#define xSemaphoreCreateMutex() (&host_lock)
#define xSemaphoreTake(m, ticks) pthread_mutex_lock(m)
#define xSemaphoreGive(m) pthread_mutex_unlock(m)
#define pdPASS 1
#define pdMS_TO_TICKS(ms) (ms)
#define vTaskDelay(ms) usleep(1000 * (ms))
#define vTaskDelete(t) pthread_exit(NULL)
#define xTaskCreate(fn,name,size,arg,priority,task) start_thread(fn, arg)
struct task_start { void (*fn)(void *); void *arg; };
static void *thread_entry(void *arg)
{
    struct task_start start = *(struct task_start *)arg;
    free(arg);
    start.fn(start.arg);
    return NULL;
}
static int start_thread(void (*fn)(void *), void *arg)
{
    pthread_t thread;
    struct task_start *start = malloc(sizeof(*start));
    if (!start) return 0;
    *start = (struct task_start){fn, arg};
    if (pthread_create(&thread, NULL, thread_entry, start)) { free(start); return 0; }
    pthread_detach(thread);
    return pdPASS;
}
static unsigned esp_random(void) { static unsigned id; return id += 2; }
#ifdef TCP_HOST_EPOCH
#include <stdatomic.h>
extern atomic_uint host_epoch;
static bool bmc_link_session_valid(uint32_t epoch) { return epoch == host_epoch; }
#else
static bool bmc_link_session_valid(uint32_t epoch) { return epoch == 1; }
#endif
static int64_t esp_timer_get_time(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}
