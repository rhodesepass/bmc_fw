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
        actual = source[start:end] + '    return ESP_ERR_INVALID_ARG;\n}\n'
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
#define CONFIG_BMC_BOARD_NAME "R0.4\"test"
#define CONFIG_BMC_PANEL_NAME "screen\\panel\n"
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
    char response[506], small[8];
    assert(run_command("device-info", response, sizeof(response)) == ESP_OK);
    assert(strlen(response) + 3 < 512);
    puts(response);
    assert(run_command("device-info", small, sizeof(small)) == ESP_ERR_INVALID_SIZE);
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
        self.assertEqual(result['board'], 'R0.4"test')
        self.assertEqual(result['panel'], 'screen\\panel\n')
        self.assertEqual(result['bmc_version'], 'version"\\\n')
        self.assertEqual(result['capabilities'], dict(wifi=True, files=True, devinfo=True, reload_assets=True))
        self.assertNotIn('sd_mounted', result)
        self.assertNotIn('linux_online', result)
