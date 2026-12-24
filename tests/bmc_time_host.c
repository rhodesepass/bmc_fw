#define _DEFAULT_SOURCE
#define time fake_time
#define settimeofday fake_settimeofday
#include "../main/bmc_time.c"
#include <assert.h>

static esp_reset_reason_t reset_reason = ESP_RST_POWERON;
static time_t now = 1770000000;
static unsigned writes;
static uint8_t policy;
static bool namespace_exists;
static bool policy_exists;
static bool reject_open, reject_read, reject_write, reject_commit;
static unsigned policy_writes;

esp_reset_reason_t esp_reset_reason(void) { return reset_reason; }
uint32_t esp_random(void) { return 1234; }
int fake_settimeofday(const struct timeval *value, const struct timezone *zone)
{
    assert(!zone);
    now = value->tv_sec;
    ++writes;
    return 0;
}
time_t fake_time(time_t *out)
{
    if (out) *out = now;
    return now;
}
const char *esp_err_to_name(esp_err_t err) { return err == ESP_OK ? "OK" : "ERROR"; }
esp_err_t nvs_open(const char *name, int mode, nvs_handle_t *handle)
{
    assert(!strcmp(name, "bmc_time"));
    if (reject_open) return ESP_FAIL;
    if (mode == NVS_READONLY && !namespace_exists) return ESP_ERR_NVS_NOT_FOUND;
    if (mode == NVS_READWRITE) namespace_exists = true;
    *handle = mode;
    return ESP_OK;
}
esp_err_t nvs_get_u8(nvs_handle_t handle, const char *key, uint8_t *value)
{
    assert(handle == NVS_READONLY && !strcmp(key, "automatic"));
    if (reject_read) return ESP_FAIL;
    if (!policy_exists) return ESP_ERR_NVS_NOT_FOUND;
    *value = policy;
    return ESP_OK;
}
esp_err_t nvs_set_u8(nvs_handle_t handle, const char *key, uint8_t value)
{
    assert(handle == NVS_READWRITE && !strcmp(key, "automatic"));
    ++policy_writes;
    if (reject_write) return ESP_FAIL;
    if (!reject_commit) {
        policy = value;
        policy_exists = true;
    }
    return ESP_OK;
}
esp_err_t nvs_commit(nvs_handle_t handle)
{
    assert(handle == NVS_READWRITE);
    return reject_commit ? ESP_FAIL : ESP_OK;
}
void nvs_close(nvs_handle_t handle) { (void)handle; }

static void command(const char *request, esp_err_t expected, const char *expected_reply)
{
    char response[64];
    assert(bmc_time_command(request, response, sizeof(response)) == expected);
    if (expected_reply) assert(!strcmp(response, expected_reply));
}

static void test_policy_recovery(void)
{
    policy = 0;
    reject_read = true;
    bmc_time_init();
    reject_read = false;
    command("time-status", ESP_OK, "0 1 480 0 0");
    command("time-policy 1", ESP_OK, "applied");
    assert(policy == 1);
    bmc_time_init();
    command("time-status", ESP_OK, "0 1 480 0 0");

    policy = 0;
    reject_read = true;
    bmc_time_init();
    reject_read = false;
    reject_commit = true;
    command("time-policy 1", ESP_FAIL, "ERROR");
    assert(policy == 0);
    reject_commit = false;
    command("time-policy 1", ESP_OK, "applied");
    assert(policy == 1);
    unsigned saved = policy_writes;
    command("time-policy 1", ESP_OK, "applied");
    bmc_time_init();
    command("time-status", ESP_OK, "0 1 480 0 0");
    command("time-policy 1", ESP_OK, "applied");
    assert(policy_writes == saved);

    policy = 0;
    reject_open = true;
    bmc_time_init();
    command("time-policy 1", ESP_FAIL, "ERROR");
    reject_open = false;
    reject_write = true;
    command("time-policy 1", ESP_FAIL, "ERROR");
    assert(policy == 0);
    reject_write = false;
    command("time-policy 1", ESP_OK, "applied");
    assert(policy == 1);

    /* A failed commit may already have changed storage. Reassert the old value. */
    reject_commit = true;
    command("time-policy 0", ESP_FAIL, "ERROR");
    policy = 0;
    reject_commit = false;
    command("time-status", ESP_OK, "0 1 480 0 0");
    command("time-policy 1", ESP_OK, "applied");
    assert(policy == 1);

    policy = 2;
    bmc_time_init();
    command("time-status", ESP_OK, "0 1 480 0 0");
    command("time-policy 1", ESP_OK, "applied");
    assert(policy == 1);
    policy_exists = false;
    bmc_time_init();
    command("time-policy 1", ESP_OK, "applied");
    assert(policy_exists && policy == 1);
}

int main(void)
{
    bmc_time_init();
    command("time-status", ESP_OK, "0 1 480 0 0");
    namespace_exists = true;
    bmc_time_init();
    command("time-status", ESP_OK, "0 1 480 0 0");
    command("time 1770001000 -480", ESP_OK, "applied");
    command("time-status", ESP_OK, "1 1 -480 1234 1770001000");

    command("time-policy 0", ESP_OK, "applied");
    bmc_time_init();
    command("time-status", ESP_OK, "0 0 480 0 0");
    command("time 1770002000 480", ESP_OK, "disabled");
    assert(writes == 1);
    command("date 1770001000 -480", ESP_OK, "applied");
    command("time-status", ESP_OK, "1 0 -480 1234 1770001000");
    command("date 1770001000 841", ESP_ERR_INVALID_ARG, NULL);
    command("date 1770001000 -480 junk", ESP_ERR_INVALID_ARG, NULL);
    command("date 0 480", ESP_ERR_INVALID_ARG, NULL);
    assert(writes == 2);
    reject_commit = true;
    command("time-policy toggle", ESP_FAIL, NULL);
    command("time 1770002000 540", ESP_OK, "disabled");
    reject_commit = false;
    command("time-policy toggle", ESP_OK, "applied");
    command("time 1770002000 540", ESP_OK, "applied");
    reset_reason = ESP_RST_DEEPSLEEP;
    now += 60;
    bmc_time_init();
    command("time-status", ESP_OK, "1 1 540 2147484882 1770002060");
    reset_reason = ESP_RST_POWERON;
    bmc_time_init();
    command("time-status", ESP_OK, "0 1 480 0 0");
    assert(writes == 3);
    test_policy_recovery();
    assert(writes == 3);
    puts("automatic policy: read failures, write retries and retained clock passed");
    return 0;
}
