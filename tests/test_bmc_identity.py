import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


@unittest.skipUnless(shutil.which('cc'), 'host compiler unavailable')
class IdentityTests(unittest.TestCase):
    def test_actual_ble_identity_json(self):
        source = (Path(__file__).parents[1] / 'main/bmc_debug.c').read_text()
        start = source.index('static bool escape_identity(')
        end = source.index('    if (sleep_preparing', start)
        actual = source[start:end] + '    (void)ble_owner; (void)pass_owner; return ESP_ERR_INVALID_ARG;\n}\n'
        harness = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_ERR_INVALID_SIZE 1
#define ESP_ERR_INVALID_ARG 2
#define ESP_MAC_BT 1
#define EPASS_PLATFORM "srgncity"
#define EPASS_MODEL_MAX 48
#define bmc_layout_id() 2u
#define bmc_layout_slot_size() 1966080u
#define bmc_layout_bridge() 0u
#define bmc_layout_slot() "ota_0"
static const char boot_model[] = "ArkEPassNext R0.6\"test\\";
static esp_err_t esp_read_mac(uint8_t *mac, int type) {
    assert(type == ESP_MAC_BT);
    memcpy(mac, "\x01\x23\x45\x67\x89\xab", 6);
    return ESP_OK;
}
struct app_desc { const char *version; };
static const struct app_desc *esp_app_get_description(void) {
    static const struct app_desc desc = {"version\"\\\n"};
    return &desc;
}
'''
        main = r'''
int main(void) {
    char response[493], small[8];
    assert(run_command(1, "device-info", response, sizeof(response), 1) == ESP_OK);
    assert(strlen(response) + 3 <= 492);
    puts(response);
    assert(run_command(1, "device-info", small, sizeof(small), 1) == ESP_ERR_INVALID_SIZE);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'test.c').write_text(harness + actual + main)
            subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                            str(root / 'test.c'), '-o', str(root / 'test')], check=True)
            raw = subprocess.check_output([str(root / 'test')], text=True)
        result = json.loads(raw)
        self.assertEqual(result['device_id'], '0123456789ab')
        self.assertTrue(result['capabilities']['wifi_ap_owned'])
        self.assertEqual(result['platform'], 'srgncity')
        self.assertEqual((result['bmc_layout'], result['bmc_slot_size'], result['bmc_slot'],
                          result['bmc_migration']), (2, 1966080, 'ota_0', 0))
        self.assertEqual(result['model'], 'ArkEPassNext R0.6"test\\')
        self.assertNotIn('board', result)
        self.assertNotIn('panel', result)
        self.assertEqual(result['bmc_version'], 'version"\\\n')
        self.assertEqual(result['capabilities'], dict(wifi=True, wifi_ap_owned=True, wifi_ap_channel=True, wifi_share=True, files=True, devinfo=True, reload_assets=True))
        self.assertNotIn('sd_mounted', result)
        self.assertNotIn('linux_online', result)
