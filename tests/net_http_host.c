#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#define portMUX_TYPE int
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(x) ((void)(x))
#define portEXIT_CRITICAL(x) ((void)(x))
#define vTaskDelete(x) ((void)0)
#define xTaskCreate(fn,n,size,ptr,prio,task) (queued = ptr, 1)
#define pdPASS 1
#define bmc_files_stream_session() 0
static void *queued;
static uint32_t current = 1;
static bool bmc_link_session_valid(uint32_t epoch) { return epoch == current; }
#include "http_under_test.h"

#ifndef TEST_EPNETWORK
int main(void)
{
    char reply[64];
    const char *get = "net-get http://sim.invalid";
#define call(s) bmc_net_http_command((s), reply, sizeof(reply), true, current)
    call(get);
    assert(!strcmp(reply, "ok"));
    void *old = queued;
    call("net-release");
    call("net-result");
    assert(!strcmp(reply, "error 2") && !job && draining == 1);
    ++current;
    call(get);
    assert(!strcmp(reply, "ok") && job == queued && queued != old);
    request_task(old);
    assert(!draining && job == queued && job->pending);
    request_task(queued);
    call("net-result");
    assert(!strcmp(reply, "http 200 0 0"));
    call("net-release");
    assert(!job);
    call(get);
    old = queued;
    call("net-release");
    call(get);
    call("net-release");
    call(get);
    assert(!strcmp(reply, "error 16") && draining == 2 && !job);
    request_task(queued);
    request_task(old);
    assert(!draining && !job);
    puts("release -> replace -> late completion preserved new slot; bounded drain passed");
}
#endif
